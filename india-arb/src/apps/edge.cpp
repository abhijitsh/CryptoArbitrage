// The edge census.
//
// The backtester answers "how much money would this have made", and on real
// data it answers zero. That is a true statement and a useless one: zero
// trades produces zero of everything, including evidence. A reader cannot tell
// from it whether the edge was one basis point short of viable or two orders
// of magnitude short, and those are entirely different conclusions about
// arbitrage in Indian markets.
//
// So this program does not simulate trading. It walks every scan the strategy
// would have performed across the whole corpus and records the DISTRIBUTION of
// gross edge that was actually available, then sweeps the cost floor across it.
//
// Why a sweep rather than a verdict: the venue taker fees in cost/config.hpp
// are placeholders, and the file says so. A single number computed from them
// inherits their uncertainty and must not be published. Sweeping turns that
// weakness into the result — instead of "arbitrage is not viable at fees we
// invented", the output is the fee level at which it flips. Anyone holding the
// real schedule reads their own answer off the table, and the finding survives
// the schedule changing, which it does with every exchange promotion.
//
// The statutory costs are NOT swept. 1% TDS under s.194S, 18% GST on fees and
// the 270-day refund lag are law, not pricing, and the zero-fee row is
// therefore a genuine lower bound: it is the cost of arbitrage in India in a
// fantasy where trading is free.
//
// Usage:
//   edge <file.arb1> [more files...]
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "../book/book.hpp"
#include "../cost/model.hpp"
#include "../feed/replay_source.hpp"
#include "../strategy/spread.hpp"

using namespace arb;

namespace {

using BookSet = std::array<Book, kBooks>;

// Symmetric per-leg taker fees, in bps. Real venues differ from each other,
// but a two-dimensional sweep answers no question the total does not, and the
// total is what the trade actually pays.
constexpr double kFeeSweep[] = {0.0, 1.0, 2.0, 3.0, 5.0, 7.0, 10.0, 15.0, 20.0, 25.0, 35.0, 50.0};
constexpr std::size_t kFeeLevels = sizeof(kFeeSweep) / sizeof(kFeeSweep[0]);

// How long a touch price may sit unchanged before the book stops counting as
// a market.
//
// This is not the staleness check. Staleness asks "did the venue send anything
// recently"; a venue can resend the same dormant book forever and pass it. The
// question here is whether the quote is a live order or a resting one nobody
// has bothered to lift. It matters because WazirX is post-hack and documented
// in venues.hpp as showing four distinct ETH ask prices across 561 polls,
// sitting at exactly Rs 2,05,000.00 for forty-five minutes. Arbitrage measured
// against a price like that is arbitrage against an order that was not there.
//
// Five minutes is deliberately generous: CoinDCX reprices about once a second
// and WazirX BTC about every twelve, so a touch that has not moved in 300 s has
// missed roughly 300 CoinDCX updates and 25 of its own.
constexpr Nanos kDormancyNs = 300ULL * 1'000'000'000ULL;

// Per book: has the touch actually been moving?
struct Touch {
    Paise bid = 0;
    Paise ask = 0;
    Nanos last_change = 0;
    std::uint64_t updates = 0;
    std::uint64_t changes = 0;
    bool seen = false;

    void merge(const Touch& o) { updates += o.updates; changes += o.changes; }
};

// A fixed-bin histogram in basis points. Fixed bins rather than stored samples
// because the corpus is millions of scans and percentiles are all anyone
// wants; 0.1 bps resolution is far finer than the measurement deserves.
struct Hist {
    static constexpr double kLo   = -200.0;
    static constexpr double kHi   = 300.0;
    static constexpr double kStep = 0.1;
    static constexpr int    kBins = 5000;

    std::array<std::uint64_t, kBins> bins{};
    std::uint64_t under = 0;
    std::uint64_t over  = 0;
    std::uint64_t n     = 0;
    double        mx    = 0.0;
    bool          any   = false;
    long double   sum   = 0.0L;

    void add(double v) {
        ++n;
        sum += static_cast<long double>(v);
        if (!any || v > mx) { mx = v; any = true; }
        if (v < kLo)  { ++under; return; }
        if (v >= kHi) { ++over;  return; }
        const int i = static_cast<int>((v - kLo) / kStep);
        ++bins[static_cast<std::size_t>(i)];
    }

