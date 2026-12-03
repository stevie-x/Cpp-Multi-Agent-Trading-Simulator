// Regression tests: each one targets a specific bug fixed in this pass.
// Build/run:  make test
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "orderbook.hpp"
#include "flat_orderbook.hpp"
#include "matching_engine.hpp"
#include "flat_matching_engine.hpp"
#include "spsc_queue.hpp"
#include "async_logger.hpp"
#include "fix_parser.hpp"
#include "market_data.hpp"
#include "thread_pool.hpp"
#include "threaded_sim.hpp"
#include "../agents/random_bot.hpp"
#include "../agents/bollinger_bot.hpp"
#include "../agents/imbalance_bot.hpp"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "      FAILED: " #c "  (line " << __LINE__ << ")\n"; ++g_fail; } } while (0)
#define RUN(t) do { int before = g_fail; t; std::cout << (g_fail == before ? "  PASS " : "  FAIL ") << #t << "\n"; } while (0)
static bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }

using Index = std::unordered_map<std::string, Bot*>;

struct MapEngine {
    using Book = LimitOrderBook;
    static void match(Book& b, Index& idx, std::string& out, int ts) {
        std::vector<std::unique_ptr<Bot>> none; matchOrders(b, none, idx, out, ts);
    }
};
struct FlatEngine {
    using Book = FlatOrderBook;
    static void match(Book& b, Index& idx, std::string& out, int ts) {
        std::vector<std::unique_ptr<Bot>> none; matchOrdersFlat(b, none, idx, out, ts);
    }
};

static Order L(const char* a, double p, int q, Side s) { return Order::makeLimitOrder(a, p, q, s); }

// 1. Trade price must be the RESTING order's price (old code: always the ask's).
template <class E> void test_passive_price() {
    typename E::Book b; Index idx; std::string out;
    b.addOrder(L("A", 105.0, 1, Side::BUY));          // resting bid
    b.addOrder(L("B", 100.0, 1, Side::SELL));         // sell aggressor
    E::match(b, idx, out, 1);
    CHECK(out == "1,A,B,105.000000,1\n");

    out.clear();
    b.addOrder(L("C", 100.0, 1, Side::SELL));         // resting ask
    b.addOrder(L("D", 110.0, 1, Side::BUY));          // buy aggressor
    E::match(b, idx, out, 2);
    CHECK(out == "2,D,C,100.000000,1\n");
}

// 2. A resting market order must never print a trade at the sentinel price.
template <class E> void test_market_sentinel() {
    typename E::Book b; Index idx; std::string out;
    b.addOrder(Order::makeMarketOrder("Bob", 1, Side::BUY));
    E::match(b, idx, out, 1);
    CHECK(out.empty());
    b.addOrder(L("Alice", 100.0, 1, Side::SELL));
    E::match(b, idx, out, 2);
    CHECK(out == "2,Bob,Alice,100.000000,1\n");
}

// 3. Self-trade prevention: resting order is cancelled, no trade printed.
template <class E> void test_self_trade_prevention() {
    typename E::Book b; Index idx; std::string out;
    b.addOrder(L("A", 100.0, 1, Side::SELL));
    b.addOrder(L("A", 100.0, 1, Side::BUY));
    E::match(b, idx, out, 1);
    CHECK(out.empty());
    CHECK(!b.hasAsks());
    CHECK(b.hasBids());
    CHECK(b.orderIndex.size() == 1);
}

// 4. A level holds exactly 64 orders; the 65th is rejected WITHOUT corrupting the index.
template <class E> void test_level_capacity() {
    typename E::Book b;
    std::vector<int> ids;
    for (int i = 0; i < 64; ++i) { Order o = L("A", 100.0, 1, Side::BUY); CHECK(b.addOrder(o)); ids.push_back(o.id); }
    Order extra = L("A", 100.0, 1, Side::BUY);
    CHECK(!b.addOrder(extra));
    CHECK(b.orderIndex.size() == 64);
    CHECK(b.orderIndex.count(extra.id) == 0);
    CHECK(b.cancelOrder(ids.back()));                 // used to hit the wrong slot
    CHECK(b.cancelOrder(ids.front()));
    int dead = 0; for (auto& o : b.bestBidQueue()) if (o.quantity == 0) ++dead;
    CHECK(dead == 2);
}

