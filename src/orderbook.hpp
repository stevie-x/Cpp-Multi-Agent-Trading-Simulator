#pragma once
#include <map>
#include <functional>
#include "order.hpp"
#include "ring_buffer.hpp"
#include "orderbook_base.hpp"

// LimitOrderBook - std::map price levels, RingBuffer<Order,64> per level.
// std::map nodes never move, so pointers stored in orderIndex stay valid.
//
// Uniform interface (hasBids/bestBidQueue/removeBestBid/...) is shared with
// FlatOrderBook so a single matcher template (matching_core.hpp) serves both.
class LimitOrderBook : public OrderBookBase {
public:
    static constexpr size_t LEVEL_CAPACITY = 64;
    using OrderQueue = RingBuffer<Order, LEVEL_CAPACITY>;

    std::map<double, OrderQueue, std::greater<double>> bids;  // begin() = best bid
    std::map<double, OrderQueue>                       asks;  // begin() = best ask

    // FIX: returns false (and leaves the book untouched) when the price level is
    // full. Previously the failed push was ignored and orderIndex was pointed at
    // the wrong slot, silently corrupting later cancels.
    bool addOrder(const Order& order) {
        return order.side == Side::BUY ? addTo(bids, order) : addTo(asks, order);
    }

    bool hasBids() const { return !bids.empty(); }
    bool hasAsks() const { return !asks.empty(); }
    double bestBidPrice() const { return bids.begin()->first; }
    double bestAskPrice() const { return asks.begin()->first; }
    OrderQueue& bestBidQueue() { return bids.begin()->second; }
    OrderQueue& bestAskQueue() { return asks.begin()->second; }
    void removeBestBid() { bids.erase(bids.begin()); }
    void removeBestAsk() { asks.erase(asks.begin()); }

    // Drop cancelled orders / empty levels from the top of each side so that
    // best bid / ask reflect live liquidity only.
    void pruneCancelled() { pruneSide(bids); pruneSide(asks); }

    // (bidVol - askVol) / (bidVol + askVol) over the top `levels` levels.
    double imbalance(int levels = 5) const {
        double b = 0.0, a = 0.0; int n = 0;
        for (const auto& kv : bids) { if (n++ >= levels) break; for (const auto& o : kv.second) b += o.quantity; }
        n = 0;
        for (const auto& kv : asks) { if (n++ >= levels) break; for (const auto& o : kv.second) a += o.quantity; }
        return (b + a) > 0.0 ? (b - a) / (b + a) : 0.0;
    }

private:
    template <class Side_>
    bool addTo(Side_& side, const Order& o) {
        auto [it, created] = side.try_emplace(o.price);
        if (!it->second.push_back(o)) {
            if (created) side.erase(it);
            return false;
        }
        orderIndex[o.id] = it->second.back_ptr();
        return true;
    }

    template <class Side_>
    static void pruneSide(Side_& side) {
        while (!side.empty()) {
            auto it = side.begin();
            auto& q = it->second;
            while (!q.empty() && q.front().quantity == 0) q.pop_front();
            if (q.empty()) side.erase(it); else break;
        }
    }
};