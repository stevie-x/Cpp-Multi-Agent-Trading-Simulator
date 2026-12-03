#pragma once
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <sstream>
#include "order.hpp"

// FIX 4.2 parser + builder (NewOrderSingle 35=D, ExecutionReport 35=8).
// Uses '|' as the separator (SOH = 0x01 on the wire).
//
// FIXES: parse() no longer throws on a non-numeric tag (stoi); price()/qty()
// no longer throw on garbage; checksum (tag 10) and BodyLength (tag 9) can now
// be VERIFIED (previously they were only generated); fixToOrder() rejects
// non-positive quantity, bad limit price and unknown OrdType instead of
// silently building a bogus order.

// Checksum = sum of all bytes mod 256, as 3 digits.
inline std::string fixChecksum(const std::string& msg) {
    int sum = 0;
    for (unsigned char c : msg) sum += c;
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%03d", sum % 256);
    return buf;
}

// True iff tag 10 and tag 9 are both present and correct.
inline bool fixVerify(const std::string& raw, char sep = '|') {
    const std::string marker = std::string(1, sep) + "10=";
    auto p = raw.rfind(marker);
    if (p == std::string::npos || raw.size() < p + marker.size() + 3) return false;

    const std::string expected = raw.substr(p + marker.size(), 3);
    if (fixChecksum(raw.substr(0, p + 1)) != expected) return false;

    // BodyLength: bytes from after the "9=..<sep>" field up to and including the
    // separator that precedes "10=".
    const std::string nine = std::string(1, sep) + "9=";
    auto q = raw.find(nine);
    if (q == std::string::npos) return false;
    auto e = raw.find(sep, q + 1);
    if (e == std::string::npos || e > p) return false;
    try {
        size_t declared = std::stoul(raw.substr(q + nine.size(), e - (q + nine.size())));
        return declared == (p + 1) - (e + 1);
    } catch (...) { return false; }
}

struct FixMessage {
    std::unordered_map<int, std::string> fields;
    char separator = '|';

    bool parse(const std::string& raw) {
        fields.clear();
        std::istringstream ss(raw);
        std::string token;
        while (std::getline(ss, token, separator)) {
            if (token.empty()) continue;
            auto eq = token.find('=');
            if (eq == std::string::npos || eq == 0) continue;
            try { fields[std::stoi(token.substr(0, eq))] = token.substr(eq + 1); }
            catch (...) { /* non-numeric tag: ignore this field */ }
        }
        return !fields.empty() && fields.count(35);
    }

    std::string get(int tag, const std::string& def = "") const {
        auto it = fields.find(tag);
        return it != fields.end() ? it->second : def;
    }

    char        msgType()  const { return get(35).empty() ? '?' : get(35)[0]; }
    std::string clOrdId()  const { return get(11); }
    std::string symbol()   const { return get(55); }
    std::string sender()   const { return get(49); }
    double price() const { try { auto s = get(44); return s.empty() ? 0.0 : std::stod(s); } catch (...) { return 0.0; } }
    int    qty()   const { try { auto s = get(38); return s.empty() ? 0   : std::stoi(s); } catch (...) { return 0; } }
    Side   side()  const { return get(54) == "1" ? Side::BUY : Side::SELL; }
    bool   isMarket() const { return get(40) == "1"; }
    bool   isLimit()  const { return get(40) == "2"; }
};

struct FixBuilder {
    char sep = '|';

    std::string newOrderSingle(const std::string& clOrdId, const std::string& sender,
                               const std::string& symbol, Side side,
                               double price, int qty) const {
        std::string body;
        body += "35=D" + std::string(1, sep);
        body += "49=" + sender  + sep;
        body += "11=" + clOrdId + sep;
        body += "55=" + symbol  + sep;
        body += std::string("54=") + (side == Side::BUY ? "1" : "2") + sep;
        body += std::string("40=2") + sep;
        body += "44=" + std::to_string(price) + sep;
        body += "38=" + std::to_string(qty)   + sep;
        return wrap(body);
    }

    std::string executionReport(const std::string& clOrdId, const std::string& sender,
                                double fillPrice, int cumQty,
                                char ordStatus = '2', char execType = '2') const {
        std::string body;
        body += "35=8" + std::string(1, sep);
        body += "49="  + sender  + sep;
        body += "11="  + clOrdId + sep;
        body += "150=" + std::string(1, execType)  + sep;
        body += "39="  + std::string(1, ordStatus) + sep;
        body += "6="   + std::to_string(fillPrice) + sep;
        body += "14="  + std::to_string(cumQty)    + sep;
        return wrap(body);
    }

private:
    std::string wrap(const std::string& body) const {
        std::string msg = "8=FIX.4.2" + std::string(1, sep)
                        + "9=" + std::to_string(body.size()) + sep
                        + body;
        msg += "10=" + fixChecksum(msg) + sep;
        return msg;
    }
};

inline Order fixToOrder(const FixMessage& msg) {
    if (msg.msgType() != 'D')
        throw std::runtime_error("FIX: expected NewOrderSingle (35=D)");
    if (msg.sender().empty())
        throw std::runtime_error("FIX: missing SenderCompID (49)");
    if (msg.qty() <= 0)
        throw std::runtime_error("FIX: OrderQty (38) must be a positive integer");
    if (msg.isLimit()) {
        double px = msg.price();
        if (!std::isfinite(px) || px <= 0.0)
            throw std::runtime_error("FIX: limit order needs Price (44) > 0");
        return Order::makeLimitOrder(msg.sender(), px, msg.qty(), msg.side());
    }
    if (msg.isMarket())
        return Order::makeMarketOrder(msg.sender(), msg.qty(), msg.side());
    throw std::runtime_error("FIX: unsupported OrdType (40)");
}