# Benchmarks

Every number below came from the command shown next to it, on the machine described here. Where a result
is a single run, it says so. Nothing here is an extrapolation.

## Environment

| | |
|---|---|
| Machine | MacBook Air, Apple M2, 8 cores |
| OS | macOS (version: run `sw_vers -productVersion` and fill in) |
| Compiler | g++ (Homebrew GCC 14.2.0_1), `-std=c++17` |
| Build flags | order book benchmark: `-O3 -DNDEBUG`; simulator and server: `-O2` |
| Core pinning / power | none; power state: fill in (plugged in / battery) |
| Commit | fill in: `git rev-parse --short HEAD` |

## 1. Order book: `std::map` levels vs sorted-vector levels

```bash
g++ -std=c++17 -O3 -DNDEBUG -Isrc -Iagents -pthread bench/bench_book.cpp -o bench_book   # or: make bench
./bench_book 2000000 7 42 5      # ops, runs, seed, price spread
./bench_book 2000000 7 42 50
```

Workload per operation: 85% add a limit order and run the shared matcher, 15% cancel one of the 64 most
recent orders; 16 agents; mid price follows a bounded random walk; order prices are normally distributed
around the mid with standard deviation = *spread* (price units, tick 0.01). Both books receive the identical
pre-generated op stream and produced identical trade counts (1,212,638 at spread 5; 1,114,702 at spread 50).
Throughput is the median of 7 runs after one discarded warm-up run.

| Spread | Book | Throughput (M ops/s) | min-max | Mean ns/op | p50 | p99 | p99.9 |
|---|---|---|---|---|---|---|---|
| 5 | `std::map` | 2.97 | 2.81-2.98 | 337 | 330 | 490 | 750 |
| 5 | sorted vector | 3.97 | 3.95-4.06 | 252 | 220 | 650 | 940 |
| 50 | `std::map` | 2.45 | 2.40-2.57 | 408 | 360 | 680 | 790 |
| 50 | sorted vector | 3.04 | 2.85-3.26 | 329 | 310 | 770 | 1050 |

Percentile columns are **percentiles of 100-operation batch means** (ns/op), not single-operation
latencies: the clock on this machine ticks in about 1,000 ns steps (the tool measures and prints this), so
timing individual ~300 ns operations is meaningless.

What this supports:
- The sorted-vector book has 1.34x (spread 5) and 1.24x (spread 50) the throughput, i.e. 25% and 19% less
  time per operation, and the advantage shrinks as the book gets deeper.
- It does **not** have better tail latency here: its batch p99 and p99.9 are higher at both spreads.

What it does not show:
- The books differ in more than contiguity: the `std::map` book allocates and frees a ~4 KB node for each
  level it creates or removes, while the vector book recycles rings through a spare list. Part of the gap
  may be allocation avoidance rather than cache-friendly search. A `malloc`/`free` profile would separate them.
- One machine, one compiler, a 2M-op synthetic workload, and the generated op stream can differ between
  compilers (unspecified argument evaluation order), so compare only like with like. The `max` values
  printed by the tool (3-18 us per batch mean) are likely OS scheduling or hash-table growth and are not reported.

## 2. Simulator: single-threaded loop vs 4-thread pipeline

```bash
make        # or the g++ line in the README
for i in 1 2 3 4 5 6 7 8 9 10; do ./trading_sim 40000 | grep -E "single:"; done
```

`trading_sim` runs each instrument twice, single-threaded and through the pipeline (feed -> bots ->
matcher -> logger over SPSC queues; the bot stage fans out to a thread pool sized to the hardware thread
count, 8 here). 40,000 ETH ticks (the file has 40,320 lines) and all 1,500 BTC ticks. Times are the wall times it prints
(microseconds); the pipeline time includes thread creation and join.

| Instrument | Single-threaded (median of 10) | Pipeline (median of 10) | Pipeline vs single |
|---|---|---|---|
| ETH, 40,000 ticks | 94,966 us (range 93,140-111,928) | 755,762 us (range 630,279-826,415) | ~8.0x slower |
| BTC, 1,500 ticks | 3,223 us (range 3,173-3,655) | 31,934 us (range 26,972-33,559) | ~9.9x slower |

