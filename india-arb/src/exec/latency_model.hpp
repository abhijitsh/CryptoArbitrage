// How long it takes us to act, and what that costs.
//
// Most backtests hardcode a single latency constant, which flatters the
// strategy twice over: it ignores the tail, and it makes every trade equally
// reachable. Real latency is a distribution with a fat right side, and it is
// precisely the slow tail that turns a profitable signal into a stale one.
//
// This model is fed by measured T1..T7 percentiles once the live recorder has
// run. Until then it uses a documented placeholder, and any result produced
// with placeholder latency must say so.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <random>

#include "../core/clock.hpp"

namespace arb {

struct LatencyConfig {
    // Percentiles in nanoseconds: p50, p90, p99, p99.9.
    // Placeholder values reflect the 60-120 ms round trips measured against
    // the public REST endpoints on 2026-08-20. A WebSocket path should be far
    // faster; these will be replaced by timings measured from a live run.
    std::array<Nanos, 4> percentiles{
        70'000'000ULL,    // p50   70 ms
        110'000'000ULL,   // p90  110 ms
        250'000'000ULL,   // p99  250 ms
        900'000'000ULL,   // p99.9 900 ms
    };

    bool enabled = true;          // ablation switch: model C' vs D
    std::uint64_t seed = 20260820;
    bool measured = false;        // true once fed from real T1..T7 data
};

class LatencyModel {
public:
    explicit LatencyModel(LatencyConfig cfg = {}) : cfg_(cfg), rng_(cfg.seed) {}

    // Draw one execution delay. Zero when disabled, which is the ablation
    // baseline and also the look-ahead-guard control: turning latency off must
    // make the strategy look BETTER, and if it doesn't the simulator is broken.
    Nanos draw() {
        if (!cfg_.enabled) return 0;
        const double u = unit_(rng_);
        const auto& p = cfg_.percentiles;
        // Piecewise-linear inverse CDF through the four known points.
        if (u < 0.50) return lerp(0.0, 0.50, p[0] / 2, p[0], u);
        if (u < 0.90) return lerp(0.50, 0.90, p[0], p[1], u);
        if (u < 0.99) return lerp(0.90, 0.99, p[1], p[2], u);
        return lerp(0.99, 1.00, p[2], p[3], u);
    }

    const LatencyConfig& config() const noexcept { return cfg_; }
    bool measured() const noexcept { return cfg_.measured; }
    bool enabled() const noexcept { return cfg_.enabled; }

private:
    static Nanos lerp(double u0, double u1, Nanos v0, Nanos v1, double u) {
        const double t = (u - u0) / (u1 - u0);
        return v0 + static_cast<Nanos>(t * static_cast<double>(v1 - v0));
    }

    LatencyConfig cfg_;
    std::mt19937_64 rng_;
    std::uniform_real_distribution<double> unit_{0.0, 1.0};
};

}  // namespace arb
