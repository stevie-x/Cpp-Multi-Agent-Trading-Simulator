// Reproducible micro-benchmark: LimitOrderBook (std::map) vs FlatOrderBook (sorted vector).
// Workload per op: add a limit order + run the shared matcher, or cancel a recent order.
//
//   make bench && ./bench_book [ops=1000000] [runs=5] [seed=42] [spread=5.0]
//   spread = std-dev (in price units, tick 0.01) of order prices around the mid: small = deep, crowded book near
//   the touch; large = many distinct price levels. Run at least two spreads (e.g. 5 and 50) before claiming a winner.
//   Linux, pinned core:   taskset -c 2 ./bench_book 2000000 7
//
// Reports (a) throughput over several runs (min/median/max) with NO per-op timing, and
// (b) per-op latency percentiles from a separate pass, plus the measured cost of the
// timer itself so you can judge how much of each number is just clock overhead.
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>
#include "orderbook.hpp"
#include "flat_orderbook.hpp"
#include "matching_core.hpp"

using Clock = std::chrono::steady_clock;
struct Op { bool cancel; int cancelId; Order order; };

static std::vector<Op> makeOps(size_t n, uint32_t seed, double spread) {
    std::mt19937 rng(seed);
    std::normal_distribution<double> step(0.0, 0.2), noise(0.0, spread);
    static const char* names[] = {"a0","a1","a2","a3","a4","a5","a6","a7","a8","a9","a10","a11","a12","a13","a14","a15"};
    std::vector<int> ids; std::vector<Op> ops; ops.reserve(n);
    double mid = 1000.0;
    for (size_t i = 0; i < n; ++i) {
        mid = std::clamp(mid + step(rng), 900.0, 1100.0);
        if (!ids.empty() && rng() % 100 < 15) {
            size_t window = std::min<size_t>(ids.size(), 64);
            ops.push_back({true, ids[ids.size() - 1 - rng() % window], Order{}});
        } else {
            double px = std::round((mid + noise(rng)) * 100.0) / 100.0;
            Order o = Order::makeLimitOrder(names[rng() % 16], px, 1 + int(rng() % 5),
                                            (rng() & 1) ? Side::BUY : Side::SELL);
            ids.push_back(o.id);
            ops.push_back({false, 0, std::move(o)});
        }
    }
    return ops;
}

template <class Book>
static void apply(Book& b, const Op& op, std::unordered_map<std::string, Bot*>& idx,
                  std::string& out, int step, size_t& trades, size_t& rejects) {
    if (op.cancel) { b.cancelOrder(op.cancelId); return; }
    if (!b.addOrder(op.order)) ++rejects;
    out.clear();
    matching::matchBook(b, idx, out, step);
    trades += std::count(out.begin(), out.end(), '\n');
}

template <class Book>
static double throughput(const std::vector<Op>& ops, size_t& trades, size_t& rejects) {
    auto book = std::make_unique<Book>();
    std::unordered_map<std::string, Bot*> idx; std::string out; out.reserve(4096);
    trades = rejects = 0;
    auto t0 = Clock::now();
    for (size_t i = 0; i < ops.size(); ++i) apply(*book, ops[i], idx, out, int(i), trades, rejects);
    double s = std::chrono::duration<double>(Clock::now() - t0).count();
    return ops.size() / s;
}

// Latency pass: time BATCHES of 100 ops and report ns/op per batch. Timing single ops of a few hundred
// ns is meaningless when the clock ticks in ~1 us steps (as it does on recent macOS), so each sample here
// is the MEAN of 100 consecutive ops. Percentiles are therefore percentiles of 100-op averages - they hide
// single-op outliers and must be described that way.
template <class Book>
static std::vector<double> latencies(const std::vector<Op>& ops) {
    constexpr size_t B = 100;
    auto book = std::make_unique<Book>();
    std::unordered_map<std::string, Bot*> idx; std::string out; out.reserve(4096);
    size_t tr = 0, rj = 0; std::vector<double> lat; lat.reserve(ops.size() / B);
    for (size_t i = 0; i + B <= ops.size(); i += B) {
        auto t0 = Clock::now();
        for (size_t j = 0; j < B; ++j) apply(*book, ops[i + j], idx, out, int(i + j), tr, rj);
        lat.push_back(std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / B);
    }
    std::sort(lat.begin(), lat.end());
    return lat;
}

template <class Book>
static void report(const char* name, const std::vector<Op>& ops, int runs) {
    size_t trades = 0, rejects = 0;
    throughput<Book>(ops, trades, rejects);                               // warm-up (discarded)
    std::vector<double> tp;
    for (int r = 0; r < runs; ++r) tp.push_back(throughput<Book>(ops, trades, rejects));
    std::sort(tp.begin(), tp.end());
    auto lat = latencies<Book>(ops);
    auto pct = [&](double p) { return lat[std::min(lat.size() - 1, size_t(p / 100.0 * lat.size()))]; };
    std::cout << std::fixed << std::setprecision(2)
              << name << "\n  throughput : " << tp[tp.size() / 2] / 1e6 << " M ops/s median  (min "
              << tp.front() / 1e6 << ", max " << tp.back() / 1e6 << ", " << runs << " runs)\n"
              << std::setprecision(0)
              << "  mean ns/op : " << 1e9 / tp[tp.size() / 2] << "  (from median throughput)\n"
              << "  ns/op over 100-op batches : p50 " << pct(50) << "  p99 " << pct(99) << "  p99.9 " << pct(99.9)
              << "  max " << lat.back() << "\n"
              << "  trades " << trades << "  level-full rejects " << rejects << "\n\n";
}

int main(int argc, char** argv) {
    size_t n   = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1'000'000;
    int  runs  = argc > 2 ? std::atoi(argv[2]) : 5;
    uint32_t s = argc > 3 ? uint32_t(std::strtoul(argv[3], nullptr, 10)) : 42;
    double spread = argc > 4 ? std::atof(argv[4]) : 5.0;

    // Smallest non-zero step the clock reports = its effective resolution.
    double res = 1e18;
    for (int i = 0; i < 200000; ++i) {
        auto a = Clock::now(); auto b = Clock::now();
        double d = std::chrono::duration<double, std::nano>(b - a).count();
        if (d > 0 && d < res) res = d;
    }

    std::cout << "ops=" << n << " runs=" << runs << " seed=" << s << " spread=" << spread
              << "  sizeof(Order)=" << sizeof(Order) << "  compiler=" << __VERSION__
              << "\nclock resolution ~" << res << " ns (per-op timing is only meaningful well above this)\n\n";
    auto ops = makeOps(n, s, spread);
    report<LimitOrderBook>("LimitOrderBook (std::map levels)",  ops, runs);
    report<FlatOrderBook>("FlatOrderBook (sorted-vector levels)", ops, runs);
    return 0;
}