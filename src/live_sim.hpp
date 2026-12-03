#pragma once
#include <vector>
#include <memory>
#include <atomic>
#include <iostream>
#include <iomanip>
#include <fstream>
#include <chrono>
#include <csignal>
#include <thread>
#include <string>
#include <unordered_map>

#include "websocket_feed.hpp"
#include "orderbook.hpp"
#include "matching_engine.hpp"
#include "latency_histogram.hpp"
#include "rdtsc.hpp"
#include "../agents/bot.hpp"

// LiveSim - runs the same bots + matcher on a live Binance WebSocket feed.
//
// FIXES (this file did not compile against the current engine):
//  * matchOrders() is called with its real signature (it never took a histogram
//    or cost model), and a botIndex is built so fills reach the bots.
//  * removed calls to Bot::sharpe()/winRate()/totalCostPaid, which do not exist.
//  * the histogram now measures what it says: TICK-PROCESSING latency
//    (bots + matching for one tick), not "order created -> fill".
//  * trades are appended to the CSV as they happen instead of growing one
//    unbounded string for the whole session.
//  * transaction_cost.hpp is NOT wired in here; it remains an unused module.
// Needs libwebsockets + OpenSSL + nlohmann/json to build (see `make live`).

static std::atomic<bool> g_liveRunning{true};
static void sigHandler(int) { g_liveRunning = false; }

class LiveSim {
public:
    explicit LiveSim(std::vector<std::unique_ptr<Bot>>& bots, int maxTicks = 0)
        : bots_(bots), maxTicks_(maxTicks) {}

    void run() {
        std::signal(SIGINT, sigHandler);

        LatencyHistogram hist("live: per-tick processing (bots + match)");
        LimitOrderBook lob;
        std::unordered_map<std::string, Bot*> botIndex;
        for (auto& b : bots_) botIndex[b->name] = b.get();

        std::ofstream tradeLog("data/trade_log_live.csv");
        tradeLog << "timestep,buyer,seller,price,quantity\n";

        int    tickCount = 0;
        double lastPrice = 0.0;
        auto   wallStart = std::chrono::steady_clock::now();

        std::cout << "\n━━━ LIVE SIM: Binance ETH/USDT ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━\n"
                  << "  Press Ctrl+C to stop\n\n";

        BinanceWebSocketFeed feed;

        // Runs on the feed's service thread; main thread only reads results after feed.stop().
        feed.onTick = [&](const MarketTick& tick) {
            if (!g_liveRunning) return;
            if (maxTicks_ > 0 && tickCount >= maxTicks_) { g_liveRunning = false; return; }

            lastPrice = tick.price;
            ++tickCount;

            const uint64_t t0 = rdtsc();
            for (auto& bot : bots_) bot->onPriceUpdate(tick.price, lob, tickCount);
            std::string tradeLines;
            matchOrders(lob, bots_, botIndex, tradeLines, tickCount);
            const uint64_t t1 = rdtsc();
            hist.record(t0, t1);

            if (!tradeLines.empty()) tradeLog << tradeLines;

            if (tickCount % 10 == 0) {
                auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now() - wallStart).count();
                std::cout << std::fixed << std::setprecision(2)
                          << "  [t=" << std::setw(4) << tickCount << "]"
                          << "  ETH $" << std::setw(9) << tick.price
                          << "  imb=" << std::setw(6) << tick.imbalance()
                          << "  elapsed=" << elapsed << "s\n";
                for (auto& bot : bots_)
                    std::cout << "    " << std::left << std::setw(12) << bot->name
                              << " pnl=$" << std::right << std::setw(8) << bot->pnl(lastPrice)
                              << "  pos=" << std::setw(4) << bot->position.load() << "\n";
                std::cout << "\n";
            }
        };

        feed.start();
        while (g_liveRunning) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        feed.stop();
        tradeLog.flush();

        auto totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - wallStart).count();

        std::cout << "\n━━━ LIVE SIM RESULTS ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━\n"
                  << "  Ticks: " << tickCount << "  |  Runtime: " << totalMs / 1000.0 << "s"
                  << "  |  Last price: $" << lastPrice << "\n\n"
                  << std::fixed << std::setprecision(2);
        for (auto& bot : bots_)
            std::cout << "  " << std::left << std::setw(12) << bot->name
                      << " pnl=$" << std::setw(10) << bot->pnl(lastPrice)
                      << " realized=$" << std::setw(10) << bot->realizedPnl << "\n";

        hist.print(globalClock());
        std::cout << "\n  Trade log saved to data/trade_log_live.csv\n";
    }

private:
    std::vector<std::unique_ptr<Bot>>& bots_;
    int maxTicks_;
};