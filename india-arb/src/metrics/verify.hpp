// The verification report.
//
// A backtest that says "you made money" is worthless until someone has tried
// to break it. This module runs the checks that can be automated and, just as
// importantly, NAMES the ones that cannot.
//
// It never prints VERIFIED on its own authority. A program can establish that
// its arithmetic is self-consistent and its statistics are sound; it cannot
// establish that its conclusion is true. That needs the paper-trading
// comparison and a human, and both are listed as pending until done.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "../exec/trade.hpp"
#include "pnl.hpp"

namespace arb {

enum class CheckState : std::uint8_t { Pass, Fail, Warn, Pending };

struct Check {
    std::string name;
    CheckState  state = CheckState::Pending;
    std::string detail;
};

class Verifier {
public:
    void pass(std::string n, std::string d = "")  { add(std::move(n), CheckState::Pass, std::move(d)); }
    void fail(std::string n, std::string d = "")  { add(std::move(n), CheckState::Fail, std::move(d)); }
    void warn(std::string n, std::string d = "")  { add(std::move(n), CheckState::Warn, std::move(d)); }
    void pending(std::string n, std::string d = ""){ add(std::move(n), CheckState::Pending, std::move(d)); }

    void check(bool ok, std::string n, std::string d = "") {
        add(std::move(n), ok ? CheckState::Pass : CheckState::Fail, std::move(d));
    }

    // --- the automatable checks -----------------------------------------

    // Money must balance exactly. Integer arithmetic means there is no
    // rounding excuse: if rupees appear from nowhere, there is a bug.
    void accounting(const std::vector<SimulatedTrade>& trades) {
        Paise worst = 0;
        for (const SimulatedTrade& t : trades) {
            if (!t.flat()) continue;
            const Paise expect = t.actual_gross - t.costs.economic();
            const Paise resid  = t.actual_net - expect;
            if (resid > worst || -resid > worst) worst = resid < 0 ? -resid : resid;
        }
        check(worst == 0, "accounting identity",
              "max residual " + std::to_string(worst) + " paise");
    }

    // Sample size. A Sharpe ratio from twelve trades means nothing whatever.
    void sample_size(std::uint64_t trades, std::uint64_t minimum = 100) {
        if (trades >= minimum) {
            pass("sample size", std::to_string(trades) + " trades");
        } else {
            warn("sample size", std::to_string(trades) + " trades, minimum " +
                                std::to_string(minimum));
        }
    }

    // Is net PnL distinguishable from zero? Bootstrap the trade-level
    // distribution. If the interval spans zero there is no finding, only noise.
    void bootstrap_ci(const std::vector<SimulatedTrade>& trades, std::uint64_t seed = 20260820);

    // Adding latency must reduce PnL. If it does not, the simulator is reading
    // the book from the future. This is the single most valuable check here.
    void lookahead_guard(Paise pnl_zero_latency, Paise pnl_real_latency) {
        const bool ok = pnl_real_latency <= pnl_zero_latency;
        check(ok, "look-ahead guard",
              "zero-latency " + std::to_string(pnl_zero_latency) +
              " vs real " + std::to_string(pnl_real_latency) + " paise");
    }

    // The frictionless ceiling. Run with every cost switched off: that is the
    // absolute maximum this market could ever have paid. If the ceiling is
    // already small, no amount of engineering will help, and that is a
    // conclusion rather than a disappointment.
    void ceiling(Paise frictionless, Paise actual) {
        const double pct = frictionless > 0
                               ? 100.0 * static_cast<double>(actual) /
                                     static_cast<double>(frictionless)
                               : 0.0;
        char buf[160];
        std::snprintf(buf, sizeof buf,
                      "result is %.2f%% of the zero-friction maximum (%lld paise)",
                      pct, static_cast<long long>(frictionless));
        pass("frictionless ceiling", buf);
    }