    void merge(const Hist& o) {
        for (std::size_t i = 0; i < static_cast<std::size_t>(kBins); ++i) bins[i] += o.bins[i];
        under += o.under;
        over  += o.over;
        n     += o.n;
        sum   += o.sum;
        if (o.any && (!any || o.mx > mx)) { mx = o.mx; any = true; }
    }

    double mean() const {
        return n == 0 ? 0.0 : static_cast<double>(sum / static_cast<long double>(n));
    }

    double pct(double p) const {
        if (n == 0) return 0.0;
        const auto target = static_cast<std::uint64_t>(p * static_cast<double>(n));
        std::uint64_t c = under;
        if (c > target) return kLo;
        for (std::size_t i = 0; i < static_cast<std::size_t>(kBins); ++i) {
            c += bins[i];
            if (c > target) return kLo + (static_cast<double>(i) + 0.5) * kStep;
        }
        return kHi;
    }
};

// One row of the sweep.
struct FeeRow {
    std::uint64_t viable = 0;      // scans the engine would actually have traded
    Hist          net;             // net bps at that fee level

    // Size, for the viable ones only. A basis point is a ratio and ratios do
    // not pay rent: +100 bps on a Rs 780 notional is Rs 7.80, which is not a
    // business. Stored as log10 of rupees so one histogram spans a Rs 100 trade
    // and a Rs 10,00,000 one.
    Hist notional_log10;
    Hist net_rs_log10;

    // TDS withheld divided by net profit, PER TRADE, as log10.
    //
    // Not median(withheld) / median(net): those are two independently taken
    // medians and their quotient is not the median quotient. Dividing them
    // gave a ratio that jumped non-monotonically with the fee level, which is
    // histogram quantisation rather than economics. This is the headline
    // number of the whole study, so it is measured on each opportunity and
    // the distribution of THAT is what gets reported.
    Hist ratio_log10;

    void merge(const FeeRow& o) {
        viable += o.viable;
        net.merge(o.net);
        notional_log10.merge(o.notional_log10);
        net_rs_log10.merge(o.net_rs_log10);
        ratio_log10.merge(o.ratio_log10);
    }
};

struct Census {
    std::uint64_t files  = 0;
    std::uint64_t events = 0;
    std::uint64_t scans  = 0;

    // Wall-clock actually covered by the events. Not the span between the
    // first and last file: a recorder that freezes leaves a hole that no
    // analysis can see unless it is measured here, from event timestamps.
    std::uint64_t covered_ns = 0;

    // Time both tradeable venues held a valid book at once, per instrument.
    // An opportunity needs two live books, so this - not the event count - is
    // the real sample size.
    std::array<std::uint64_t, kInstrs> joint_ok_ns{};
    std::array<std::uint64_t, kInstrs> coindcx_ok_ns{};
    std::array<std::uint64_t, kInstrs> wazirx_ok_ns{};

    std::array<std::uint64_t, 8> reject{};   // indexed by Reject

    // Gross edge at the smallest ladder rung, where slippage is least and the
    // figure is therefore the most generous honest reading of what was on offer.
    Hist gross;

    std::array<FeeRow, kFeeLevels> fee{};
    FeeRow placeholder{};   // the schedule currently in cost/config.hpp

    // The same census again, counting only scans where BOTH touches have moved
    // within kDormancyNs. If these two tables disagree, the difference is
    // arbitrage against resting orders.
    Hist gross_live;
    std::array<FeeRow, kFeeLevels> fee_live{};
    std::uint64_t scans_live = 0;

    std::array<Touch, kBooks> touch{};

    // Book age at the moment of the scan, in seconds. If viable opportunities
    // sit at a systematically higher age than scans in general, the edge is
    // not edge - it is one venue's book being read against another venue's
    // future, which is the stale-data false positive this project has already
    // been burned by once.
    Hist age_all_s;
    Hist age_viable_s;