// 5. orderIndex pointers survive many level insertions (FlatOrderBook used to dangle).
template <class E> void test_cancel_after_level_inserts() {
    typename E::Book b; Index idx; std::string out;
    Order a = L("A", 100.0, 5, Side::SELL);
    CHECK(b.addOrder(a));
    for (int p = 99; p >= 40; --p) CHECK(b.addOrder(L("B", double(p), 1, Side::SELL)));   // forces shifts / reallocation
    CHECK(b.cancelOrder(a.id));
    b.addOrder(L("C", 100.0, 100, Side::BUY));        // sweeps every live ask
    E::match(b, idx, out, 1);
    int lines = 0; for (char c : out) if (c == '\n') ++lines;
    CHECK(lines == 60);                               // 60 B orders, and the cancelled A must NOT fill
    CHECK(out.find(",A,") == std::string::npos || out.find(",C,A,") == std::string::npos);
    CHECK(!b.hasAsks());
}

// 6. Position/P&L accounting: long, short, flip, weighted average.
void test_pnl_accounting() {
    { RandomBot b("L"); b.recordTrade(100, 1, true); b.recordTrade(110, 1, false);
      CHECK(near(b.pnl(110), 10.0)); CHECK(near(b.realizedPnl, 10.0)); CHECK(b.position == 0); }   // old: 20
    { RandomBot b("S"); b.recordTrade(100, 1, false); b.recordTrade(90, 1, true);
      CHECK(near(b.pnl(90), 10.0)); CHECK(near(b.realizedPnl, 10.0)); }                            // old: 110
    { RandomBot b("F"); b.recordTrade(100, 1, true); b.recordTrade(110, 3, false);   // long 1 -> short 2
      CHECK(b.position == -2); CHECK(near(b.getAvgCostBasis(), 110.0)); CHECK(near(b.pnl(110), 10.0));
      b.recordTrade(100, 2, true);
      CHECK(b.position == 0); CHECK(near(b.realizedPnl, 30.0)); CHECK(near(b.pnl(100), 30.0)); }
    { RandomBot b("W"); b.recordTrade(100, 1, true); b.recordTrade(110, 1, true);
      CHECK(near(b.getAvgCostBasis(), 105.0)); }
}

// 7. Fills reach the bots through the shared matcher.
template <class E> void test_bots_receive_fills() {
    typename E::Book b; std::string out;
    RandomBot A("A"), B("B"); Index idx{{"A", &A}, {"B", &B}};
    b.addOrder(L("A", 105.0, 1, Side::BUY));
    b.addOrder(L("B", 100.0, 1, Side::SELL));
    E::match(b, idx, out, 1);
    CHECK(A.position == 1); CHECK(B.position == -1);
    CHECK(near(A.cash, Bot::INITIAL_CASH - 105.0)); CHECK(near(B.cash, Bot::INITIAL_CASH + 105.0));
}

// 7b. Position limits are enforced at FILL time, not just at order placement.
template <class E> void test_position_limit_enforced_at_fill() {
    typename E::Book b; std::string out;
    RandomBot A("A", 2), B("B", 10); Index idx{{"A", &A}, {"B", &B}};
    for (int i = 0; i < 5; ++i) b.addOrder(L("A", 100.0, 1, Side::BUY));
    for (int i = 0; i < 5; ++i) b.addOrder(L("B", 100.0, 1, Side::SELL));
    E::match(b, idx, out, 1);
    CHECK(A.position == 2);            // limit holds although 5 buys were resting
    CHECK(B.position == -2);
}

// 8. SPSC queue: 2M items, strict FIFO, no loss, two real threads (run under TSan: make tsan).
void test_spsc_stress() {
    SPSCQueue<uint64_t, 1024> q;
    const uint64_t N = 2'000'000;
    std::atomic<bool> abort{false};
    std::thread prod([&] {
        for (uint64_t i = 1; i <= N; ++i)
            while (!q.push(i)) { if (abort) return; std::this_thread::yield(); }
    });
    uint64_t expect = 1; bool ok = true;
    while (expect <= N) {
        if (auto v = q.pop()) { if (*v != expect) { ok = false; break; } ++expect; }
        else std::this_thread::yield();
    }
    abort = true; prod.join();
    CHECK(ok); CHECK(expect == N + 1);
}

