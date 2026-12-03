// cpp-httplib defaults to a listen backlog of 5, which refuses bursts of simultaneous connections
// (observed as connect errors under wrk at 16/64 connections). Must be defined before the include.
#ifndef CPPHTTPLIB_LISTEN_BACKLOG
#define CPPHTTPLIB_LISTEN_BACKLOG 1024
#endif
#include "httplib.h"
#include "orderbook.hpp"
#include "matching_engine.hpp"
#include "order.hpp"
#include <atomic>
#include <cmath>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

// ── Minimal JSON helpers (flat objects only) ──────────────────────────────────
// FIX: the old helpers did `body.find(":", pos) + 1` on npos and then substr()
// with garbage offsets on malformed bodies. These bail out cleanly instead.
// For anything beyond the flat {"key": value} shape, use a real JSON library.

static bool findValue(const std::string& body, const std::string& key, size_t& pos) {
    auto k = body.find("\"" + key + "\"");
    if (k == std::string::npos) return false;
    auto c = body.find(':', k + key.size() + 2);
    if (c == std::string::npos) return false;
    pos = c + 1;
    while (pos < body.size() && (body[pos] == ' ' || body[pos] == '\t')) ++pos;
    return pos < body.size();
}

static std::string getStr(const std::string& body, const std::string& key) {
    size_t pos;
    if (!findValue(body, key, pos) || body[pos] != '"') return "";
    auto end = body.find('"', pos + 1);
    if (end == std::string::npos) return "";
    return body.substr(pos + 1, end - pos - 1);
}

static bool getNum(const std::string& body, const std::string& key, double& out) {
    size_t pos;
    if (!findValue(body, key, pos)) return false;
    try {
        size_t used = 0;
        out = std::stod(body.substr(pos), &used);
        return used > 0 && std::isfinite(out);     // rejects "nan" / "inf"
    } catch (...) { return false; }
}

static void reply(httplib::Response& res, int status, const std::string& json) {
    res.status = status;
    res.set_content(json, "application/json");
}
static void reject(httplib::Response& res, int status, const std::string& reason) {
    reply(res, status, "{\"status\":\"rejected\",\"reason\":\"" + reason + "\"}");
}

// ── Top-of-book cache ─────────────────────────────────────────────────────────
// Lets GET /orderbook avoid the write mutex. The two values are stored as
// separate atomics, so a reader can briefly see a bid from one update and an ask
// from the next (a torn spread). Acceptable for display, NOT for trading logic.
static std::atomic<double> cachedBestBid{0.0};
static std::atomic<double> cachedBestAsk{0.0};

// Caller must hold the book mutex. Prunes cancelled orders first so the cache
// reflects live liquidity (a cancelled-only top level used to stay "best").
static void refreshCache(LimitOrderBook& lob) {
    lob.pruneCancelled();
    cachedBestBid.store(lob.hasBids() ? lob.bestBidPrice() : 0.0, std::memory_order_release);
    cachedBestAsk.store(lob.hasAsks() ? lob.bestAskPrice() : 0.0, std::memory_order_release);
}

