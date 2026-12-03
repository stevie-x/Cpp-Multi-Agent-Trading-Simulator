#pragma once
#include <thread>
#include <atomic>
#include <vector>
#include <memory>
#include <chrono>
#include <iostream>
#include <iomanip>
#include <algorithm>
#include <unordered_map>

#include "spsc_queue.hpp"
#include "async_logger.hpp"
#include "market_data.hpp"
#include "orderbook.hpp"
#include "order.hpp"
#include "matching_core.hpp"
#include "../agents/bot.hpp"
#include "thread_pool.hpp"

// Pipeline (3 worker threads + a pool + the logger thread):
//   feed thread  --SPSC<MarketTick>-->  bot thread  --SPSC<Order>-->  matcher thread --> AsyncLogger thread
//   The bot thread fans each tick out to a ThreadPool (one task per bot), then
//   merges the bots' orders (sorted by order id) into the order queue.
//
// Synchronisation actually used (be precise about this in interviews):
//   * stage-to-stage hand-off: lock-free SPSC queues (acquire/release atomics)
//   * bot fan-out: ThreadPool = mutex + condition_variable + std::future per task
//   * logging: SPSC queue with spin-on-full back-pressure
//   * bot state shared across threads: only Bot::position (std::atomic<int>)
//
// FIXES vs previous version
//   * compile error: referenced Order::nextId, which no longer exists. The "which
//     orders are new" filter is unnecessary - staging books are cleared after
//     every tick - so it is removed.
//   * feed dropped ticks whenever the tick queue was full (see feedThread).
//   * lost-tick race: the bot thread read `done_` AFTER a failed pop. If the feed
//     pushed its last tick and set done_ between those two steps, that last tick
//     was dropped. done_ is now read BEFORE popping.
//   * deterministic order: orders from the per-bot staging books are sorted by id
//     before being queued, so arrival order no longer depends on map iteration.
//   * trade counter counted batches, not trades; it now counts trades.
//   * removed const_cast on a non-const object and the 100us sleep before starting
//     the bot thread (unneeded, and it sat inside the timed region).
//   * matcher is the shared matching::matchBook (same rules as the other engines).
class ThreadedSim {
public:
    struct alignas(64) ThreadStats {
        std::atomic<uint64_t> count{0};
    };

    ThreadedSim(const std::string& instrument,
                const std::string& csvPath,
                std::vector<std::unique_ptr<Bot>>& bots,
                int limit = 500)
        : instrument_(instrument), csvPath_(csvPath), bots_(bots), limit_(limit) {
        for (auto& b : bots_) botIndex_[b->name] = b.get();
    }

    // Wall time in microseconds. NOTE: includes thread creation and join.
    long long run() {
        auto wallStart = std::chrono::steady_clock::now();

        AsyncLogger logger("data/trade_log_" + instrument_ + "_threaded.csv");
        logger.writeHeader("timestep,buyer,seller,price,quantity\n");

        std::thread t1([this]          { feedThread(); });
        std::thread t2([this]          { botThread(); });
        std::thread t3([this, &logger] { matchThread(logger); });

        t1.join();
        t2.join();
        t3.join();
        logger.stop();

        auto wallEnd = std::chrono::steady_clock::now();
        return std::chrono::duration_cast<std::chrono::microseconds>(wallEnd - wallStart).count();
    }

    uint64_t ticksProcessed() const { return stats_[0].count.load(); }
    uint64_t ordersPlaced()   const { return stats_[1].count.load(); }
    uint64_t tradesExecuted() const { return stats_[2].count.load(); }
    uint64_t ordersRejected() const { return stats_[3].count.load(); }
    size_t   poolThreads()    const { return pool_.threadCount(); }

private:
    // ── feed ──────────────────────────────────────────────────────────────────
    void feedThread() {
        MarketData data;
        if (!data.loadCSV(csvPath_)) {
            std::cerr << "[ThreadedSim] cannot open " << csvPath_ << "\n";
            done_.store(true, std::memory_order_release);
            return;
        }
        int count = 0;
        while (count < limit_ && data.hasNext()) {
            // FIX: read the tick ONCE. The old `push(data.next())` inside the retry loop
            // consumed (and discarded) a new CSV row on every failed push, so a full queue
            // silently dropped ticks.
            const MarketTick tick = data.next();
            while (!tickQueue_.push(tick)) std::this_thread::yield();
            stats_[0].count.fetch_add(1, std::memory_order_relaxed);
            ++count;
        }
        done_.store(true, std::memory_order_release);
    }

