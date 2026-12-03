#pragma once
#include <unordered_map>
#include "order.hpp"

// OrderBookBase - shared orderIndex + lazy cancel for all book types.
//
// orderIndex holds RAW POINTERS into the price-level rings, so a book must never
// be copied or moved (the copy would point into the original's storage). Copying
// is therefore deleted.
//
// Lazy deletion: a cancelled order keeps its ring slot with quantity = 0 and is
// skipped when it reaches the front. Consequences to remember: dead orders count
// towards the 64-slot level capacity until popped, and the top-of-book may be a
// level with only dead orders until pruneCancelled() / the matcher removes it.
class OrderBookBase {
public:
    OrderBookBase() = default;
    OrderBookBase(const OrderBookBase&)            = delete;
    OrderBookBase& operator=(const OrderBookBase&) = delete;
    virtual ~OrderBookBase() = default;

    std::unordered_map<int, Order*> orderIndex;

    // True if the order was live and is now cancelled.
    bool cancelOrder(int id) {
        auto it = orderIndex.find(id);
        if (it == orderIndex.end()) return false;
        it->second->quantity = 0;
        orderIndex.erase(it);
        return true;
    }
};