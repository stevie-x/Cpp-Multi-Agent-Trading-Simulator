#pragma once
#include <algorithm>
#include <string>
#include <unordered_map>
#include "order.hpp"
#include "../agents/bot.hpp"

// matching_core.hpp - the ONE matching loop, shared by LimitOrderBook,
// FlatOrderBook and ThreadedSim. (Previously three hand-copied versions existed
// and had already drifted apart.)
//
// Book concept required:  hasBids() hasAsks() bestBidPrice() bestAskPrice()
//                         bestBidQueue() bestAskQueue() removeBestBid() removeBestAsk()
//                         orderIndex
//
// Rules implemented
//  * Price-time priority (FIFO within a level, best price first).
//  * Trade price = price of the RESTING order, i.e. the older one (lower id).
//    FIX: the old code always used sell.price, so a sell aggressor hitting a bid
//    at 105 traded at its own 100 and handed the buyer a free 5.
//  * Market-order sentinels (see Order::MARKET_*_PRICE) are never used as a trade
//    price; the other side's price is used instead. Two crossing market orders
//    have no reference price, so the older one is cancelled.
//  * Pre-trade position limit: a fill that would push a bot past +-maxPosition is
//    refused and that bot's resting order is cancelled.
//  * Self-trade prevention: if buyer and seller are the same agent, the RESTING
//    (older) order is cancelled and no trade is printed ("cancel-resting" STP).
namespace matching {

inline bool isMarketBuy (const Order& o) { return o.side == Side::BUY  && o.price == Order::MARKET_BUY_PRICE;  }
inline bool isMarketSell(const Order& o) { return o.side == Side::SELL && o.price == Order::MARKET_SELL_PRICE; }

inline double tradePrice(const Order& buy, const Order& sell) {
    if (isMarketBuy(buy))   return sell.price;
    if (isMarketSell(sell)) return buy.price;
    return (buy.id < sell.id) ? buy.price : sell.price;   // older order is resting
}

template <class Book>
void matchBook(Book& book,
               std::unordered_map<std::string, Bot*>& botIndex,
               std::string& out,
               int timestep) {
    while (book.hasBids() && book.hasAsks()) {
        auto& bq = book.bestBidQueue();
        while (!bq.empty() && bq.front().quantity == 0) bq.pop_front();   // lazily-cancelled
        if (bq.empty()) { book.removeBestBid(); continue; }

        auto& aq = book.bestAskQueue();
        while (!aq.empty() && aq.front().quantity == 0) aq.pop_front();
        if (aq.empty()) { book.removeBestAsk(); continue; }

        if (book.bestBidPrice() < book.bestAskPrice()) break;            // no cross

        Order& buy  = bq.front();
        Order& sell = aq.front();
        Order& resting = (buy.id < sell.id) ? buy : sell;

        // Self-trade prevention
        if (buy.agent == sell.agent) {
            resting.quantity = 0;
            book.orderIndex.erase(resting.id);
            continue;
        }
        // Two market orders: no price to trade at
        if (isMarketBuy(buy) && isMarketSell(sell)) {
            resting.quantity = 0;
            book.orderIndex.erase(resting.id);
            continue;
        }

        const int    qty   = std::min(buy.quantity, sell.quantity);
        const double price = tradePrice(buy, sell);

        // Pre-trade risk check. Bots only check their limit when PLACING an order, but
        // resting orders live forever and can all fill later, so positions used to blow
        // through maxPosition (observed: -11 and +16 with a limit of 10). A fill that
        // would breach the limit is refused and the offending resting order is cancelled.
        auto bi = botIndex.find(buy.agent);
        auto si = botIndex.find(sell.agent);
        if (bi != botIndex.end() && !bi->second->canBuy(qty)) {
            buy.quantity = 0;  book.orderIndex.erase(buy.id);  continue;
        }
        if (si != botIndex.end() && !si->second->canSell(qty)) {
            sell.quantity = 0; book.orderIndex.erase(sell.id); continue;
        }

        out += std::to_string(timestep); out += ',';
        out += buy.agent;                out += ',';
        out += sell.agent;               out += ',';
        out += std::to_string(price);    out += ',';
        out += std::to_string(qty);      out += '\n';

        if (bi != botIndex.end()) bi->second->recordTrade(price, qty, true);
        if (si != botIndex.end()) si->second->recordTrade(price, qty, false);

        buy.quantity  -= qty;
        sell.quantity -= qty;
        if (buy.quantity  == 0) { book.orderIndex.erase(buy.id);  bq.pop_front(); }
        if (sell.quantity == 0) { book.orderIndex.erase(sell.id); aq.pop_front(); }
        if (bq.empty()) book.removeBestBid();
        if (aq.empty()) book.removeBestAsk();
    }
}

} // namespace matching