int main() {
    LimitOrderBook lob;
    std::mutex     lobMutex;
    int            matchStep = 0;                       // guarded by lobMutex

    // The matcher API takes bot containers; the server has no bots, so empty ones.
    std::vector<std::unique_ptr<Bot>>      noBots;
    std::unordered_map<std::string, Bot*>  noIndex;

    httplib::Server svr;

    // POST /order  {"type":"limit|market|cancel","side":"buy|sell","price":P,"quantity":Q,"bot_id":N,"order_id":ID}
    //   limit/market -> {"status":"accepted","order_id":ID,"filled":F}
    //   cancel       -> {"status":"cancelled"} | {"status":"not_found"}
    //   bad input    -> 400 {"status":"rejected","reason":"..."}
    //   level full   -> 503 {"status":"rejected","reason":"price level full"}
    //
    // FIXES
    //  * Orders are now MATCHED. The old handler only inserted them, so the book
    //    could end up crossed (bid >= ask) and no fill ever happened.
    //  * The returned order_id is the engine's real id. Previously a separate
    //    counter (starting at 1, incremented outside the lock) was returned while
    //    the book used a different counter (starting at 0), so cancel-by-returned-id
    //    cancelled the WRONG order. The Order is now created under the lock, so id
    //    order == arrival order (which the matcher uses to pick the resting side).
    //  * NaN/inf/huge prices and fractional/huge quantities are rejected.
    //  * addOrder()'s failure (price level full) is reported instead of ignored.
    //  * Market orders never rest: any unfilled remainder is cancelled.
    svr.Post("/order", [&](const httplib::Request& req, httplib::Response& res) {
        const std::string& body = req.body;
        const std::string type = getStr(body, "type");
        const std::string side = getStr(body, "side");

        double botIdD = 0.0;
        getNum(body, "bot_id", botIdD);
        const std::string botName = "bot_" + std::to_string(static_cast<long long>(botIdD));

        if (type == "cancel") {
            double idD;
            if (!getNum(body, "order_id", idD) || idD < 0 || idD > 2147483647.0 || idD != std::floor(idD))
                return reject(res, 400, "order_id must be a non-negative integer");
            bool cancelled;
            {
                std::lock_guard<std::mutex> lock(lobMutex);
                cancelled = lob.cancelOrder(static_cast<int>(idD));
                if (cancelled) refreshCache(lob);
            }
            return reply(res, 200, cancelled ? "{\"status\":\"cancelled\"}" : "{\"status\":\"not_found\"}");
        }

        if (type != "limit" && type != "market") return reject(res, 400, "unknown order type");
        if (side != "buy" && side != "sell")     return reject(res, 400, "side must be buy or sell");

        double qtyD;
        if (!getNum(body, "quantity", qtyD) || qtyD != std::floor(qtyD) || qtyD < 1 || qtyD > 1e6)
            return reject(res, 400, "quantity must be an integer in [1, 1000000]");
        const int quantity = static_cast<int>(qtyD);

        double price = 0.0;
        if (type == "limit" && (!getNum(body, "price", price) || price <= 0.0 || price > 1e9))
            return reject(res, 400, "limit price must be a finite number in (0, 1e9]");

        const Side s = (side == "buy") ? Side::BUY : Side::SELL;
        int orderId = 0, filled = 0;
        {
            std::lock_guard<std::mutex> lock(lobMutex);
            Order o = (type == "limit") ? Order::makeLimitOrder(botName, price, quantity, s)
                                        : Order::makeMarketOrder(botName, quantity, s);
            orderId = o.id;

            if (!lob.addOrder(o)) return reject(res, 503, "price level full");

            std::string trades;                                   // not logged here
            matchOrders(lob, noBots, noIndex, trades, ++matchStep);

            auto it = lob.orderIndex.find(orderId);               // still resting => not fully filled
            const int remaining = (it == lob.orderIndex.end()) ? 0 : it->second->quantity;
            filled = quantity - remaining;
            if (type == "market") lob.cancelOrder(orderId);       // market orders never rest
            refreshCache(lob);
        }
        reply(res, 200, "{\"status\":\"accepted\",\"order_id\":" + std::to_string(orderId) +
                        ",\"filled\":" + std::to_string(filled) + "}");
    });

    // GET /orderbook - lock-free read of the cached top of book.
    svr.Get("/orderbook", [&](const httplib::Request&, httplib::Response& res) {
        double bid = cachedBestBid.load(std::memory_order_acquire);
        double ask = cachedBestAsk.load(std::memory_order_acquire);
        double spread = (ask > 0.0 && bid > 0.0) ? ask - bid : 0.0;
        std::ostringstream oss;
        oss << std::fixed << "{\"best_bid\":" << bid << ",\"best_ask\":" << ask
            << ",\"spread\":" << spread << "}";
        reply(res, 200, oss.str());
    });

    // GET /orderbook/depth - top 5 live levels per side (levels holding only
    // cancelled orders are skipped).
    svr.Get("/orderbook/depth", [&](const httplib::Request&, httplib::Response& res) {
        std::ostringstream oss;
        oss << std::fixed << "{\"bids\":[";
        auto dump = [&](auto& side) {
            int shown = 0;
            for (auto& kv : side) {
                if (shown >= 5) break;
                int qty = 0;
                for (auto& o : kv.second) qty += o.quantity;
                if (qty == 0) continue;
                if (shown++) oss << ",";
                oss << "{\"price\":" << kv.first << ",\"qty\":" << qty << "}";
            }
        };
        {
            std::lock_guard<std::mutex> lock(lobMutex);
            dump(lob.bids);
            oss << "],\"asks\":[";
            dump(lob.asks);
        }
        oss << "]}";
        reply(res, 200, oss.str());
    });

    svr.Get("/health", [](const httplib::Request&, httplib::Response& res) {
        reply(res, 200, "{\"status\":\"ok\"}");
    });

    std::cout << "C++ Trading Engine HTTP Server running on :8080\n"
              << "Endpoints: POST /order  GET /orderbook  GET /orderbook/depth  GET /health\n";
    svr.listen("0.0.0.0", 8080);
    return 0;
}