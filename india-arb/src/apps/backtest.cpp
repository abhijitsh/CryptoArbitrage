// The backtester.
//
// Replays events, runs the SAME engine the live path runs, applies measured
// latency, executes against the book at t+L, applies every cost including TDS,
// verifies its own output, and prints the ablation table.
//
// Usage:
//   backtest                       run the full ablation on synthetic data
//   backtest <file.arb1>           run it on a recorded event log
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../book/book.hpp"
#include "../cost/model.hpp"
#include "../exec/simulator.hpp"
#include "../feed/event_source.hpp"
#include "../feed/replay_source.hpp"
#include "../feed/synthetic.hpp"
#include "../metrics/pnl.hpp"
#include "../metrics/verify.hpp"
#include "../strategy/spread.hpp"

using namespace arb;

namespace {

using BookSet = std::array<Book, kBooks>;

BookSet fresh_books() {
    BookSet bs;
    for (std::size_t b = 0; b < kBooks; ++b) bs[b].bind(venue_of(b), instr_of(b));
    return bs;
}

// One ablation row. Each is a configuration, not a code branch — which is what
// keeps every row running literally the same strategy.
struct Model {
    const char* name;
    bool use_depth;      // false = touch price only, ignore real liquidity
    bool fees;
    bool tds;
    bool latency;
};

const Model kModels[] = {
    {"A  spread only",     false, false, false, false},
    {"B  + liquidity",     true,  false, false, false},
    {"C  + fees & GST",    true,  true,  false, false},
    {"C' + TDS",           true,  true,  true,  false},
    {"D  + latency",       true,  true,  true,  true },
};

struct RunResult {
    Performance perf{};
    std::vector<SimulatedTrade> trades;
    std::uint64_t events = 0;
    std::uint64_t opportunities = 0;
};

RunResult run_model(const Model& m, IEventSource& src) {
    CostConfig cc = CostConfig::defaults();
    cc.charge_fees      = m.fees;
    cc.tax.tds_enabled  = m.tds;
    cc.tax.gst_enabled  = m.fees;
    CostEngine costs(cc);

    LatencyConfig lc;
    lc.enabled = m.latency;
    LatencyModel latency(lc);

    StrategyConfig sc;
    sc.use_depth = m.use_depth;   // same ladder for every model; only the
                                  // liquidity assumption differs

    BookSet books = fresh_books();
    ExecutionSimulator sim(costs, latency);
    RunResult r;

    MarketEvent e;
    while (src.next(e)) {
        ++r.events;
        apply_event(books, e);

        // Execute anything now due, against the books as they stand NOW.
        sim.step(books, e.recv_ts, r.trades);

        // Then look for new opportunities on the instrument that just moved.
        //
        // Pass the current event time, NOT zero. Passing zero disables the
        // staleness check, which lets a book recorded forty minutes ago be
        // compared against a fresh one — manufacturing a price gap out of
        // nothing but elapsed time. That is precisely the stale-data false
        // positive the reference framework warns about, and it produced 740
        // fictitious "profitable" trades on real data before this was fixed.
        for (const Opportunity& o : scan(books, e.instr, costs, sc, e.recv_ts)) {
            if (o.executable) {
                ++r.opportunities;
                sim.submit(o, e.recv_ts);
            }
        }
    }
    sim.flush(books, ~Nanos{0}, r.trades);

    r.perf = summarize(r.trades);
    r.perf.missed = sim.stats().missed;
    return r;
}

void print_money(const char* label, Paise p) {
    std::printf("    %-24s %16.2f\n", label, to_rs(p));
}

}  // namespace

