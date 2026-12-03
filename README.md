# C++ Multi-Agent Trading Simulator

![ci](https://github.com/stevie-x/Cpp-Multi-Agent-Trading-Simulator/actions/workflows/ci.yml/badge.svg)

A C++17 limit-order-book matching engine with simple trading bots, a multithreaded pipeline, and an HTTP
order-entry service. It is a solo learning project about order-book data structures, thread hand-off
and, above all, measuring them honestly. It is **not** a production exchange: it is in-memory, has no
persistence or authentication, and each book models a single instrument.

## What is measured (details and caveats in [BENCHMARKS.md](BENCHMARKS.md))

All numbers: Apple M2, 8 cores, GCC 14.2, `-O2/-O3`, one machine, no core pinning.

| Result | Value |
|---|---|
| Order book, `std::map` levels vs sorted-vector levels (2M ops, spread 5) | 2.97 vs 3.97 M ops/s (337 vs 252 ns/op) |
| Same, wide spread (50) | 2.45 vs 3.04 M ops/s (408 vs 329 ns/op) |
| HTTP service, 16 connections, loopback, same machine | ~135k req/s, p99 0.99 ms, 0 errors / 2.7M requests (single run) |
| 4-thread pipeline vs single-threaded loop, 40k ETH ticks | pipeline **~8x slower** (756 ms vs 95 ms, median of 10) |

The last row is a deliberate, honest negative result: per-tick work is only ~2.4 us, so the pipeline's
per-tick hand-off overhead outweighs any parallelism (see "Concurrency" below).

## Architecture

```
 data/*.csv ──► MarketData (streaming reader, skips bad rows)
                    │
   ┌────────────────┴──────────────────────────────────────────────┐
   │ Single-threaded runner          │ ThreadedSim (pipeline)       │
   │ tick → bots → book → match      │ feed ─SPSC→ bots ─SPSC→      │
   │      → trade log                │   matcher ─SPSC→ logger      │
   └────────────────┬────────────────┴──────────────────────────────┘
                    ▼
        matching::matchBook<Book>  (single shared matching loop)
           ├── LimitOrderBook  (std::map price levels)
           └── FlatOrderBook   (sorted-vector price levels)

 HTTP server (cpp-httplib): POST /order, GET /orderbook, GET /orderbook/depth, GET /health
```

| Component | File(s) | Notes |
|---|---|---|
| Order, market-order sentinels | `src/order.hpp` | `agent` is a `std::string` (small-string optimised, but the type is not trivially copyable) |
| Book (map) | `src/orderbook.hpp` | `std::map` of price → 64-slot ring buffer; node addresses never move |
| Book (vector) | `src/flat_orderbook.hpp` | Sorted `vector` of `{price, unique_ptr<ring>}`; best level at the back |
| Matching loop | `src/matching_core.hpp` | One template used by both books, the pipeline and the server |
| Ring buffer | `src/ring_buffer.hpp` | Fixed capacity 64; `push_back` reports failure |
| Queues / threads | `src/spsc_queue.hpp`, `src/thread_pool.hpp`, `src/async_logger.hpp`, `src/threaded_sim.hpp` | |
| Bots | `agents/` | Random, Momentum, RSI run in the simulator; Bollinger and Imbalance compile and are smoke-tested but are not in the default roster |
| HTTP server | `src/http_server.cpp` | Mutex-guarded book, atomic top-of-book cache |
| FIX 4.2 parser/builder | `src/fix_parser.hpp` | Round-trip and checksum/length verification tested; **not wired into the engine or server** |
| Latency tooling | `src/rdtsc.hpp`, `src/latency_histogram.hpp` | On ARM `rdtsc()` is `clock_gettime`, not a cycle counter |

## Design decisions and trade-offs

- **Cancels are lazy.** `cancelOrder` looks the order up in an `unordered_map<id, Order*>` and sets its
  quantity to 0 (O(1)); dead orders are skipped when they reach the front of their level. The cost: dead
  orders occupy ring slots until popped, and the top of book can briefly be a level with only dead
  orders (`pruneCancelled()` cleans this up; the HTTP server calls it).
- **Fixed-capacity levels fail loudly.** A level holds exactly 64 orders; `addOrder` returns `false`
  (the server answers `503`) instead of corrupting the index. Ring slots never move, so the raw
  pointers in the index stay valid. Books are non-copyable for the same reason.
- **Two book layouts, one matcher.** The vector book keeps the best level at the *back* (bids ascending,
  asks descending) so removing the best level is `pop_back` and new orders near the touch insert near
  the end. Levels own their rings through `unique_ptr`, so shifting levels never moves orders; emptied
  rings are recycled. Part of its speed-up may come from avoiding per-level allocation rather than from
  cache-friendly search; the two effects have not been separated.
- **Matching rules** (`matching_core.hpp`): price-time priority; the trade price is the **resting**
  (older) order's price; market orders are limit orders at an extreme price that are never used as a
  trade price; **self-trade prevention** cancels the resting order; a fill that would push a bot past
  `+-maxPosition` is refused and that order cancelled (bots only check limits when *placing* orders, and
  resting orders fill later).
- **Concurrency, precisely.** Stage-to-stage hand-off uses lock-free SPSC queues (acquire/release
  atomics, head and tail on separate cache lines). The per-tick bot fan-out uses a mutex +
  condition-variable thread pool, so the pipeline is *not* mutex-free. The logger queue spins when full
  (back-pressure). Only `Bot::position` is shared across threads and it is atomic.
- **Single-threaded is faster here.** ~2.4 us of work per tick cannot pay for waking pool threads six
  times per tick. The pipeline stays in the repo as a measured comparison.

## Build and run

Requirements: a C++17 compiler (g++ or clang++) and `make`. Optional: `wrk` (HTTP load test), Python 3
with pandas and matplotlib (`visualize.py`).

```bash
make test            # unit + regression + differential tests (asserts enabled)
make                 # builds ./trading_sim
./trading_sim 40000  # ticks per instrument (default 500); runs single-threaded and pipeline for ETH and BTC
python3 visualize.py # reads data/trade_log_*.csv and data/price_log_*.csv -> data/performance_dashboard.png
make bench           # builds ./bench_book (see BENCHMARKS.md)
make server && ./trading-server    # HTTP service on :8080
make test-san        # tests under ASan + UBSan   (macOS: make test-san CXX=clang++)
make tsan            # ThreadSanitizer on queues, fan-out and pipeline (macOS: CXX=clang++)
```

`./trading_sim` is seeded (bot seeds 1001-1003), so single-threaded results repeat run to run. Bot P&L
printed by the simulator is **not** a strategy result: it is a random-walk-style replay with
passive-price fills and no latency model.

Data: `data/eth_1m.csv` (40,320 lines) and `data/btc_1m.csv` (1,500 lines) are 12-column kline-style
1-minute files without a header; columns 1-6 (timestamp, open, high, low, close, volume) are used.
Unparsable lines are skipped and counted.

## HTTP API

```bash
curl -s localhost:8080/health
curl -s -X POST localhost:8080/order -d '{"type":"limit","side":"sell","price":100,"quantity":5,"bot_id":1}'
curl -s -X POST localhost:8080/order -d '{"type":"limit","side":"buy","price":105,"quantity":3,"bot_id":2}'
curl -s localhost:8080/orderbook
curl -s localhost:8080/orderbook/depth
curl -s -X POST localhost:8080/order -d '{"type":"cancel","order_id":0}'
```

| Request | Fields | Success response |
|---|---|---|
| `POST /order` limit | `side` buy/sell, `price` (0, 1e9], `quantity` integer 1..1,000,000, optional `bot_id` | `200 {"status":"accepted","order_id":N,"filled":F}` |
| `POST /order` market | `side`, `quantity`, optional `bot_id` | same; any unfilled remainder is cancelled (market orders never rest) |
| `POST /order` cancel | `order_id` (the id returned above) | `200 {"status":"cancelled"}` or `{"status":"not_found"}` |
| `GET /orderbook` | | `{"best_bid":..,"best_ask":..,"spread":..}` (0 for an empty side) |
| `GET /orderbook/depth` | | top 5 live levels per side |
| `GET /health` | | `{"status":"ok"}` |

Errors: `400 {"status":"rejected","reason":...}` for malformed input (unknown type/side, NaN/inf or
out-of-range price, fractional/zero/oversized quantity); `503` when the price level is full. The
`bot_id` becomes the order's agent (`bot_<id>`); self-trade prevention applies per agent. The top-of-book
cache stores bid and ask as two separate atomics, so a reader can briefly see a spread assembled from
two updates: fine for display, not for trading logic.

## Testing

| Suite | What it covers |
|---|---|
| `tests/test_orderbook.cpp` (8) | price-time priority, partial fills, cancels, market orders, multi-level sweeps, cost basis |
| `tests/test_regressions.cpp` (23) | one test per fixed bug: resting-order trade price, market sentinels, self-trade prevention, level capacity, stale pointers after level inserts, P&L (long/short/flip), fill-time position limits, SPSC 2M-item stress, logger, CSV reader, FIX round-trip, thread pool, lost-tick and back-pressure races |
| `tests/test_differential.cpp` | 200,000 seeded random adds/cancels: map book, vector book and an O(n) reference model must produce identical trades, cancel results and rejections |

Op streams are seeded, but argument evaluation order is unspecified in C++, so the exact stream (and
trade counts) can differ between compilers. Results are repeatable for a given compiler.

## Limitations

- Prices are `double` map keys (no integer ticks); orders never expire; one global mutex in the server.
- Not allocation-free: `std::string` agents and `to_string` trade lines are on the matching path.
- The live Binance WebSocket code (`src/websocket_feed.hpp`, `src/live_sim.hpp`) is **experimental**:
  not part of the default build or tests, needs libwebsockets/OpenSSL/nlohmann-json, and has no frame
  reassembly or reconnect logic. `src/transaction_cost.hpp` is not wired into any runner.
- The regime detector uses a 20-return autocorrelation window, which is statistically noisy.
- Benchmarks are single-machine and synthetic; see BENCHMARKS.md for what they do not show.

## Layout

```
agents/   bot.hpp, random_bot.hpp, momentum_bot.*, rsi_bot.hpp, bollinger_bot.hpp, imbalance_bot.hpp, regime_detector.hpp
src/      order, books, matching_core, spsc_queue, thread_pool, async_logger, threaded_sim, http_server, market_data, ...
tests/    test_orderbook.cpp, test_regressions.cpp, test_differential.cpp
bench/    bench_book.cpp
data/     eth_1m.csv, btc_1m.csv (+ generated logs)
```