// 9. AsyncLogger: destructor joins (used to std::terminate); bad path is survivable.
void test_async_logger() {
    const std::string path = "/tmp/_aslg_test.csv";
    { AsyncLogger lg(path); CHECK(lg.ok()); lg.writeHeader("h\n"); for (int i = 0; i < 1000; ++i) lg.log("row\n"); }
    std::ifstream in(path); int n = 0; std::string s; while (std::getline(in, s)) ++n;
    CHECK(n == 1001); std::remove(path.c_str());
    { AsyncLogger bad("/nonexistent_dir_xyz/a.csv"); CHECK(!bad.ok()); bad.log("x"); bad.stop(); bad.stop(); }
}

// 10. CSV reader skips header / blank / garbage / non-positive rows instead of throwing.
void test_market_data_robust() {
    const std::string path = "/tmp/_md_test.csv";
    { std::ofstream f(path);
      f << "timestamp,open,high,low,close,volume\n"
        << "1,10,11,9,10.5,100\n\n"
        << "garbage,row\n"
        << "3,10,11,9,0,5\n"                 // price 0 -> skipped
        << "4,10,11,9,12.5,7\r\n"
        << "\n\n"; }
    MarketData md; CHECK(md.loadCSV(path));
    int n = 0; double last = 0; while (md.hasNext()) { last = md.next().price; ++n; }
    CHECK(n == 2); CHECK(near(last, 12.5)); CHECK(md.skippedLines() >= 4);
    std::remove(path.c_str());
}

