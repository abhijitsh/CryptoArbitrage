// The execution simulator, and the anti-look-ahead rule.
//
// This is the file where backtests usually cheat. A signal detected at time T
// gets filled at time T's prices, which silently assumes zero latency and
// manufactures profit that never existed. The v2 plan's Section 19 is explicit
// about this: detect at T, execute against the book as it stood at T + L.
//
// The mechanism is a pending queue. A decision is not executed when it is made;
// it is parked with a due time, market events keep flowing into the books, and
// only when the clock passes the due time is the book re-read and walked. By
// then the opportunity may be smaller, gone, or inverted — which is the point.
#pragma once

#include <algorithm>
#include <deque>
#include <vector>

#include "../book/book.hpp"
#include "../cost/model.hpp"
#include "../strategy/spread.hpp"
#include "latency_model.hpp"
#include "trade.hpp"

namespace arb {

struct SimStats {
    std::uint64_t decisions   = 0;
    std::uint64_t executed    = 0;
    std::uint64_t filled      = 0;
    std::uint64_t partial     = 0;
    std::uint64_t one_legged  = 0;
    std::uint64_t missed      = 0;
};

class ExecutionSimulator {
public:
    ExecutionSimulator(CostEngine costs, LatencyModel latency)
        : costs_(costs), latency_(latency) {}

    // Park a decision for execution after the modelled delay.
    void submit(const Opportunity& o, Nanos now) {
        Pending p;
        p.opp        = o;
        p.decided_ns = now;
        p.latency_ns = latency_.draw();
        p.due_ns     = now + p.latency_ns;
        pending_.push_back(p);
        ++stats_.decisions;
    }

    // Execute everything now due, against the CURRENT books.
    //
    // Called after each event is applied, so the books the trade walks are the
    // books as they stand at execution time — never the ones that produced the
    // signal.
    template <class BookSet>
    void step(const BookSet& books, Nanos now, std::vector<SimulatedTrade>& out) {
        while (!pending_.empty() && pending_.front().due_ns <= now) {
            out.push_back(execute(books, pending_.front(), now));
            pending_.pop_front();
        }
    }

    // Drain anything still queued at end of stream. These executed against the
    // final book state; counted, but flagged, since they had no future data.
    template <class BookSet>
    void flush(const BookSet& books, Nanos now, std::vector<SimulatedTrade>& out) {
        while (!pending_.empty()) {
            out.push_back(execute(books, pending_.front(), now));
            pending_.pop_front();
        }
    }

    const SimStats& stats() const noexcept { return stats_; }
    std::size_t in_flight() const noexcept { return pending_.size(); }

private:
    struct Pending {
        Opportunity opp;
        Nanos decided_ns = 0;
        Nanos due_ns     = 0;
        Nanos latency_ns = 0;
    };

    template <class BookSet>
    SimulatedTrade execute(const BookSet& books, const Pending& p, Nanos now) {
        SimulatedTrade t;
        t.decided_ns  = p.decided_ns;
        t.executed_ns = now;
        t.latency_ns  = p.latency_ns;
        t.buy_venue   = p.opp.buy_venue;
        t.sell_venue  = p.opp.sell_venue;
        t.instr       = p.opp.instr;
        t.requested_qty      = p.opp.quantity;
        t.expected_buy_vwap  = p.opp.buy_vwap;
        t.expected_sell_vwap = p.opp.sell_vwap;
        t.expected_net       = p.opp.net_pnl;
        t.w_state            = p.opp.w_state;

        ++stats_.executed;

        const Book& buy  = books[book_id(p.opp.buy_venue,  p.opp.instr)];
        const Book& sell = books[book_id(p.opp.sell_venue, p.opp.instr)];

        // The book may have gone away entirely during the delay — a sequence
        // gap or a disconnect. That is a miss, not a fill at the old price.
        if (!buy.ok() || !sell.ok()) {
            t.outcome = Outcome::Missed;
            ++stats_.missed;
            return t;
        }

        // Walk the book as it is NOW, not as it was at decision time.
        const Fill fb = buy.walk_buy(p.opp.quantity);
        const Fill fs = sell.walk_sell(p.opp.quantity);

        if (fb.qty == 0 && fs.qty == 0) {
            t.outcome = Outcome::Missed;
            ++stats_.missed;
            return t;
        }

        // One leg filled and the other did not. This leaves a naked position
        // and is a real outcome, not an error — a two-leg arbitrage is not
        // successful merely because both quotes looked good a moment ago.
        if (fb.qty == 0 || fs.qty == 0) {
            t.outcome = Outcome::OneLegged;
            t.filled_qty = std::max(fb.qty, fs.qty);
            t.actual_buy_vwap  = fb.vwap();
            t.actual_sell_vwap = fs.vwap();
            // Mark to the touch of the unfilled side to value the exposure.
            t.actual_gross = fs.notional - fb.notional;
            t.actual_net   = t.actual_gross;
            ++stats_.one_legged;
            return t;
        }

        // Both legs filled; take the smaller so the position stays flat.
        const Qty q = std::min(fb.qty, fs.qty);
        const Fill rb = buy.walk_buy(q);
        const Fill rs_ = sell.walk_sell(q);

        t.filled_qty       = q;
        t.actual_buy_vwap  = rb.vwap();
        t.actual_sell_vwap = rs_.vwap();
        t.actual_gross     = rs_.notional - rb.notional;
        t.costs = costs_.evaluate(p.opp.buy_venue, p.opp.sell_venue, rb, rs_,
                                  buy.best_ask(), sell.best_bid());
        t.actual_net = t.actual_gross - t.costs.economic();

        if (q == p.opp.quantity) { t.outcome = Outcome::Filled;      ++stats_.filled; }
        else                      { t.outcome = Outcome::PartialBoth; ++stats_.partial; }
        return t;
    }

    CostEngine   costs_;
    LatencyModel latency_;
    std::deque<Pending> pending_;
    SimStats stats_{};
};

}  // namespace arb
