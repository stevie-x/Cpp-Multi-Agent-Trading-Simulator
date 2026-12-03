#pragma once
#include <time.h>
#include <cstdint>

// Cycle/time stamp source.
//   x86-64 : raw `rdtsc` (cycles, NOT serialised - fine for coarse stage timing,
//            use lfence/rdtscp if you need instruction-accurate numbers).
//   other  : CLOCK_MONOTONIC in nanoseconds (so on Apple Silicon this is exactly
//            as expensive as std::chrono::steady_clock - there is no TSC speed-up).
#if defined(__x86_64__) || defined(__i386__)
inline constexpr bool kTscIsWallClockNs = false;
inline uint64_t rdtsc() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}
#else
inline constexpr bool kTscIsWallClockNs = true;
inline uint64_t rdtsc() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + ts.tv_nsec;
}
#endif

struct TscClock {
    double ns_per_cycle = 1.0;

    // Calibrate by correlating the counter with CLOCK_MONOTONIC over 10 ms.
    void calibrate() {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        uint64_t r0 = rdtsc();
        do { clock_gettime(CLOCK_MONOTONIC, &t1); }
        while ((t1.tv_sec - t0.tv_sec) * 1'000'000'000LL +
               (t1.tv_nsec - t0.tv_nsec) < 10'000'000LL);
        uint64_t r1 = rdtsc();
        double elapsed_ns = (t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec);
        if (r1 > r0) ns_per_cycle = elapsed_ns / static_cast<double>(r1 - r0);
    }

    double to_ns(uint64_t cycles) const { return static_cast<double>(cycles) * ns_per_cycle; }
};

// FIX: previously never calibrated (default 0.333 ns/cycle was applied even on
// ARM where the counter is already in ns). Now calibrates once on first use.
inline TscClock& globalClock() {
    static TscClock clk = [] { TscClock c; c.calibrate(); return c; }();
    return clk;
}