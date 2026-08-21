// W(t) — blockchain network state, per chain.
//
// The source paper defines W(t) = alpha*T_c(t) + beta*G_f(t), which adds
// minutes to dollars and is dimensionally incoherent. The v2 plan fixes that
// with min-max normalization and alpha + beta = 1. Three further things are
// needed before the number means anything, and they are implemented here:
//
//   1. PER CHAIN. Bitcoin and Ethereum fee and confirmation dynamics have
//      essentially nothing to do with each other. One W applied to both
//      teaches you nothing about either.
//
//   2. WINSORIZED. Min-max is brutally outlier-sensitive. One gas spike sets
//      G_max so high that every ordinary day compresses into the bottom few
//      percent and W stops discriminating at all — which would leave the
//      W-bucket analysis with empty buckets. Clip at p1/p99 first.
//
//   3. FIXED CALIBRATION WINDOW. Normalizing against a rolling window makes W
//      adaptive but non-stationary, so W = 0.7 in March would mean something
//      different from W = 0.7 in June and the bucketed comparison would be
//      meaningless. The window is established once, written to config, and
//      held fixed; rolling is a robustness check, not the primary.
//
// alpha is ESTIMATED, not assumed — fitted offline by research/estimate_w.py
// and loaded here. If its bootstrap confidence interval spans most of [0,1],
// that is itself a finding: it means confirmation time and fee carry the same
// information and W adds nothing over either alone.
#pragma once

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>
#include <vector>

#include "../core/clock.hpp"
#include "../core/fixed.hpp"
#include "../core/ids.hpp"

namespace arb {

struct NetworkSample {
    std::uint64_t ts_ms = 0;
    double confirm_secs = 0.0;   // observed time to N confirmations
    double fee_native = 0.0;     // sat/vB for Bitcoin, gwei for Ethereum
};

// Calibration for one chain, produced offline and held fixed for a study.
struct WCalibration {
    double t_min = 0.0, t_max = 1.0;   // winsorized confirmation-time range
    double g_min = 0.0, g_max = 1.0;   // winsorized fee range
    double alpha = 0.5;                // weight on confirmation time
    double beta  = 0.5;                // weight on fee; alpha + beta == 1
    bool   fitted = false;             // false => defaults, not estimated

    // Reported by estimate_w.py. A wide interval is a result, not a defect.
    double alpha_ci_lo = 0.0, alpha_ci_hi = 1.0;
};

struct WState {
    double W = 0.0;
    double t_norm = 0.0, g_norm = 0.0;
    double alpha = 0.5, beta = 0.5;
    std::uint64_t ts_ms = 0;
    bool stale = true;        // no sample recent enough to trust
    bool fitted = false;      // calibration was estimated, not defaulted
};

class WEngine {
public:
    WEngine() = default;

    void calibrate(Chain c, const WCalibration& cal) {
        cal_[static_cast<std::size_t>(c)] = cal;
    }

    const WCalibration& calibration(Chain c) const {
        return cal_[static_cast<std::size_t>(c)];
    }

    // Feed one observation. Cheap; called on a slow timer from a separate
    // thread, never from the market-data path — network state changes on the
    // order of minutes while books change on the order of milliseconds, and
    // mixing those two clocks in one thread is how you get accidental blocking
    // on the hot path.
    void update(Chain c, const NetworkSample& s) {
        const std::size_t i = static_cast<std::size_t>(c);
        const WCalibration& k = cal_[i];

        WState w;
        w.ts_ms = s.ts_ms;
        w.alpha = k.alpha;
        w.beta  = k.beta;
        w.fitted = k.fitted;
        w.t_norm = norm(s.confirm_secs, k.t_min, k.t_max);
        w.g_norm = norm(s.fee_native,   k.g_min, k.g_max);
        w.W = k.alpha * w.t_norm + k.beta * w.g_norm;
        w.stale = false;
        state_[i] = w;
    }

    // W for a chain. `now_ms` marks it stale if the last sample is too old —
    // a W computed from an hour-old gas price is worse than no W at all,
    // because it looks authoritative.
    WState get(Chain c, std::uint64_t now_ms = 0, std::uint64_t max_age_ms = 600'000) const {
        WState w = state_[static_cast<std::size_t>(c)];
        if (now_ms && (w.ts_ms == 0 || now_ms - w.ts_ms > max_age_ms)) w.stale = true;
        return w;
    }

