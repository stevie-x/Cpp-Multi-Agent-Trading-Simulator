CXX      = g++
CXXFLAGS = -std=c++17 -O2 -Wall -Wextra -Isrc -Iagents -pthread

# FIX: headers are prerequisites too. Before, editing a .hpp did not trigger a rebuild, so
# `make` / `make test` silently ran STALE binaries after header-only changes.
HEADERS = $(wildcard src/*.hpp agents/*.hpp)

COMMON_SRCS = src/matching_engine.cpp src/flat_matching_engine.cpp src/market_data.cpp agents/bot.cpp agents/momentum_bot.cpp

# -- Simulator: ./trading_sim [ticks]  (default 500) -------------------------------
SRCS   = src/main.cpp $(COMMON_SRCS)
TARGET = trading_sim

.PHONY: all run server run-server linux test test-san tsan bench profile clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HEADERS)
	$(CXX) $(CXXFLAGS) $(SRCS) -o $(TARGET)

run: all
	./$(TARGET)

# -- HTTP server: POST /order, GET /orderbook, GET /orderbook/depth, GET /health ----
SERVER_SRCS = src/http_server.cpp src/matching_engine.cpp

server: $(SERVER_SRCS) $(HEADERS)
	$(CXX) $(CXXFLAGS) $(SERVER_SRCS) -o trading-server

run-server: server
	./trading-server

# Static Linux binary (build on Linux/WSL, not macOS)
linux: $(SERVER_SRCS) $(HEADERS)
	$(CXX) $(CXXFLAGS) -static -Wl,--whole-archive -lpthread -Wl,--no-whole-archive $(SERVER_SRCS) -o trading-server-linux

# -- Tests (asserts stay enabled: do NOT add -DNDEBUG here) ------------------------
TESTS = run_tests run_regressions run_differential

run_tests: tests/test_orderbook.cpp $(COMMON_SRCS) $(HEADERS)
	$(CXX) $(CXXFLAGS) tests/test_orderbook.cpp $(COMMON_SRCS) -o $@
run_regressions: tests/test_regressions.cpp $(COMMON_SRCS) $(HEADERS)
	$(CXX) $(CXXFLAGS) tests/test_regressions.cpp $(COMMON_SRCS) -o $@
run_differential: tests/test_differential.cpp $(COMMON_SRCS) $(HEADERS)
	$(CXX) $(CXXFLAGS) tests/test_differential.cpp $(COMMON_SRCS) -o $@

test: $(TESTS)
	./run_tests
	./run_regressions
	./run_differential

# Same tests under AddressSanitizer + UBSan
test-san:
	$(CXX) $(CXXFLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer tests/test_orderbook.cpp $(COMMON_SRCS) -o san_tests
	$(CXX) $(CXXFLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer tests/test_regressions.cpp $(COMMON_SRCS) -o san_regressions
	$(CXX) $(CXXFLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer tests/test_differential.cpp $(COMMON_SRCS) -o san_differential
	./san_tests && ./san_regressions && ./san_differential

# ThreadSanitizer: lock-free queues, the bot fan-out and the pipeline
tsan:
	$(CXX) $(CXXFLAGS) -O1 -g -fsanitize=thread tests/test_regressions.cpp $(COMMON_SRCS) -o tsan_regressions
	$(CXX) $(CXXFLAGS) -O1 -g -fsanitize=thread $(SRCS) -o tsan_sim
	./tsan_regressions && ./tsan_sim 3000

# -- Benchmark: ./bench_book [ops] [runs] [seed] -----------------------------------
bench: bench/bench_book.cpp $(HEADERS)
	$(CXX) -std=c++17 -O3 -DNDEBUG -Isrc -Iagents -pthread bench/bench_book.cpp -o bench_book
	@echo "built ./bench_book   (Linux: taskset -c 2 ./bench_book 2000000 7)"

# -- Profiling ----------------------------------------------------------------------
# Linux:  perf record -g ./trading_sim 100000 && perf report     (or build with -g and use flamegraph)
# macOS:  Instruments (Time Profiler) or `sample trading_sim 5`.  gprof is NOT supported on Apple Silicon.
profile: $(SRCS) $(HEADERS)
	$(CXX) $(CXXFLAGS) -pg $(SRCS) -o trading_sim_profile
	./trading_sim_profile 100000
	gprof trading_sim_profile gmon.out > profile.txt
	@echo "Profile written to profile.txt (Linux only)"

clean:
	rm -f $(TARGET) trading-server trading-server-linux trading_sim_profile $(TESTS) san_* tsan_* bench_book gmon.out