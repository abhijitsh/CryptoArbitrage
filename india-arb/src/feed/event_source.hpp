// The single most important abstraction in this codebase.
//
// Live and backtest diverge HERE, at the source of events, and nowhere else.
// Everything downstream — the books, the spread calculation, the sizing, the
// cost engine — is one implementation with one set of bugs.
//
// The usual failure mode in trading systems is writing the live strategy, then
// writing a separate backtester that reimplements it, then watching the two
// drift apart over months until the backtest is measuring a strategy nobody
// runs. Putting the fork at the event source rather than at the strategy makes
// that drift structurally impossible rather than merely discouraged.
//
// The virtual call costs a few nanoseconds once per event, against the ~160 ns
// a book update takes. If profiling ever shows it matters it templates away
// without touching a line of strategy code.
#pragma once

#include <memory>

#include "../core/market_event.hpp"

namespace arb {

class IEventSource {
public:
    virtual ~IEventSource() = default;

    // Fill `out` with the next event in timestamp order.
    // Returns false when the stream is exhausted; a live source blocks instead.
    virtual bool next(MarketEvent& out) = 0;

    // For logs and the verification report.
    virtual const char* describe() const = 0;
};

// Applies an event to a set of books. Shared by every consumer so that
// "what an event means" is defined exactly once.
//
// Returns false if the book ended up unusable — sequence gap or disconnect —
// which is the caller's signal to stop trading that book until it re-seeds.
//
// Named apply_event, not apply: the book set is a std::array, so an unqualified
// apply(books, e) is found by ADL as std::apply and fails with an unreadable
// error about tuple_size. Found by the compiler, which is the point of -Werror.
template <class BookSet>
inline bool apply_event(BookSet& books, const MarketEvent& e) {
    auto& b = books[e.book()];
    switch (e.kind) {
        case EventKind::Snapshot:
            b.apply_snapshot(e.bid_span(), e.ask_span(), e.seq, e.exch_ts_ms, e.recv_ts);
            return b.ok();
        case EventKind::Delta:
            return b.apply_delta(e.side, e.price, e.qty, e.seq, e.exch_ts_ms, e.recv_ts)
                   && b.ok();
        case EventKind::Disconnect:
            b.invalidate(BookState::NeverSeeded);
            return false;
        case EventKind::Heartbeat:
            // A numbered heartbeat is a real message that changed nothing;
            // it must still advance the sequence or it reads as a gap.
            return e.seq ? b.advance_seq(e.seq) : b.ok();
    }
    return false;
}

}  // namespace arb
