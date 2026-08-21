// Executable spread and size selection.
//
// The v2 plan's central distinction, made concrete: an apparent spread is a
// difference of quoted prices; an executable spread is what you get after
// walking real depth on both sides for a real quantity, and it is a function
// of that quantity rather than a single number.
//
// Sizing maximizes NET PnL, not available volume and not gross edge. Because
// all six books are cache-resident, evaluating a ladder of candidate sizes
// costs microseconds — at this problem size the brute-force scan IS the
// optimal algorithm, so there is no solver and no dependency.
#pragma once

#include <algorithm>
#include <array>
#include <vector>

#include "../book/book.hpp"
#include "../cost/model.hpp"
#include "opportunity.hpp"

namespace arb {

struct StrategyConfig {
    // Candidate sizes, as fractions of one unit (1e8 = 1 BTC).
    // Deliberately spans four orders of magnitude: the interesting result is
    // usually that net edge is positive small and negative large.
    std::vector<Qty> ladder = {
        kQtyScale / 10000,   // 0.0001
        kQtyScale / 2000,    // 0.0005
        kQtyScale / 1000,    // 0.001
        kQtyScale / 500,     // 0.002
        kQtyScale / 200,     // 0.005
        kQtyScale / 100,     // 0.01
        kQtyScale / 50,      // 0.02
        kQtyScale / 20,      // 0.05
        kQtyScale / 10,      // 0.1
        kQtyScale / 4,       // 0.25
        kQtyScale / 2,       // 0.5
        kQtyScale,           // 1.0
    };

    Paise min_net_pnl = 0;            // below this, not worth the risk
    // Staleness bound, PER VENUE. One global threshold cannot work once the
    // venues publish at different rates: measured over 90 s of live feed,
    // CoinDCX pushes every ~1.0 s while WazirX BTC pushes every ~11.6 s. A
    // single 2 s bound would reject almost every WazirX BTC book as stale, and
    // a single 12 s bound would accept a CoinDCX book eleven updates out of
    // date. Both errors are silent and both change the results.
    //
    // These are event-driven feeds, so a quiet book is genuinely unchanged
    // rather than unobserved — the bound exists to catch a DEAD feed, not a
    // slow market, and is set well above each venue's observed cadence.
    Nanos max_book_age_ns = 2'000'000'000ULL;          // default / fallback
    Nanos max_age_by_venue[static_cast<std::size_t>(Venue::Count)] = {
        3'000'000'000ULL,    // CoinDCX  ~1.0 s cadence
        15'000'000'000ULL,   // Zebpay   5 s poll (monitoring only)
        30'000'000'000ULL,   // WazirX   ~2.9 s ETH, ~11.6 s BTC
    };

    Nanos max_age_for(Venue v) const noexcept {
        const auto i = static_cast<std::size_t>(v);
        return i < static_cast<std::size_t>(Venue::Count) ? max_age_by_venue[i]
                                                          : max_book_age_ns;
    }

