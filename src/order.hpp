#pragma once
#include <atomic>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include "rdtsc.hpp"

enum class Side { BUY, SELL };

// NOTE: `agent` is a std::string. Short names fit in the small-string buffer so
// no heap allocation happens for them, but this struct is NOT trivially
// copyable - do not describe the hot path as "zero allocation".
struct Order {
    int         id;
    std::string agent;
    double      price;
    int         quantity;
    Side        side;
    uint64_t    tsc_created = 0;

    // Market orders are modelled as limit orders at an extreme price. The
    // matcher knows these two sentinels and never trades AT them.
    static constexpr double MARKET_BUY_PRICE  = std::numeric_limits<double>::max();
    static constexpr double MARKET_SELL_PRICE = 0.0;

    static Order makeLimitOrder(std::string agent, double price, int quantity,
                                Side side, std::atomic<int>& counter) {
        Order o{ counter++, std::move(agent), price, quantity, side, 0 };
        o.tsc_created = rdtsc();
        return o;
    }

    static Order makeMarketOrder(std::string agent, int quantity, Side side,
                                 std::atomic<int>& counter) {
        double p = (side == Side::BUY) ? MARKET_BUY_PRICE : MARKET_SELL_PRICE;
        return makeLimitOrder(std::move(agent), p, quantity, side, counter);
    }

    // Process-wide counter used by the convenience overloads below.
    static std::atomic<int>& globalCounter() {
        static std::atomic<int> c{0};
        return c;
    }
    static Order makeLimitOrder(std::string agent, double price, int quantity, Side side) {
        return makeLimitOrder(std::move(agent), price, quantity, side, globalCounter());
    }
    static Order makeMarketOrder(std::string agent, int quantity, Side side) {
        return makeMarketOrder(std::move(agent), quantity, side, globalCounter());
    }
};