Per tick that is about 2.4 us (single) versus 19 us (pipeline) for ETH.

Raw runs (single / pipeline, microseconds):

| Run | ETH single | ETH pipeline | BTC single | BTC pipeline |
|---|---|---|---|---|
| 1 | 111,928 | 735,131 | 3,655 | 33,559 |
| 2 | 100,702 | 630,279 | 3,223 | 26,972 |
| 3 | 94,670 | 755,388 | 3,173 | 31,984 |
| 4 | 93,140 | 783,915 | 3,214 | 31,433 |
| 5 | 95,262 | 769,264 | 3,243 | 31,884 |
| 6 | 94,378 | 826,415 | 3,183 | 30,869 |
| 7 | 96,279 | 812,199 | 3,216 | 32,079 |
| 8 | 96,217 | 716,446 | 3,222 | 31,641 |
| 9 | 94,169 | 727,772 | 3,297 | 32,169 |
| 10 | 94,400 | 756,136 | 3,330 | 32,860 |

Interpretation: the pipeline is much slower because each tick costs only about 2.4 us of bot, matching and
logging work, while the fan-out wakes pool threads (mutex + condition variable, six futures per tick) and the
three stage threads spin on `yield()`. That explanation is a **hypothesis consistent with the data, not a
profiled result**; a Time Profiler run (Instruments) would confirm where the time goes. The pipeline is kept
in the repo as a measured comparison, not as a performance feature.

## 3. HTTP service

```bash
# post_orders.lua: each wrk thread alternates a buy and a sell limit order at price 100, qty 1;
# buys use bot_id 1-8 and sells 9-16, so every second request fills and nothing is rejected.
for c in 1 16 64; do
  ./trading-server >/dev/null 2>&1 & SP=$!; sleep 1
  wrk -t$(( c < 4 ? 1 : 4 )) -c$c -d20s --latency -s bench/post_orders.lua http://localhost:8080
  kill $SP; wait $SP 2>/dev/null
done
```

wrk 4.2.0 and the server run on the **same machine over loopback**, so they compete for CPU. Fresh server
process per run, 20 s each, **one run per configuration**. cpp-httplib 0.46.0 with the listen backlog raised
from its default of 5 to 1,024 (set in `src/http_server.cpp`); at the default, bursts of 16-64 connections produced
connect errors in an earlier run.

| Connections | Requests/s | p50 | p99 | Requests | Errors |
|---|---|---|---|---|---|
| 1 | 26,621 | 27 us | 111 us | 535,100 | 0 |
| 16 | 135,033 | 84 us | 0.99 ms | 2,701,648 | 0 |
| 64 | 136,834 | 200 us | 24.2 ms | 2,739,601 | 0 |

Throughput saturates near 135k req/s; beyond about 16 connections only tail latency grows (p99 0.99 ms ->
24.2 ms), which is queueing behind a saturated server. At saturation each request costs about 7.4 us, versus
~0.3 us for the matching itself (section 1), so the HTTP stack and loopback dominate and the single book mutex
is unlikely to be the limit; this was not profiled.

Caveats: single runs; every second request produces a fill and all orders rest at one price, so the book
stays almost empty (this measures HTTP plus a trivially shallow book, not realistic order flow); no TLS,
no authentication, loopback only.

## 4. Correctness checks (not performance)

| Check | Result |
|---|---|
| `make test` on this machine | 8/8 unit tests, 23/23 regression tests, differential test passed (200,000 ops: map book == vector book == reference model) |
| `make test-san`, `make tsan` | clean (ASan, UBSan, TSan on queues, fan-out and pipeline) on Linux with GCC 13 during development; on macOS use `CXX=clang++` |
| Server smoke test | `curl`: orders match and fill at the resting price, cancel-by-returned-id removes the right order, NaN/fractional/zero inputs return 400, a 65th order at one level returns 503 |

## 5. What these numbers should not be used to claim

- Strategy quality: simulator P&L comes from a replay with passive-price fills and no latency model.
- Exchange-grade latency: no network, no persistence, one machine, and the matching path allocates
  (`std::string` agents, `to_string` trade lines).
- That multithreading helps: in section 2 it did not.
- Portability of the numbers to other CPUs or compilers without re-running the commands above.