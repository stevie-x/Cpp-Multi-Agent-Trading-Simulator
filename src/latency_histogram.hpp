#pragma once
#include <vector>
#include <algorithm>
#include <numeric>
#include <cstdint>
#include <iostream>
#include <iomanip>
#include <string>
#include "rdtsc.hpp"

// FIX: the old print() clamped every value to 999,999 ns, silently hiding any
// latency above 1 ms. Values are now reported as measured.
struct LatencyHistogram {
    std::string label;
    std::vector<uint64_t> samples_cycles;

    explicit LatencyHistogram(std::string lbl) : label(std::move(lbl)) {
        samples_cycles.reserve(4096);
    }

    void record(uint64_t start_tsc, uint64_t end_tsc) {
        if (end_tsc > start_tsc) samples_cycles.push_back(end_tsc - start_tsc);
    }

    void print(const TscClock& clk = globalClock()) const {
        if (samples_cycles.empty()) { std::cout << "  [" << label << "] no samples\n"; return; }
        auto sorted = samples_cycles;
        std::sort(sorted.begin(), sorted.end());
        auto ns  = [&](uint64_t c) { return clk.to_ns(c); };
        auto pct = [&](double p) {
            size_t idx = static_cast<size_t>(p / 100.0 * sorted.size());
            if (idx >= sorted.size()) idx = sorted.size() - 1;
            return ns(sorted[idx]);
        };
        double avg = ns(static_cast<uint64_t>(
            std::accumulate(sorted.begin(), sorted.end(), uint64_t{0}) / sorted.size()));

        std::cout << "\n-- Latency: " << label << " --------------------------------\n"
                  << std::fixed << std::setprecision(1)
                  << "  samples : " << sorted.size()   << "\n"
                  << "  min     : " << ns(sorted.front()) << " ns\n"
                  << "  avg     : " << avg             << " ns\n"
                  << "  p50     : " << pct(50)         << " ns\n"
                  << "  p95     : " << pct(95)         << " ns\n"
                  << "  p99     : " << pct(99)         << " ns\n"
                  << "  p99.9   : " << pct(99.9)       << " ns\n"
                  << "  max     : " << ns(sorted.back()) << " ns\n";
        if (kTscIsWallClockNs)
            std::cout << "  note    : non-x86 build - timestamps are CLOCK_MONOTONIC ns, not TSC cycles\n";
    }
};