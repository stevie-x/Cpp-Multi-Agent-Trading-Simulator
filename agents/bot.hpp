#pragma once
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <string>

class LimitOrderBook;
class FlatOrderBook;

// Bot - base class for all trading agents.
//
// FIXES in this version
//  * onPriceUpdate() is pure virtual. It was declared but never defined, which
//    produced "undefined reference to vtable for Bot" at link time.
//  * `position` is std::atomic<int>. In ThreadedSim the matcher thread writes it
//    (recordTrade) while pool threads read it inside onPriceUpdate - that was a
//    data race. Only `position` is shared across those threads; cash/realizedPnl/
//    avgCostBasis are written by the matcher thread only and read after join().
//  * recordTrade() now handles shorts and long<->short flips correctly.
//  * pnl() no longer adds realizedPnl on top of cash (that double-counted every
//    realised gain: buy@100/sell@110 reported 20 instead of 10).
class Bot {
public:
    static constexpr double INITIAL_CASH = 100000.0;

    std::string      name;
    double           cash        = INITIAL_CASH;
    std::atomic<int> position{0};
    double           realizedPnl = 0.0;
    int              maxPosition;

    explicit Bot(std::string n, int maxPos = 10)
        : name(std::move(n)), maxPosition(maxPos) {}
    virtual ~Bot() = default;

    virtual void onPriceUpdate(double price, LimitOrderBook& lob, int timestep) = 0;
    virtual void onPriceUpdate(double price, FlatOrderBook&  lob, int timestep) = 0;

    // Per-direction limits (a single |position| < max check would trap a bot
    // that is AT its limit - it could never trade back out).
    bool canBuy (int qty = 1) const { return position.load(std::memory_order_relaxed) + qty <=  maxPosition; }
    bool canSell(int qty = 1) const { return position.load(std::memory_order_relaxed) - qty >= -maxPosition; }

    // Called by the matching engine on each fill (matcher thread only).
    void recordTrade(double price, int qty, bool buyer) {
        int pos       = position.load(std::memory_order_relaxed);
        int remaining = qty;

        // 1) Part of the fill that reduces / closes an existing position.
        if (pos != 0 && (pos > 0) != buyer) {
            int closing = std::min(std::abs(pos), remaining);
            realizedPnl += (pos > 0 ? (price - avgCostBasis)      // closing a long
                                    : (avgCostBasis - price))     // covering a short
                           * closing;
            pos       += buyer ? closing : -closing;
            remaining -= closing;
            if (pos == 0) avgCostBasis = 0.0;
        }
        // 2) Part that opens or adds to a position (weighted-average basis).
        if (remaining > 0) {
            int cur = std::abs(pos);
            avgCostBasis = (avgCostBasis * cur + price * remaining) / (cur + remaining);
            pos += buyer ? remaining : -remaining;
        }

        cash += buyer ? -price * qty : price * qty;
        position.store(pos, std::memory_order_relaxed);
    }

    // Total P&L = cash change + open position marked to market.
    double pnl(double currentPrice) const {
        return (cash - INITIAL_CASH) + position.load(std::memory_order_relaxed) * currentPrice;
    }

    double getAvgCostBasis() const { return avgCostBasis; }

private:
    double avgCostBasis = 0.0;   // basis of the CURRENT open position (long or short)
};