// Timing helpers for the benchmarks.
//
// Reports distributions, never means. The mean update latency of an order book
// is close to useless — what determines whether you catch an opportunity is the
// tail, so p99 and p99.9 are the numbers that matter.
//
// Uses the CPU timestamp counter rather than steady_clock: on Windows,
// steady_clock resolves to roughly 100ns, which is coarser than the operations
// being measured. TSC gives cycle resolution. Its own read overhead is
// measured and reported so it can be subtracted mentally.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include <x86intrin.h>

namespace bench {

inline std::uint64_t tsc() noexcept {
    _mm_lfence();               // stop the read drifting past earlier work
    const std::uint64_t t = __rdtsc();
    _mm_lfence();
    return t;
}

// Cycles per nanosecond, measured against steady_clock.
inline double calibrate() {
    using clk = std::chrono::steady_clock;
    const auto t0 = clk::now();
    const std::uint64_t c0 = tsc();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(clk::now() - t0).count() < 200) {
        // spin
    }
    const std::uint64_t c1 = tsc();
    const auto t1 = clk::now();
    const double ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    return static_cast<double>(c1 - c0) / ns;
}

inline double g_cycles_per_ns = 1.0;

// Overhead of the measurement itself, in cycles.
inline std::uint64_t measure_overhead() {
    std::vector<std::uint64_t> s;
    s.reserve(10'000);
    for (int i = 0; i < 10'000; ++i) {
        const std::uint64_t a = tsc();
        const std::uint64_t b = tsc();
        s.push_back(b - a);
    }
    std::sort(s.begin(), s.end());
    return s[s.size() / 2];
}

struct Dist {
    std::string name;
    std::vector<std::uint64_t> cycles;

    void reserve(std::size_t n) { cycles.reserve(n); }
    void add(std::uint64_t c) { cycles.push_back(c); }

    double ns_at(double q) {
        if (cycles.empty()) return 0.0;
        auto idx = static_cast<std::size_t>(q * static_cast<double>(cycles.size() - 1));
        return static_cast<double>(cycles[idx]) / g_cycles_per_ns;
    }

    void finish() { std::sort(cycles.begin(), cycles.end()); }

    double mean_ns() const {
        if (cycles.empty()) return 0.0;
        long double s = 0;
        for (auto c : cycles) s += static_cast<long double>(c);
        return static_cast<double>(s / static_cast<long double>(cycles.size())) / g_cycles_per_ns;
    }
};

inline void header(const char* op) {
    std::printf("\n  %-18s %10s %9s %9s %9s %9s %9s\n",
                op, "impl", "p50", "p90", "p99", "p99.9", "max");
    std::printf("  %s\n", std::string(76, '-').c_str());
}

inline void row(const char* impl, Dist& d) {
    d.finish();
    std::printf("  %-18s %10s %8.1f %8.1f %8.1f %8.1f %8.1f   ns\n",
                "", impl, d.ns_at(0.50), d.ns_at(0.90), d.ns_at(0.99),
                d.ns_at(0.999), d.ns_at(1.0));
}

}  // namespace bench
