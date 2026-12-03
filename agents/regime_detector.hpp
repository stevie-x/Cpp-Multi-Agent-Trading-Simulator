#pragma once
#include <deque>
#include <vector>
#include <cmath>
#include <string>

enum class Regime { TRENDING, MEAN_REVERT, UNDEFINED };

inline const char* regimeName(Regime r) {
    switch (r) {
        case Regime::TRENDING:    return "TRENDING";
        case Regime::MEAN_REVERT: return "MEAN_REVERT";
        default:                  return "UNDEFINED";
    }
}

class RegimeDetector {
public:
    int    volWindow  = 20;
    int    acfWindow  = 20;
    double acfThresh  = 0.15;
    double volThresh  = 0.002;

    Regime currentRegime = Regime::UNDEFINED;
    double lastVol       = 0.0;
    double lastAcf       = 0.0;

    void update(double price) {
        prices_.push_back(price);
        if ((int)prices_.size() > volWindow + 1) prices_.pop_front();
        if ((int)prices_.size() < volWindow + 1) { currentRegime = Regime::UNDEFINED; return; }

        std::vector<double> rets;
        rets.reserve(prices_.size() - 1);
        for (size_t i = 1; i < prices_.size(); ++i)
            rets.push_back(std::log(prices_[i] / prices_[i - 1]));

        double mean = 0.0;
        for (double r : rets) mean += r;
        mean /= rets.size();

        double var = 0.0;
        for (double r : rets) var += (r - mean) * (r - mean);
        lastVol = std::sqrt(var / rets.size());

        // FIX: standard lag-1 sample autocorrelation = sum(cross-products) / sum(squares).
        // The old code divided the cross-product sum by (n-1) but the variance by n,
        // biasing the estimate, and its 1e-12 guard compared a sum of squares of
        // ~1e-4-sized returns (~1e-7) against a constant chosen for variances.
        // CAUTION: with a 20-return window the standard error of this estimate is
        // about 0.22, so the 0.15 threshold classifies mostly noise.
        double cov = 0.0;
        for (size_t i = 1; i < rets.size(); ++i)
            cov += (rets[i] - mean) * (rets[i - 1] - mean);
        lastAcf = (var > 1e-18) ? cov / var : 0.0;

        if      (lastAcf >  acfThresh) currentRegime = Regime::TRENDING;
        else if (lastAcf < -acfThresh) currentRegime = Regime::MEAN_REVERT;
        else                           currentRegime = Regime::UNDEFINED;
    }

    bool isTrending()   const { return currentRegime == Regime::TRENDING; }
    bool isMeanRevert() const { return currentRegime == Regime::MEAN_REVERT; }

private:
    std::deque<double> prices_;
};