#pragma once
#include <string>
#include "bot.hpp"
#include "../src/orderbook.hpp"
#include "../src/flat_orderbook.hpp"
#include "../src/order.hpp"
#include "regime_detector.hpp"

// ImbalanceBot - trades in the direction of top-5-level order-book imbalance,
// skipping mean-reverting regimes and backing off when its own orders get
// adversely selected.
//
// FIXES
//  * used lob.imbalance() / riskCheck() that did not exist (both added/replaced).
//  * the FlatOrderBook overload only updated the regime and never traded.
//  * "toxicity" counted ORDERS PLACED as "fills" and then counted an adverse move
//    on EVERY later tick (until the next order), so adverse/total could exceed 1
//    and the bot disabled itself permanently. Each placed order is now judged
//    exactly once, on the next tick (price moved against it?). This is an
//    adverse-move-after-quoting signal, not a true fill-based measure - fills
//    happen on the matcher thread and are not reported back to the bot.
//  * NOTE: in ThreadedSim each bot sees only its private, empty staging book, so
//    imbalance is always 0 there. Use it with the single-threaded runner.
class ImbalanceBot : public Bot {
    double         threshold_;
    RegimeDetector regime_;

    int    ordersPlaced_   = 0;
    int    adverseCount_   = 0;
    double lastQuotePrice_ = 0.0;
    bool   lastWasBuy_     = false;
    bool   pendingCheck_   = false;
    static constexpr double TOXICITY_LIMIT = 0.60;

public:
    explicit ImbalanceBot(std::string name, double threshold = 0.25)
        : Bot(std::move(name)), threshold_(threshold) {}

    void onPriceUpdate(double price, LimitOrderBook& lob, int) override { step(price, lob); }
    void onPriceUpdate(double price, FlatOrderBook&  lob, int) override { step(price, lob); }

    // Fraction of this bot's orders that were followed by an adverse price move.
    double toxicityScore() const {
        return ordersPlaced_ == 0 ? 0.0 : static_cast<double>(adverseCount_) / ordersPlaced_;
    }

private:
    template <typename Book>
    void step(double price, Book& lob) {
        regime_.update(price);
        if (pendingCheck_) {                       // judge the previous order once
            bool adverse = lastWasBuy_ ? (price < lastQuotePrice_) : (price > lastQuotePrice_);
            if (adverse) ++adverseCount_;
            pendingCheck_ = false;
        }
        if (regime_.isMeanRevert()) return;
        if (toxicityScore() > TOXICITY_LIMIT) return;

        double imb = lob.imbalance(5);
        if (imb > threshold_ && canBuy()) {
            lob.addOrder(Order::makeLimitOrder(name, price - 0.05, 1, Side::BUY));
            note(price, true);
        } else if (imb < -threshold_ && canSell()) {
            lob.addOrder(Order::makeLimitOrder(name, price + 0.05, 1, Side::SELL));
            note(price, false);
        }
    }

    void note(double price, bool buy) {
        lastQuotePrice_ = price; lastWasBuy_ = buy; pendingCheck_ = true; ++ordersPlaced_;
    }
};