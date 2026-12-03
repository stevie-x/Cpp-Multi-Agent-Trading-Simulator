// Differential test: LimitOrderBook, FlatOrderBook and a deliberately naive
// reference model must produce IDENTICAL trades, cancel results and rejections
// on the same random operation stream (200k ops, fixed seed).
#include <algorithm>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>
#include "orderbook.hpp"
#include "flat_orderbook.hpp"
#include "matching_engine.hpp"
#include "flat_matching_engine.hpp"

struct RefBook {                       // O(n) per operation, obviously-correct rules
    std::vector<Order> rest;
    void add(const Order& o) { rest.push_back(o); }
    bool cancel(int id) {
        for (auto& o : rest) if (o.id == id && o.quantity > 0) { o.quantity = 0; return true; }
        return false;
    }
    std::string match(int ts) {
        std::string out;
        while (true) {
            rest.erase(std::remove_if(rest.begin(), rest.end(), [](const Order& o) { return o.quantity == 0; }), rest.end());
            Order *bid = nullptr, *ask = nullptr;
            for (auto& o : rest) {
                if (o.side == Side::BUY) {
                    if (!bid || o.price > bid->price || (o.price == bid->price && o.id < bid->id)) bid = &o;
                } else {
                    if (!ask || o.price < ask->price || (o.price == ask->price && o.id < ask->id)) ask = &o;
                }
            }
            if (!bid || !ask || bid->price < ask->price) break;
            Order& older = (bid->id < ask->id) ? *bid : *ask;
            if (bid->agent == ask->agent) { older.quantity = 0; continue; }       // STP: cancel resting
            int qty = std::min(bid->quantity, ask->quantity);
            out += std::to_string(ts) + "," + bid->agent + "," + ask->agent + "," +
                   std::to_string(older.price) + "," + std::to_string(qty) + "\n";
            bid->quantity -= qty; ask->quantity -= qty;
        }
        return out;
    }
};

int main() {
    std::mt19937 rng(12345);
    LimitOrderBook map; FlatOrderBook flat; RefBook ref;
    std::unordered_map<std::string, Bot*> idx;
    std::vector<std::unique_ptr<Bot>> none;
    static const char* agents[] = {"A", "B", "C", "D"};
    std::vector<int> issued;
    size_t trades = 0, cancelsOk = 0, rejects = 0;
    const int N = 200000;

    for (int i = 1; i <= N; ++i) {
        std::string s1, s2, s3;
        if (!issued.empty() && rng() % 100 < 20) {                       // cancel (live or already gone)
            // 75%: one of the 8 most recent orders (likely still live); 25%: any order ever issued
            size_t k = (rng() % 4) ? 1 + rng() % std::min<size_t>(issued.size(), 8) : 1 + rng() % issued.size();
            int id = issued[issued.size() - k];
            bool c1 = map.cancelOrder(id), c2 = flat.cancelOrder(id), c3 = ref.cancel(id);
            if (!(c1 == c2 && c2 == c3)) { std::cerr << "cancel mismatch at op " << i << "\n"; return 1; }
            cancelsOk += c1;
        } else if (i % 20000 == 0) {
            // Burst of 70 same-price resting bids far from the touch: forces level-full rejects
            for (int j = 0; j < 70; ++j) {
                Order o = Order::makeLimitOrder("Z", 90.0, 1, Side::BUY);
                issued.push_back(o.id);
                bool a1 = map.addOrder(o), a2 = flat.addOrder(o);
                if (a1 != a2) { std::cerr << "burst add-acceptance mismatch at op " << i << "\n"; return 1; }
                if (a1) ref.add(o); else ++rejects;
            }
        } else {
            // Overlapping buy/sell price ranges => frequent crossing => thin books, so the
            // normal paths (fills, partial fills, STP, cancels of live orders) dominate.
            const bool buy = (rng() & 1);
            const double px = buy ? 97.0 + double(rng() % 9) : 95.0 + double(rng() % 9);
            Order o = Order::makeLimitOrder(agents[rng() % 4], px, 1 + int(rng() % 5),
                                            buy ? Side::BUY : Side::SELL);
            issued.push_back(o.id);
            bool a1 = map.addOrder(o), a2 = flat.addOrder(o);
            if (a1 != a2) { std::cerr << "add-acceptance mismatch at op " << i << "\n"; return 1; }
            if (a1) ref.add(o); else ++rejects;                          // level-full rejects mirrored
        }
        matchOrders(map, none, idx, s1, i);
        matchOrdersFlat(flat, none, idx, s2, i);
        s3 = ref.match(i);
        if (!(s1 == s2 && s2 == s3)) {
            std::cerr << "TRADE MISMATCH at op " << i << "\n  map : " << s1 << "  flat: " << s2 << "  ref : " << s3;
            return 1;
        }
        for (char c : s1) trades += (c == '\n');

        if (i % 1000 == 0) {                                             // top-of-book agreement
            map.pruneCancelled(); flat.pruneCancelled();
            double rb = 0, ra = 0; bool hb = false, ha = false;
            for (auto& o : ref.rest) {
                if (o.quantity == 0) continue;
                if (o.side == Side::BUY)  { if (!hb || o.price > rb) rb = o.price; hb = true; }
                else                      { if (!ha || o.price < ra) ra = o.price; ha = true; }
            }
            bool ok = (map.hasBids() == hb) && (flat.hasBids() == hb) && (map.hasAsks() == ha) && (flat.hasAsks() == ha);
            if (ok && hb) ok = map.bestBidPrice() == rb && flat.bestBidPrice() == rb;
            if (ok && ha) ok = map.bestAskPrice() == ra && flat.bestAskPrice() == ra;
            if (!ok) { std::cerr << "top-of-book mismatch at op " << i << "\n"; return 1; }
        }
    }
    std::cout << "  PASS differential: " << N << " ops, " << trades << " trades, "
              << cancelsOk << " successful cancels, " << rejects << " level-full rejects; map == flat == reference\n";
    return 0;
}