    WState get(Instr i, std::uint64_t now_ms = 0) const {
        return get(chain_of(i), now_ms);
    }

    // Load samples written by research/collectors/*.py.
    // Format: ts_ms,confirm_secs,fee_native   (header line skipped)
    bool load_csv(Chain c, const std::string& path, std::string& err) {
        std::FILE* f = std::fopen(path.c_str(), "r");
        if (!f) { err = "cannot open " + path; return false; }

        char line[512];
        bool first = true;
        std::size_t n = 0;
        NetworkSample last{};
        while (std::fgets(line, sizeof line, f)) {
            if (first) { first = false; if (line[0] < '0' || line[0] > '9') continue; }
            NetworkSample s{};
            unsigned long long ts = 0;
            if (std::sscanf(line, "%llu,%lf,%lf", &ts, &s.confirm_secs, &s.fee_native) == 3) {
                s.ts_ms = ts;
                last = s;
                ++n;
            }
        }
        std::fclose(f);
        if (n == 0) { err = "no samples in " + path; return false; }
        update(c, last);
        return true;
    }

private:
    static double norm(double v, double lo, double hi) {
        if (hi <= lo) return 0.0;
        return std::clamp((v - lo) / (hi - lo), 0.0, 1.0);
    }

    std::array<WCalibration, kChains> cal_{};
    std::array<WState, kChains> state_{};
};

// ---------------------------------------------------------------------------
// How W is USED.
//
// v2 Section 14 has this right and the TDS analysis reinforces it: with
// pre-positioned inventory on both venues, the arbitrage legs never touch a
// blockchain, so a high W must NOT veto a trade. Where W earns its place is
// the rebalancing decision, because the two routes have completely different
// tax treatment:
//
//   move coin on-chain   -> network fee + W-dependent confirmation delay,
//                           and NO TDS, because moving your own asset between
//                           your own accounts is not a sale
//   sell and rebuy       -> instant, no chain risk, but 1% withheld
//
// So W does not gate trading. It prices one side of a route choice.
// ---------------------------------------------------------------------------

enum class RebalanceRoute : std::uint8_t { OnChain, SellAndRebuy, Defer };

inline constexpr const char* name(RebalanceRoute r) noexcept {
    switch (r) {
        case RebalanceRoute::OnChain:      return "on-chain";
        case RebalanceRoute::SellAndRebuy: return "sell-and-rebuy";
        case RebalanceRoute::Defer:        return "defer";
        default:                           return "?";
    }
}

struct RouteDecision {
    RebalanceRoute route = RebalanceRoute::Defer;
    Paise  onchain_cost = 0;
    Paise  sell_cost    = 0;
    double w = 0.0;
    bool   w_stale = false;
};

// Choose between moving coin and selling it, given both priced costs and the
// current network state. `urgency` in [0,1] expresses how badly the inventory
// needs rebalancing; a high W makes the on-chain route slower and dearer, so a
// congested chain pushes toward selling despite the TDS, but only when the
// imbalance actually needs fixing now.
inline RouteDecision choose_route(Paise onchain_cost, Paise sell_cost,
                                  const WState& w, double urgency) {
    RouteDecision d;
    d.onchain_cost = onchain_cost;
    d.sell_cost = sell_cost;
    d.w = w.W;
    d.w_stale = w.stale;

    // Without a trustworthy W we cannot price the delay, so do not gamble on
    // a transfer that might take hours. Defer unless the need is urgent.
    if (w.stale) {
        d.route = urgency > 0.8 ? RebalanceRoute::SellAndRebuy : RebalanceRoute::Defer;
        return d;
    }

    // Congestion inflates the effective cost of the on-chain route: not the
    // fee itself, which is already in onchain_cost, but the risk carried while
    // the transfer is unconfirmed and the inventory is stranded.
    const auto effective_onchain =
        static_cast<Paise>(static_cast<double>(onchain_cost) * (1.0 + 2.0 * w.W));

    if (urgency < 0.2) { d.route = RebalanceRoute::Defer; return d; }
    d.route = (effective_onchain <= sell_cost) ? RebalanceRoute::OnChain
                                               : RebalanceRoute::SellAndRebuy;
    return d;
}

}  // namespace arb