// 11. FIX: round trip, checksum/length verification, malformed input.
void test_fix() {
    FixBuilder fb;
    std::string raw = fb.newOrderSingle("C1", "TRADER", "ETHUSD", Side::SELL, 2500.5, 7);
    CHECK(fixVerify(raw));
    FixMessage m; CHECK(m.parse(raw));
    Order o = fixToOrder(m);
    CHECK(o.agent == "TRADER"); CHECK(o.quantity == 7); CHECK(o.side == Side::SELL); CHECK(near(o.price, 2500.5));
    std::string bad = raw; bad[bad.find("38=7") + 3] = '8';            // tamper with qty
    CHECK(!fixVerify(bad));
    FixMessage m2; CHECK(m2.parse("abc=1|35=D|49=A|38=0|40=2|44=1|54=1|"));   // used to throw from stoi
    bool threw = false; try { fixToOrder(m2); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
}

// 12. ThreadPool never has zero workers.
void test_thread_pool_min_one() {
    ThreadPool p(0);
    CHECK(p.threadCount() >= 1);
    auto f = p.submit([] {});
    CHECK(f.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
}

// 13. Lost-tick race: every bot must see every tick. Repeated to give the race a chance to fire.
struct CountBot : Bot {
    std::atomic<int> calls{0};
    CountBot() : Bot("Count") {}
    void onPriceUpdate(double, LimitOrderBook&, int) override { ++calls; }
    void onPriceUpdate(double, FlatOrderBook&,  int) override { ++calls; }
};
void test_threaded_sim_no_lost_ticks() {
    std::filesystem::create_directories("data");
    const std::string csv = "/tmp/_ts_test.csv";
    { std::ofstream f(csv); f << "ts,o,h,l,c,v\n"; for (int i = 0; i < 300; ++i) f << i << ",1,1,1," << (1000 + (i % 7)) << ",1\n"; }
    bool ok = true;
    for (int rep = 0; rep < 40 && ok; ++rep) {
        std::vector<std::unique_ptr<Bot>> bots;
        auto cb = std::make_unique<CountBot>(); CountBot* raw = cb.get();
        bots.push_back(std::move(cb));
        bots.push_back(std::make_unique<RandomBot>("R1", 10, 7u + rep));
        ThreadedSim sim("TEST", csv, bots, 300);
        sim.run();
        ok = (sim.ticksProcessed() == 300) && (raw->calls.load() == 300);
    }
    CHECK(ok);
    std::remove(csv.c_str());
}

// 13b. Feed back-pressure must not drop ticks (3000 ticks >> the 1024-slot tick queue,
//      with a deliberately slow consumer so the queue really fills).
struct SlowCountBot : Bot {
    std::atomic<int> calls{0};
    SlowCountBot() : Bot("SlowCount") {}
    void onPriceUpdate(double, LimitOrderBook&, int) override { ++calls; std::this_thread::sleep_for(std::chrono::microseconds(30)); }
    void onPriceUpdate(double, FlatOrderBook&,  int) override { ++calls; }
};
void test_threaded_sim_backpressure_no_drops() {
    std::filesystem::create_directories("data");
    const std::string csv = "/tmp/_ts_bp.csv";
    { std::ofstream f(csv); for (int i = 0; i < 3000; ++i) f << i << ",1,1,1," << (1000 + (i % 5)) << ",1\n"; }
    std::vector<std::unique_ptr<Bot>> bots;
    auto cb = std::make_unique<SlowCountBot>(); SlowCountBot* raw = cb.get();
    bots.push_back(std::move(cb));
    ThreadedSim sim("BP", csv, bots, 3000);
    sim.run();
    CHECK(sim.ticksProcessed() == 3000);
    CHECK(raw->calls.load() == 3000);        // old code: fewer, because full-queue retries ate CSV rows
    std::remove(csv.c_str());
}

// 14. The two bots that did not compile now compile and behave sanely.
void test_extra_bots_smoke() {
    LimitOrderBook lob; FlatOrderBook flat;
    BollingerBot bb("BB", 10, 1.5); ImbalanceBot ib("IB", 0.2);
    for (int t = 0; t < 400; ++t) {
        double px = 1000.0 + 10.0 * std::sin(t / 5.0);
        lob.bids.clear(); lob.asks.clear(); lob.orderIndex.clear();
        lob.addOrder(L("X", px - 1.0, 9, Side::BUY));                      // lopsided book -> imbalance > 0
        bb.onPriceUpdate(px, lob, t); ib.onPriceUpdate(px, lob, t);
        bb.onPriceUpdate(px, flat, t); ib.onPriceUpdate(px, flat, t);
    }
    CHECK(ib.toxicityScore() <= 1.0);          // used to exceed 1 and permanently disable the bot
    CHECK(bb.canBuy() && bb.canSell());
}

int main() {
    std::cout << "\n-- Regression tests ----------------------------------\n";
    RUN(test_passive_price<MapEngine>());          RUN(test_passive_price<FlatEngine>());
    RUN(test_market_sentinel<MapEngine>());        RUN(test_market_sentinel<FlatEngine>());
    RUN(test_self_trade_prevention<MapEngine>());  RUN(test_self_trade_prevention<FlatEngine>());
    RUN(test_level_capacity<MapEngine>());         RUN(test_level_capacity<FlatEngine>());
    RUN(test_cancel_after_level_inserts<MapEngine>()); RUN(test_cancel_after_level_inserts<FlatEngine>());
    RUN(test_bots_receive_fills<MapEngine>());     RUN(test_bots_receive_fills<FlatEngine>());
    RUN(test_position_limit_enforced_at_fill<MapEngine>()); RUN(test_position_limit_enforced_at_fill<FlatEngine>());
    RUN(test_pnl_accounting());
    RUN(test_spsc_stress());
    RUN(test_async_logger());
    RUN(test_market_data_robust());
    RUN(test_fix());
    RUN(test_thread_pool_min_one());
    RUN(test_threaded_sim_no_lost_ticks());
    RUN(test_threaded_sim_backpressure_no_drops());
    RUN(test_extra_bots_smoke());
    std::cout << (g_fail ? "\n  FAILURES: " : "\n  All regression tests passed.\n") << (g_fail ? std::to_string(g_fail) + "\n" : "");
    return g_fail ? 1 : 0;
}