    // Ablation model A. When false, the whole quantity is assumed to fill at
    // the touch price — the naive screen that ignores depth entirely and
    // motivates this project. Must be compared at the SAME sizes as the depth-
    // aware models, or the comparison measures size rather than liquidity.
    bool use_depth = true;
};

// Evaluate one venue pair at one quantity. No decisions, just arithmetic.
inline Opportunity evaluate_at(const Book& buy_book, const Book& sell_book,
                               Instr instr, Qty qty,
                               const CostEngine& costs,
                               bool use_depth = true) {
    Opportunity o;
    o.buy_venue  = buy_book.venue();
    o.sell_venue = sell_book.venue();
    o.instr      = instr;
    o.quantity   = qty;

    if (!buy_book.ok() || !sell_book.ok()) {
        o.reject = Reject::BookNotOk;
        return o;
    }

    o.buy_touch  = buy_book.best_ask();
    o.sell_touch = sell_book.best_bid();

    if (!use_depth) {
        // Model A: pretend unlimited liquidity sits at the touch. No walking,
        // no slippage, no partial fills. This is what a ticker-level screen
        // implicitly assumes, and the gap between this row and the next is
        // exactly the cost of that assumption.
        if (o.buy_touch == 0 || o.sell_touch == 0) {
            o.reject = Reject::NoQuantity;
            return o;
        }
        o.buy_fill  = Fill{qty, notional(o.buy_touch, qty), 1, true};
        o.sell_fill = Fill{qty, notional(o.sell_touch, qty), 1, true};
    } else {
        o.buy_fill  = buy_book.walk_buy(qty);
        o.sell_fill = sell_book.walk_sell(qty);
    }

    // Both legs must fill the same quantity or the position is not flat.
    // Take the smaller and re-walk, rather than pretending a half-filled
    // arbitrage is an arbitrage.
    const Qty tradeable = std::min(o.buy_fill.qty, o.sell_fill.qty);
    if (tradeable <= 0) {
        o.reject = Reject::NoQuantity;
        return o;
    }
    if (tradeable != qty && use_depth) {
        o.quantity  = tradeable;
        o.buy_fill  = buy_book.walk_buy(tradeable);
        o.sell_fill = sell_book.walk_sell(tradeable);
    }

    o.buy_vwap  = o.buy_fill.vwap();
    o.sell_vwap = o.sell_fill.vwap();
    o.gross_pnl = o.sell_fill.notional - o.buy_fill.notional;

    o.costs = costs.evaluate(o.buy_venue, o.sell_venue,
                             o.buy_fill, o.sell_fill,
                             o.buy_touch, o.sell_touch);

    o.net_pnl       = o.gross_pnl - o.costs.economic();
    o.cash_required = o.buy_fill.notional + o.costs.cash_out();

    if (o.gross_pnl <= 0)            o.reject = Reject::NegativeGross;
    else if (o.net_pnl <= 0)         o.reject = Reject::CostsExceedEdge;
    else                             o.reject = Reject::None;

    return o;
}

// Scan the ladder, return the size with the highest net PnL.
//
// Note it maximizes net, not gross: the largest gross edge is usually at the
// largest size, and the largest net edge usually is not, because slippage
// grows faster than depth.
inline Opportunity best_size(const Book& buy_book, const Book& sell_book,
                             Instr instr, const CostEngine& costs,
                             const StrategyConfig& cfg, Nanos now = 0) {
    Opportunity best;
    best.buy_venue  = buy_book.venue();
    best.sell_venue = sell_book.venue();
    best.instr      = instr;
    best.reject     = Reject::BookNotOk;

    if (!buy_book.ok() || !sell_book.ok()) return best;

    // Each leg is judged against its OWN venue's bound; the reported age is
    // still the worse of the two, because that is what the trade is exposed to.
    const Nanos buy_age  = buy_book.age_ns(now);
    const Nanos sell_age = sell_book.age_ns(now);
    const Nanos age = std::max(buy_age, sell_age);
    if (now != 0 && (buy_age  > cfg.max_age_for(buy_book.venue()) ||
                     sell_age > cfg.max_age_for(sell_book.venue()))) {
        best.book_age_ns = age;
        best.reject = Reject::Stale;
        return best;
    }

    bool found = false;
    for (const Qty q : cfg.ladder) {
        Opportunity o = evaluate_at(buy_book, sell_book, instr, q, costs, cfg.use_depth);
        o.book_age_ns = age;
        if (!found || o.net_pnl > best.net_pnl) {
            best = o;
            found = true;
        }
        // Once a leg stops filling completely, larger sizes only add slippage.
        if (!o.buy_fill.complete || !o.sell_fill.complete) break;
    }

    if (best.reject == Reject::None) {
        if (best.net_pnl < cfg.min_net_pnl) best.reject = Reject::BelowThreshold;
        else best.executable = true;
    }
    return best;
}

// Scan every directed pair of TRADEABLE venues for one instrument.
//
// Monitored venues are skipped here and nowhere else, so there is exactly one
// place to change if Zebpay ever gets a WebSocket. With CoinDCX and WazirX
// analysed and Zebpay monitored this yields two directed legs per instrument,
// four in total — down from twelve, and honest rather than twelve and
// contaminated by a 5 s sampling interval on 98% of the signal.
template <class BookSet>
inline std::vector<Opportunity> scan(const BookSet& books, Instr instr,
                                     const CostEngine& costs,
                                     const StrategyConfig& cfg, Nanos now = 0) {
    std::vector<Opportunity> out;
    out.reserve(kVenues * (kVenues - 1));
    for (std::size_t a = 0; a < kVenues; ++a) {
        if (!tradeable(static_cast<Venue>(a))) continue;
        for (std::size_t b = 0; b < kVenues; ++b) {
            if (a == b) continue;
            if (!tradeable(static_cast<Venue>(b))) continue;
            const Book& buy  = books[book_id(static_cast<Venue>(a), instr)];
            const Book& sell = books[book_id(static_cast<Venue>(b), instr)];
            out.push_back(best_size(buy, sell, instr, costs, cfg, now));
        }
    }
    return out;
}

}  // namespace arb