    // ── bots ──────────────────────────────────────────────────────────────────
    // One private staging book per bot: bot tasks never share a mutable book.
    void botThread() {
        const size_t numBots = bots_.size();
        std::vector<LimitOrderBook> stagingLobs(numBots);
        std::vector<Order> merged;
        merged.reserve(numBots * 2);

        while (true) {
            // Read the flag BEFORE popping: if it is already true, every tick has
            // been pushed, so an empty pop below really means "drained".
            const bool feedFinished = done_.load(std::memory_order_acquire);

            if (auto tick = tickQueue_.pop()) {
                const double px = tick->price;
                std::vector<std::future<void>> futures;
                futures.reserve(numBots);
                for (size_t i = 0; i < numBots; ++i)
                    futures.push_back(pool_.submit([this, i, px, &stagingLobs] {
                        bots_[i]->onPriceUpdate(px, stagingLobs[i], 0);
                    }));
                for (auto& f : futures) f.wait();

                flushStaging(stagingLobs, merged);
            } else if (feedFinished) {
                break;
            } else {
                std::this_thread::yield();
            }
        }
        botDone_.store(true, std::memory_order_release);
    }

    void flushStaging(std::vector<LimitOrderBook>& lobs, std::vector<Order>& merged) {
        merged.clear();
        for (auto& lob : lobs) {
            for (auto& kv : lob.bids) for (auto& o : kv.second) if (o.quantity > 0) merged.push_back(o);
            for (auto& kv : lob.asks) for (auto& o : kv.second) if (o.quantity > 0) merged.push_back(o);
            lob.bids.clear();
            lob.asks.clear();
            lob.orderIndex.clear();
        }
        std::sort(merged.begin(), merged.end(),
                  [](const Order& a, const Order& b) { return a.id < b.id; });
        for (auto& o : merged) {
            while (!orderQueue_.push(o)) std::this_thread::yield();
            stats_[1].count.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // ── matcher ───────────────────────────────────────────────────────────────
    void matchThread(AsyncLogger& logger) {
        LimitOrderBook lob;
        int timestep = 0;
        std::string tradeLines;

        while (true) {
            const bool botsFinished = botDone_.load(std::memory_order_acquire);

            if (auto order = orderQueue_.pop()) {
                ++timestep;
                if (!lob.addOrder(*order)) {
                    stats_[3].count.fetch_add(1, std::memory_order_relaxed);   // level full
                    continue;
                }
                tradeLines.clear();
                matching::matchBook(lob, botIndex_, tradeLines, timestep);
                if (!tradeLines.empty()) {
                    stats_[2].count.fetch_add(
                        static_cast<uint64_t>(std::count(tradeLines.begin(), tradeLines.end(), '\n')),
                        std::memory_order_relaxed);
                    logger.log(tradeLines);
                }
            } else if (botsFinished) {
                break;
            } else {
                std::this_thread::yield();
            }
        }
    }

    // ── members ───────────────────────────────────────────────────────────────
    std::string instrument_;
    std::string csvPath_;
    std::vector<std::unique_ptr<Bot>>& bots_;
    int limit_;
    std::unordered_map<std::string, Bot*> botIndex_;

    SPSCQueue<MarketTick, 1024> tickQueue_;
    SPSCQueue<Order, 4096>      orderQueue_;

    std::atomic<bool> done_{false};
    std::atomic<bool> botDone_{false};

    ThreadStats stats_[4];
    ThreadPool  pool_;
};