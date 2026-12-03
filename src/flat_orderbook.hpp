#pragma once
#include <algorithm>
#include <memory>
#include <vector>
#include "order.hpp"
#include "ring_buffer.hpp"
#include "orderbook_base.hpp"

// FlatOrderBook - sorted std::vector of price levels.
//
// FIXES vs the previous version
//  1. Pointer stability. Levels used to embed the 64-slot ring BY VALUE, so every
//     vector insert / reallocation MOVED the rings and left orderIndex pointing at
//     dead memory (cancel then wrote through a stale pointer). Each level now owns
//     its ring through a unique_ptr: the vector only shuffles 16-byte
//     {price, pointer} entries and the orders themselves never move.
//  2. Sorting. Both sides keep the BEST level at the BACK of the vector
//        bids ascending  (back = highest bid)
//        asks descending (back = lowest ask)
//     so removing the best level is a true O(1) pop_back and new orders - which
//     cluster near the touch - insert near the end (short memmove). The old
//     removeBestAsk() called std::sort despite a comment saying O(1).
//  3. Emptied rings are recycled through a spare list, so steady state does not
//     allocate per level.
struct PriceLevel {
    double price;
    std::unique_ptr<RingBuffer<Order, 64>> orders;
};

class FlatOrderBook : public OrderBookBase {
public:
    using OrderQueue = RingBuffer<Order, 64>;

    std::vector<PriceLevel> asks;   // descending, back() = best ask
    std::vector<PriceLevel> bids;   // ascending,  back() = best bid

    bool addOrder(const Order& o) {
        if (o.side == Side::BUY)
            return addTo(bids, o, [](const PriceLevel& l, double p) { return l.price < p; });
        return addTo(asks, o, [](const PriceLevel& l, double p) { return l.price > p; });
    }

    bool hasBids() const { return !bids.empty(); }
    bool hasAsks() const { return !asks.empty(); }
    bool bidsEmpty() const { return bids.empty(); }
    bool asksEmpty() const { return asks.empty(); }
    double bestBidPrice() const { return bids.back().price; }
    double bestAskPrice() const { return asks.back().price; }
    OrderQueue& bestBidQueue() { return *bids.back().orders; }
    OrderQueue& bestAskQueue() { return *asks.back().orders; }
    void removeBestBid() { recycle(std::move(bids.back().orders)); bids.pop_back(); }
    void removeBestAsk() { recycle(std::move(asks.back().orders)); asks.pop_back(); }

    void pruneCancelled() { pruneSide(bids); pruneSide(asks); }

    double imbalance(int levels = 5) const {
        double b = 0.0, a = 0.0; int n = 0;
        for (auto it = bids.rbegin(); it != bids.rend() && n < levels; ++it, ++n)
            for (const auto& o : *it->orders) b += o.quantity;
        n = 0;
        for (auto it = asks.rbegin(); it != asks.rend() && n < levels; ++it, ++n)
            for (const auto& o : *it->orders) a += o.quantity;
        return (b + a) > 0.0 ? (b - a) / (b + a) : 0.0;
    }

private:
    std::vector<std::unique_ptr<OrderQueue>> spare_;

    std::unique_ptr<OrderQueue> acquireQueue() {
        if (!spare_.empty()) { auto q = std::move(spare_.back()); spare_.pop_back(); return q; }
        return std::make_unique<OrderQueue>();
    }
    void recycle(std::unique_ptr<OrderQueue> q) { q->clear(); spare_.push_back(std::move(q)); }

    template <class Cmp>
    bool addTo(std::vector<PriceLevel>& side, const Order& o, Cmp cmp) {
        auto it = std::lower_bound(side.begin(), side.end(), o.price, cmp);
        bool created = false;
        if (it == side.end() || it->price != o.price) {
            it = side.insert(it, PriceLevel{o.price, acquireQueue()});
            created = true;
        }
        if (!it->orders->push_back(o)) {          // level full
            if (created) { recycle(std::move(it->orders)); side.erase(it); }
            return false;
        }
        orderIndex[o.id] = it->orders->back_ptr();
        return true;
    }

    void pruneSide(std::vector<PriceLevel>& side) {
        while (!side.empty()) {
            auto& q = *side.back().orders;
            while (!q.empty() && q.front().quantity == 0) q.pop_front();
            if (q.empty()) { recycle(std::move(side.back().orders)); side.pop_back(); }
            else break;
        }
    }
};