    // Each row that adds a COST must not increase PnL.
    //
    // `from` skips the naive baseline. Model A is not "model B with a cost
    // removed" — it is a model that is simply WRONG about liquidity, sizing as
    // though unlimited depth sat at the touch. On real thin books that makes it
    // perform far worse than B, not better, because it sweeps deep into the
    // book at ruinous prices. Adding liquidity awareness is better information,
    // not an extra constraint, so A -> B may legitimately improve. Everything
    // from B onward adds real costs and must decline.
    void ablation_monotonic(const std::vector<Paise>& by_model, std::size_t from = 1) {
        for (std::size_t i = from + 1; i < by_model.size(); ++i) {
            if (by_model[i] > by_model[i - 1]) {
                fail("ablation monotonic",
                     "row " + std::to_string(i) + " improved on row " +
                     std::to_string(i - 1) + " — adding a cost cannot help");
                return;
            }
        }
        pass("ablation monotonic",
             std::to_string(by_model.size() - from) + " cost rows checked");
    }

    // --- the ones a machine cannot do -----------------------------------
    void human_checks(bool latency_measured) {
        pending("paper-trade agreement", "requires a live run over the same period");
        pending("hand recomputation",    "10 random trades, recomputed from raw books");
        pending("independent reimplementation", "research/crosscheck.py");
        if (!latency_measured) {
            warn("latency model", "placeholder distribution, not measured from live T1..T7");
        } else {
            pass("latency model", "fitted from measured stage timestamps");
        }
    }

    // --- output ----------------------------------------------------------
    bool verified() const {
        for (const Check& c : checks_)
            if (c.state == CheckState::Fail || c.state == CheckState::Pending) return false;
        return true;
    }

    void print(std::FILE* out = stdout) const {
        std::fprintf(out, "\nVERIFICATION REPORT\n\n");
        for (const Check& c : checks_) {
            const char* s = "?";
            switch (c.state) {
                case CheckState::Pass:    s = "PASS";    break;
                case CheckState::Fail:    s = "FAIL";    break;
                case CheckState::Warn:    s = "WARN";    break;
                case CheckState::Pending: s = "PENDING"; break;
            }
            std::fprintf(out, "  %-28s %-8s %s\n", c.name.c_str(), s, c.detail.c_str());
        }
        int fails = 0, warns = 0, pend = 0;
        for (const Check& c : checks_) {
            if (c.state == CheckState::Fail) ++fails;
            if (c.state == CheckState::Warn) ++warns;
            if (c.state == CheckState::Pending) ++pend;
        }
        std::fprintf(out, "\n  STATUS: %s  —  %d failures, %d warnings, %d pending\n",
                     verified() ? "VERIFIED" : "NOT VERIFIED", fails, warns, pend);
        if (!verified()) {
            std::fprintf(out,
                "  Results below are reported but must not be quoted as findings\n"
                "  until the failures are fixed and the pending checks are done.\n");
        }
    }

    const std::vector<Check>& checks() const noexcept { return checks_; }

private:
    void add(std::string n, CheckState s, std::string d) {
        checks_.push_back(Check{std::move(n), s, std::move(d)});
    }
    std::vector<Check> checks_;
};

}  // namespace arb

#include <algorithm>
#include <random>

namespace arb {

inline void Verifier::bootstrap_ci(const std::vector<SimulatedTrade>& trades,
                                   std::uint64_t seed) {
    std::vector<Paise> pnl;
    pnl.reserve(trades.size());
    for (const SimulatedTrade& t : trades) if (t.flat()) pnl.push_back(t.actual_net);

    if (pnl.size() < 30) {
        warn("bootstrap CI", "only " + std::to_string(pnl.size()) +
                             " trades, too few to resample meaningfully");
        return;
    }

    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<std::size_t> pick(0, pnl.size() - 1);
    constexpr int kResamples = 2000;

    std::vector<double> means;
    means.reserve(kResamples);
    for (int r = 0; r < kResamples; ++r) {
        long double s = 0;
        for (std::size_t i = 0; i < pnl.size(); ++i)
            s += static_cast<long double>(pnl[pick(rng)]);
        means.push_back(static_cast<double>(s / static_cast<long double>(pnl.size())));
    }
    std::sort(means.begin(), means.end());
    const double lo = means[static_cast<std::size_t>(0.025 * kResamples)];
    const double hi = means[static_cast<std::size_t>(0.975 * kResamples)];

    char buf[200];
    std::snprintf(buf, sizeof buf,
                  "95%% CI on mean trade PnL: [%.0f, %.0f] paise", lo, hi);

    if (lo <= 0.0 && hi >= 0.0) {
        fail("bootstrap CI", std::string(buf) + " — spans zero, no finding");
    } else {
        pass("bootstrap CI", buf);
    }
}

}  // namespace arb
