// Replay a recorded log and report how healthy each book actually was.
//
// Written because "the backtest found zero opportunities" has at least two
// very different causes — a feed that never produced a usable book, and a
// market that genuinely had no edge — and guessing between them is exactly
// the mistake this project keeps paying for. This distinguishes them.
//
//   usage: bookhealth <file.arb1>
#include <array>
#include <cstdio>
#include <string>

#include "../book/book.hpp"
#include "../feed/event_source.hpp"
#include "../feed/replay_source.hpp"

using namespace arb;

namespace {

struct Health {
    std::uint64_t events = 0, ok_after = 0, snapshots = 0, deltas = 0;
    std::uint64_t heartbeats = 0, disconnects = 0, gaps = 0, crossed = 0;
    Paise best_bid = 0, best_ask = 0;
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: bookhealth <file.arb1>\n");
        return 2;
    }
    ReplaySource src;
    std::string err;
    if (!src.open(argv[1], err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 2;
    }

    std::array<Book, kBooks> books;
    for (std::size_t b = 0; b < kBooks; ++b) books[b].bind(venue_of(b), instr_of(b));
    std::array<Health, kBooks> h{};

    MarketEvent e;
    std::uint64_t total = 0;
    while (src.next(e)) {
        ++total;
        const std::size_t b = e.book();
        Health& x = h[b];
        ++x.events;
        switch (e.kind) {
            case EventKind::Snapshot:   ++x.snapshots;   break;
            case EventKind::Delta:      ++x.deltas;      break;
            case EventKind::Heartbeat:  ++x.heartbeats;  break;
            case EventKind::Disconnect: ++x.disconnects; break;
        }
        const BookState before = books[b].state();
        apply_event(books, e);
        const BookState after = books[b].state();
        if (after == BookState::SequenceGap && before != BookState::SequenceGap) ++x.gaps;
        if (after == BookState::Crossed && before != BookState::Crossed) ++x.crossed;
        if (after == BookState::Ok) {
            ++x.ok_after;
            x.best_bid = books[b].best_bid();
            x.best_ask = books[b].best_ask();
        }
    }

    std::printf("\n  book health — %s\n", argv[1]);
    std::printf("  feed era: %s\n", name(src.era()));
    std::printf("  %llu events\n\n", (unsigned long long)total);
    std::printf("  %-18s %8s %6s %7s %6s %6s %5s %7s  %-13s %s\n",
                "book", "events", "snap", "delta", "hb", "disc", "gaps", "usable", "final state",
                "last touch");
    std::printf("  %s\n", std::string(108, '-').c_str());

    for (std::size_t b = 0; b < kBooks; ++b) {
        const Health& x = h[b];
        if (x.events == 0) continue;
        const double usable = 100.0 * static_cast<double>(x.ok_after)
                                    / static_cast<double>(x.events);
        char touch[64] = "-";
        if (x.best_bid && x.best_ask) {
            std::snprintf(touch, sizeof touch, "%.2f / %.2f",
                          static_cast<double>(x.best_bid) / 100.0,
                          static_cast<double>(x.best_ask) / 100.0);
        }
        std::printf("  %-7s %-10s %8llu %6llu %7llu %6llu %6llu %5llu %6.1f%%  %-13s %s\n",
                    name(venue_of(b)), name(instr_of(b)),
                    (unsigned long long)x.events,
                    (unsigned long long)x.snapshots,
                    (unsigned long long)x.deltas,
                    (unsigned long long)x.heartbeats,
                    (unsigned long long)x.disconnects,
                    (unsigned long long)x.gaps,
                    usable, name(books[b].state()), touch);
    }
    std::printf("\n  'usable' is the share of that book's events after which the book was Ok.\n"
                "  A low figure means the feed is being rejected, not that the market is quiet.\n\n");
    return 0;
}