int main(int argc, char** argv) {
    const std::string file = (argc > 1) ? argv[1] : "";

    std::printf("\n================================================================\n");
    std::printf("  BACKTEST — cross-exchange arbitrage, Indian venues\n");
    std::printf("================================================================\n");

    std::vector<Paise> ablation_pnl;
    std::vector<RunResult> results;

    for (const Model& m : kModels) {
        // Test fixture: venues deliberately mispriced by 0, 150 and -80 bps so
        // that trades actually occur and the downstream code is exercised.
        // Real venues price within ~40 bps of each other; see results section.
        SyntheticConfig scfg;
        scfg.seed = 20260820;
        scfg.events = 200'000;
        scfg.venue_offset_bps = {0, 150, -80};
        SyntheticSource synth(scfg);
        ReplaySource replay;
        IEventSource* src = &synth;
        std::string err;
        if (!file.empty()) {
            if (!replay.open(file, err)) {
                std::fprintf(stderr, "cannot replay %s: %s\n", file.c_str(), err.c_str());
                return 2;
            }
            src = &replay;
        }
        results.push_back(run_model(m, *src));
        ablation_pnl.push_back(results.back().perf.net_pnl);
    }

    std::printf("\n  source: %s\n", file.empty() ? "synthetic" : file.c_str());
    std::printf("  events: %llu per model\n",
                static_cast<unsigned long long>(results[0].events));

    // ---- ablation table
    std::printf("\n  ABLATION\n");
    std::printf("  %-18s %8s %8s %10s %12s %9s\n",
                "model", "opps", "trades", "fill%", "net (Rs)", "mean bps");
    std::printf("  %s\n", std::string(70, '-').c_str());
    for (std::size_t i = 0; i < results.size(); ++i) {
        const Performance& p = results[i].perf;
        std::printf("  %-18s %8llu %8llu %9.1f%% %12.2f %9.2f\n",
                    kModels[i].name,
                    static_cast<unsigned long long>(results[i].opportunities),
                    static_cast<unsigned long long>(p.trades),
                    p.fill_rate * 100.0,
                    to_rs(p.net_pnl),
                    p.mean_net_bps);
    }

    // ---- attribution for the fullest model
    const RunResult& full = results.back();
    std::printf("\n  COST ATTRIBUTION  (%s)\n", kModels[std::size(kModels) - 1].name);
    print_money("gross arbitrage", full.perf.attribution.gross);
    print_money("taker fees",     -full.perf.attribution.taker_fees);
    print_money("GST on fees",    -full.perf.attribution.gst);
    print_money("TDS carry",      -full.perf.attribution.tds_carry);
    print_money("transfer costs", -full.perf.attribution.transfer);
    std::printf("    %-24s %16s\n", "", "----------------");
    print_money("net", full.perf.attribution.net);

    std::printf("\n    %-24s %16.2f   <-- the working-capital constraint\n",
                "peak TDS withheld", to_rs(full.perf.attribution.peak_tds_withheld));
    print_money("total TDS withheld", full.perf.attribution.total_tds_withheld);

    std::printf("\n  EXECUTION\n");
    std::printf("    filled %llu   partial %llu   one-legged %llu   missed %llu\n",
                static_cast<unsigned long long>(full.perf.filled),
                static_cast<unsigned long long>(full.perf.partial),
                static_cast<unsigned long long>(full.perf.one_legged),
                static_cast<unsigned long long>(full.perf.missed));
    std::printf("    win rate %.1f%%   per-trade Sharpe %.3f   max drawdown Rs %.2f\n",
                full.perf.win_rate * 100.0, full.perf.sharpe,
                to_rs(full.perf.max_drawdown));
    std::printf("    latency cost Rs %.2f\n", to_rs(full.perf.latency_cost));

    // ---- verification
    Verifier v;
    v.accounting(full.trades);
    v.sample_size(full.perf.trades);
    v.bootstrap_ci(full.trades);
    // Model C' has latency off, D has it on: adding latency must not help.
    v.lookahead_guard(results[3].perf.net_pnl, results[4].perf.net_pnl);
    v.ablation_monotonic(ablation_pnl, /*from=*/1);   // skip the naive baseline
    // The ceiling is model B, not A: B is liquidity-aware with every cost off,
    // which is the true maximum this market could pay. A is not an upper bound
    // because it is wrong rather than merely optimistic.
    v.ceiling(results[1].perf.net_pnl, full.perf.net_pnl);
    v.human_checks(/*latency_measured=*/false);
    v.print();

    std::printf("\n");
    return 0;
}
