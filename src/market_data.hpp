#pragma once
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>

// One row of OHLCV data. qty/bidVol/askVol are filled only by the live
// WebSocket feed (trade size and top-of-book volumes); CSV rows leave them 0.
struct MarketTick {
    long long timestamp = 0;
    double    open      = 0.0;
    double    high      = 0.0;
    double    low       = 0.0;
    double    price     = 0.0;   // close price
    double    volume    = 0.0;
    double    qty       = 0.0;
    double    bidVol    = 0.0;
    double    askVol    = 0.0;

    double imbalance() const {
        double t = bidVol + askVol;
        return t > 0.0 ? (bidVol - askVol) / t : 0.0;
    }
};

// MarketData - streaming CSV iterator, O(1) memory.
//
// FIXES: the old reader called std::stoll/stod without protection, so a blank
// line, a trailing "\n\n", a short row or a header in the middle of the file
// threw an uncaught exception and killed the run. Lines that do not parse
// (headers, blanks, garbage, non-positive prices) are now skipped and counted.
// hasNext() really means "a valid tick is available" (one-row lookahead).
class MarketData {
public:
    MarketData() = default;

    bool loadCSV(const std::string& filename) {
        if (file_.is_open()) file_.close();
        file_.clear();
        file_.open(filename);
        hasPending_ = false;
        skipped_    = 0;
        return file_.is_open();
    }

    bool hasNext() {
        if (hasPending_) return true;
        std::string line;
        while (file_.is_open() && std::getline(file_, line)) {
            if (parseLine(line, pending_)) { hasPending_ = true; return true; }
            ++skipped_;
        }
        return false;
    }

    // Returns a zeroed tick if called when hasNext() is false.
    MarketTick next() {
        if (!hasNext()) return MarketTick{};
        hasPending_ = false;
        return pending_;
    }

    // Rows skipped as unparsable (a header row counts as one).
    size_t skippedLines() const { return skipped_; }

private:
    std::ifstream file_;
    bool          hasPending_ = false;
    MarketTick    pending_{};
    size_t        skipped_    = 0;

    // Column order: timestamp, open, high, low, close, volume
    static bool parseLine(const std::string& line, MarketTick& t) {
        try {
            std::stringstream ss(line);
            std::string tok;
            MarketTick x{};
            auto field = [&](auto&& store) -> bool {
                if (!std::getline(ss, tok, ',')) return false;
                store(tok);
                return true;
            };
            if (!field([&](const std::string& v) { x.timestamp = std::stoll(v); })) return false;
            if (!field([&](const std::string& v) { x.open      = std::stod(v);  })) return false;
            if (!field([&](const std::string& v) { x.high      = std::stod(v);  })) return false;
            if (!field([&](const std::string& v) { x.low       = std::stod(v);  })) return false;
            if (!field([&](const std::string& v) { x.price     = std::stod(v);  })) return false;
            if (std::getline(ss, tok, ',')) { try { x.volume = std::stod(tok); } catch (...) {} }
            if (!std::isfinite(x.price) || x.price <= 0.0) return false;
            t = x;
            return true;
        } catch (...) {
            return false;
        }
    }
};