    void merge(const Census& o) {
        files += o.files; events += o.events; scans += o.scans;
        covered_ns += o.covered_ns;
        for (std::size_t i = 0; i < kInstrs; ++i) {
            joint_ok_ns[i]   += o.joint_ok_ns[i];
            coindcx_ok_ns[i] += o.coindcx_ok_ns[i];
            wazirx_ok_ns[i]  += o.wazirx_ok_ns[i];
        }
        for (std::size_t i = 0; i < reject.size(); ++i) reject[i] += o.reject[i];
        gross.merge(o.gross);
        for (std::size_t i = 0; i < kFeeLevels; ++i) fee[i].merge(o.fee[i]);
        placeholder.merge(o.placeholder);
        gross_live.merge(o.gross_live);
        for (std::size_t i = 0; i < kFeeLevels; ++i) fee_live[i].merge(o.fee_live[i]);
        scans_live += o.scans_live;
        for (std::size_t i = 0; i < kBooks; ++i) touch[i].merge(o.touch[i]);
        age_all_s.merge(o.age_all_s);
        age_viable_s.merge(o.age_viable_s);
    }
};

// log10 of a rupee amount, floored so the histogram never sees -inf.
double log10_rs(double rs) {
    return rs <= 0.01 ? -2.0 : std::log10(rs);
}

void record_size(FeeRow& row, const Opportunity& o) {
    row.notional_log10.add(log10_rs(to_rs(o.buy_fill.notional)));
    row.net_rs_log10.add(log10_rs(to_rs(o.net_pnl)));
    const double net = to_rs(o.net_pnl);
    const double held = to_rs(o.costs.tds_withheld);
    if (net > 0.0 && held > 0.0) row.ratio_log10.add(std::log10(held / net));
}

BookSet fresh_books() {
    BookSet bs;
    for (std::size_t b = 0; b < kBooks; ++b) bs[b].bind(venue_of(b), instr_of(b));
    return bs;
}

// taker_bps is an integer field, so sweep points are whole bps.
CostConfig config_at_fee(double per_leg_bps) {
    CostConfig c = CostConfig::defaults();
    const auto taker = static_cast<std::int64_t>(per_leg_bps + 0.5);
    for (std::size_t v = 0; v < kVenues; ++v) c.venue[v].taker_bps = taker;
    c.charge_fees     = true;
    c.tax.gst_enabled = true;
    c.tax.tds_enabled = true;
    return c;
}

double to_hours(std::uint64_t ns) { return static_cast<double>(ns) / 3.6e12; }

bool run_file(const std::string& path, const std::vector<CostEngine>& engines,
              const CostEngine& placeholder, const StrategyConfig& sc, Census& out) {
    ReplaySource src;
    std::string err;
    if (!src.open(path, err)) {
        std::fprintf(stderr, "  skip %s: %s\n", path.c_str(), err.c_str());
        return false;
    }

    BookSet books = fresh_books();
    Nanos prev_ts = 0;

    MarketEvent e;
    while (src.next(e)) {
        ++out.events;

        // Account the interval that just elapsed against the book states that
        // held during it, before this event changes them.
        if (prev_ts != 0 && e.recv_ts > prev_ts) {
            const Nanos dt = e.recv_ts - prev_ts;
            out.covered_ns += dt;
            for (std::size_t i = 0; i < kInstrs; ++i) {
                const Instr in = static_cast<Instr>(i);
                const bool c_ok = books[book_id(Venue::CoinDCX, in)].ok();
                const bool w_ok = books[book_id(Venue::WazirX,  in)].ok();
                if (c_ok) out.coindcx_ok_ns[i] += dt;
                if (w_ok) out.wazirx_ok_ns[i]  += dt;
                if (c_ok && w_ok) out.joint_ok_ns[i] += dt;
            }
        }
        prev_ts = e.recv_ts;

        apply_event(books, e);

        // Is this book's touch actually moving, or is it a resting order?
        {
            const std::size_t bi = e.book();
            const Book& bk = books[bi];
            if (bk.ok()) {
                Touch& t = out.touch[bi];
                const Paise tb = bk.best_bid();
                const Paise ta = bk.best_ask();
                ++t.updates;
                if (!t.seen || tb != t.bid || ta != t.ask) {
                    t.bid = tb; t.ask = ta; t.seen = true;
                    t.last_change = e.recv_ts;
                    ++t.changes;
                }
            }
        }

        // Only the instrument that moved can have a new opportunity.
        for (std::size_t a = 0; a < kVenues; ++a) {
            if (!tradeable(static_cast<Venue>(a))) continue;
            for (std::size_t b = 0; b < kVenues; ++b) {
                if (a == b || !tradeable(static_cast<Venue>(b))) continue;

                const Book& buy  = books[book_id(static_cast<Venue>(a), e.instr)];
                const Book& sell = books[book_id(static_cast<Venue>(b), e.instr)];

                // The zero-fee engine decides the reject taxonomy: it is the
                // most permissive, so a pair it calls BookNotOk or Stale is
                // genuinely unusable rather than merely unprofitable.
                const Opportunity base = best_size(buy, sell, e.instr, engines[0], sc, e.recv_ts);
                ++out.scans;
                out.reject[static_cast<std::size_t>(base.reject)]++;

                if (base.reject == Reject::BookNotOk || base.reject == Reject::Stale) continue;
                if (base.buy_fill.notional == 0) continue;

                const Touch& tbuy  = out.touch[book_id(static_cast<Venue>(a), e.instr)];
                const Touch& tsell = out.touch[book_id(static_cast<Venue>(b), e.instr)];
                const bool live = tbuy.seen && tsell.seen &&
                                  e.recv_ts >= tbuy.last_change &&
                                  e.recv_ts >= tsell.last_change &&
                                  (e.recv_ts - tbuy.last_change)  <= kDormancyNs &&
                                  (e.recv_ts - tsell.last_change) <= kDormancyNs;

                const Opportunity small =
                    evaluate_at(buy, sell, e.instr, sc.ladder.front(), engines[0], true);
                if (small.buy_fill.notional != 0) out.gross.add(small.gross_bps());

                const double age_s = static_cast<double>(base.book_age_ns) / 1e9;
                out.age_all_s.add(age_s);

                out.fee[0].net.add(base.net_bps());
                if (base.executable) {
                    ++out.fee[0].viable;
                    out.age_viable_s.add(age_s);
                }
                if (live) {
                    ++out.scans_live;
                    if (small.buy_fill.notional != 0) out.gross_live.add(small.gross_bps());
                    out.fee_live[0].net.add(base.net_bps());
                    if (base.executable) { ++out.fee_live[0].viable; record_size(out.fee_live[0], base); }
                }

                for (std::size_t f = 1; f < kFeeLevels; ++f) {
                    const Opportunity o = best_size(buy, sell, e.instr, engines[f], sc, e.recv_ts);
                    if (o.buy_fill.notional == 0) continue;
                    out.fee[f].net.add(o.net_bps());
                    if (o.executable) ++out.fee[f].viable;
                    if (live) {
                        out.fee_live[f].net.add(o.net_bps());
                        if (o.executable) { ++out.fee_live[f].viable; record_size(out.fee_live[f], o); }
                    }
                }

                const Opportunity p = best_size(buy, sell, e.instr, placeholder, sc, e.recv_ts);
                if (p.buy_fill.notional != 0) {
                    out.placeholder.net.add(p.net_bps());
                    if (p.executable) ++out.placeholder.viable;
                }
            }
        }
    }
    ++out.files;
    return true;
}

void print_fee_row(const char* label, const FeeRow& r, std::uint64_t denom) {
    std::printf("    %-22s %12llu   %8.4f%%   %+8.2f   %+8.2f\n", label,
                (unsigned long long)r.viable,
                denom == 0 ? 0.0
                           : 100.0 * static_cast<double>(r.viable) / static_cast<double>(denom),
                r.net.any ? r.net.mx : 0.0, r.net.mean());
}

void report(const Census& c) {
    std::printf("\n================================================================\n");
    std::printf("  EDGE CENSUS - CoinDCX <-> WazirX, BTC_INR + ETH_INR\n");
    std::printf("================================================================\n\n");

    std::printf("  files            %llu\n", (unsigned long long)c.files);
    std::printf("  events           %llu\n", (unsigned long long)c.events);
    std::printf("  scans            %llu\n", (unsigned long long)c.scans);
    std::printf("  covered          %.1f h  of event time (recorder holes excluded)\n\n",
                to_hours(c.covered_ns));

    std::printf("  BOOK AVAILABILITY  (share of covered time with a valid book)\n");
    std::printf("    instrument     coindcx     wazirx       both      joint hours\n");
    for (std::size_t i = 0; i < kInstrs; ++i) {
        const double denom = c.covered_ns == 0 ? 1.0 : static_cast<double>(c.covered_ns);
        std::printf("    %-12s %8.1f%%   %8.1f%%   %8.1f%%   %10.1f\n",
                    name(static_cast<Instr>(i)),
                    100.0 * static_cast<double>(c.coindcx_ok_ns[i]) / denom,
                    100.0 * static_cast<double>(c.wazirx_ok_ns[i]) / denom,
                    100.0 * static_cast<double>(c.joint_ok_ns[i]) / denom,
                    to_hours(c.joint_ok_ns[i]));
    }

    std::printf("\n  SCAN OUTCOMES  (at zero fees - the most permissive floor)\n");
    for (std::size_t i = 0; i < c.reject.size(); ++i) {
        if (c.reject[i] == 0) continue;
        std::printf("    %-20s %12llu   %6.2f%%\n", name(static_cast<Reject>(i)),
                    (unsigned long long)c.reject[i],
                    c.scans == 0 ? 0.0
                                 : 100.0 * static_cast<double>(c.reject[i]) /
                                       static_cast<double>(c.scans));
    }

    std::printf("\n  GROSS EDGE AVAILABLE  (bps, smallest rung, %llu priced scans)\n",
                (unsigned long long)c.gross.n);
    if (c.gross.n > 0) {
        std::printf("    mean %+8.2f   p50 %+8.2f   p90 %+8.2f   p99 %+8.2f   p99.9 %+8.2f   max %+8.2f\n",
                    c.gross.mean(), c.gross.pct(0.50), c.gross.pct(0.90),
                    c.gross.pct(0.99), c.gross.pct(0.999), c.gross.mx);
    }

    std::printf("\n  TOUCH LIVENESS  (is the quote a market, or a resting order?)\n");
    std::printf("    book                    updates       moves    move rate\n");
    for (std::size_t b = 0; b < kBooks; ++b) {
        if (c.touch[b].updates == 0) continue;
        const double rate = 100.0 * static_cast<double>(c.touch[b].changes) /
                            static_cast<double>(c.touch[b].updates);
        std::printf("    %-8s %-10s %11llu %11llu %10.2f%%\n",
                    name(venue_of(b)), name(instr_of(b)),
                    (unsigned long long)c.touch[b].updates,
                    (unsigned long long)c.touch[b].changes, rate);
    }

    std::printf("\n  FEE SWEEP  (TDS + GST always charged; per-leg taker fee varies)\n");
    std::printf("    taker/leg              viable scans      share    best net    mean net\n");
    char label[64];
    for (std::size_t f = 0; f < kFeeLevels; ++f) {
        std::snprintf(label, sizeof(label), "%.0f bps%s", kFeeSweep[f],
                      f == 0 ? "  (statutory only)" : "");
        print_fee_row(label, c.fee[f], c.gross.n);
    }
    print_fee_row("configured schedule", c.placeholder, c.gross.n);

    std::printf("\n  LIVE-ONLY SWEEP  (both touches moved within %llu s)\n",
                (unsigned long long)(kDormancyNs / 1000000000ULL));
    std::printf("    %llu of %llu priced scans survive (%.2f%%)\n",
                (unsigned long long)c.gross_live.n, (unsigned long long)c.gross.n,
                c.gross.n == 0 ? 0.0
                               : 100.0 * static_cast<double>(c.gross_live.n) /
                                     static_cast<double>(c.gross.n));
    if (c.gross_live.n > 0) {
        std::printf("    gross  mean %+8.2f   p50 %+8.2f   p90 %+8.2f   p99 %+8.2f   max %+8.2f\n",
                    c.gross_live.mean(), c.gross_live.pct(0.50), c.gross_live.pct(0.90),
                    c.gross_live.pct(0.99), c.gross_live.mx);
    }
    std::printf("    taker/leg              viable scans      share    best net    mean net\n");
    char lab2[64];
    for (std::size_t f = 0; f < kFeeLevels; ++f) {
        std::snprintf(lab2, sizeof(lab2), "%.0f bps%s", kFeeSweep[f],
                      f == 0 ? "  (statutory only)" : "");
        print_fee_row(lab2, c.fee_live[f], c.gross_live.n);
    }

    std::printf("\n  BOOK AGE AT SCAN  (seconds; the staleness test)\n");
    std::printf("    all priced scans   p50 %6.2f   p90 %6.2f   p99 %6.2f\n",
                c.age_all_s.pct(0.50), c.age_all_s.pct(0.90), c.age_all_s.pct(0.99));
    std::printf("    viable scans       p50 %6.2f   p90 %6.2f   p99 %6.2f\n",
                c.age_viable_s.pct(0.50), c.age_viable_s.pct(0.90), c.age_viable_s.pct(0.99));
    std::printf("    If the second row is materially older than the first, the\n");
    std::printf("    edge is one venue being read against another venue's future.\n");

    std::printf("\n  SIZE OF THE VIABLE TRADES, AND WHAT TDS DOES TO THEM  (live-only)\n");
    std::printf("    Withheld is 1%% of notional under s.194S, returned in %d days. The\n",
                CostConfig::defaults().tax.refund_days);
    std::printf("    last column annualises net/withheld: what a rupee of withheld\n");
    std::printf("    capital earns while the refund is outstanding. Compare it against\n");
    std::printf("    the %.2f%%/yr that capital is assumed to cost. (*) w/profit is the\n"
                "    MEDIAN PER-TRADE ratio, not median withheld over median net.\n\n",
                static_cast<double>(CostConfig::defaults().tax.carry_annual_bps) / 100.0);
    std::printf("    taker/leg      median notional   median net    withheld"
                "   w/profit*  return on withheld\n");
    char lab3[64];
    const double days = static_cast<double>(CostConfig::defaults().tax.refund_days);
    for (std::size_t f = 0; f < kFeeLevels; ++f) {
        if (c.fee_live[f].viable == 0) continue;
        std::snprintf(lab3, sizeof(lab3), "%.0f bps", kFeeSweep[f]);
        const double notl = std::pow(10.0, c.fee_live[f].notional_log10.pct(0.50));
        const double net  = std::pow(10.0, c.fee_live[f].net_rs_log10.pct(0.50));
        const double held = notl * static_cast<double>(CostConfig::defaults().tax.tds_bps) / 10000.0;
        // Per-trade ratio, median of the distribution - not a quotient of medians.
        const double ratio = std::pow(10.0, c.fee_live[f].ratio_log10.pct(0.50));
        std::printf("    %-12s %16.2f %12.2f %11.2f %10.1fx %16.2f%%\n", lab3, notl, net, held,
                    ratio,
                    ratio <= 0.0 ? 0.0 : 100.0 * (1.0 / ratio) * (365.0 / days));
    }

    std::printf("\n  The gap between the two sweeps is the price of believing a\n");
    std::printf("  quote that had stopped moving.\n");

    std::printf("\n  The zero-fee row is the lower bound: TDS carry and nothing\n");
    std::printf("  else. It does not depend on any exchange's schedule, so if\n");
    std::printf("  nothing clears it, no fee schedule could have rescued the trade.\n");
    std::printf("  Where it is non-zero, the fee level that zeroes it out is the\n");
    std::printf("  break-even fee - the number this project should be quoting.\n\n");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: edge <file.arb1> [more files...]\n");
        return 2;
    }

    std::vector<CostEngine> engines;
    engines.reserve(kFeeLevels);
    for (std::size_t f = 0; f < kFeeLevels; ++f) engines.emplace_back(config_at_fee(kFeeSweep[f]));
    const CostEngine placeholder{CostConfig::defaults()};
    const StrategyConfig sc;

    // On the heap, not the stack. Census carries 26 histograms of 5000 bins
    // each; two of them on the stack overflows it before main does anything,
    // and the process dies with no output at all - which on this toolchain
    // looks exactly like the missing-DLL failure described in build.sh.
    auto total_p = std::make_unique<Census>();
    Census& total = *total_p;
    for (int i = 1; i < argc; ++i) {
        auto one_p = std::make_unique<Census>();
        Census& one = *one_p;
        if (!run_file(argv[i], engines, placeholder, sc, one)) continue;
        std::printf("  %-46s %9llu ev  %6.2f h  gross max %+7.2f bps\n",
                    argv[i], (unsigned long long)one.events, to_hours(one.covered_ns),
                    one.gross.any ? one.gross.mx : 0.0);
        std::fflush(stdout);
        total.merge(one);
    }

    report(total);
    return 0;
}
