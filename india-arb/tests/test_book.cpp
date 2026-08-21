// Order book test suite: fixed-point money, book mechanics, sequence handling, and
// the differential test that proves the fast book matches the obvious one.
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "../src/book/book.hpp"
#include "../src/book/book_map.hpp"
#include "../src/core/fixed.hpp"
#include "../src/core/ids.hpp"
#include "harness.hpp"

using namespace arb;

// ---------------------------------------------------------------- fixed point

static void test_fixed_point() {
    t::begin("fixed point: money arithmetic");

    // 1 BTC at Rs 67,00,000 == Rs 67,00,000
    CHECK_EQ(notional(rs(6'700'000), units(1)), rs(6'700'000));

    // 0.5 BTC at Rs 67,00,000 == Rs 33,50,000
    CHECK_EQ(notional(rs(6'700'000), kQtyScale / 2), rs(3'350'000));

    // Round trip through qty_for
    CHECK_EQ(qty_for(rs(6'700'000), rs(6'700'000)), kQtyScale);

    // Basis points: 1% of Rs 1,00,000 is Rs 1,000. This is the TDS case.
    CHECK_EQ(apply_bps(rs(100'000), 100), rs(1'000));
    // 0.1% taker fee
    CHECK_EQ(apply_bps(rs(100'000), 10), rs(100));
    // 18% GST on a fee
    CHECK_EQ(apply_bps(rs(100), 1'800), rs(18));

    // Rounds half away from zero, so small fees never vanish silently.
    CHECK_EQ(apply_bps(5, 10'000), 5);
    CHECK(apply_bps(1, 5'000) == 1);

    // No overflow at absurd size: 1000 BTC at Rs 1 crore.
    const Paise big = notional(rs(10'000'000), units(1000));
    CHECK_EQ(big, rs(10'000'000'000LL));

    CHECK(to_bps(rs(100), rs(10'000)) > 99.9);
    CHECK(to_bps(rs(100), rs(10'000)) < 100.1);
    t::end();
}

// ---------------------------------------------------------------- identity

static void test_ids() {
    t::begin("ids: compile-time universe");
    CHECK_EQ(kBooks, std::size_t{6});

    // Every (venue, instrument) maps to a distinct slot, and back again.
    bool seen[kBooks] = {};
    for (std::size_t v = 0; v < kVenues; ++v) {
        for (std::size_t i = 0; i < kInstrs; ++i) {
            const auto id = book_id(static_cast<Venue>(v), static_cast<Instr>(i));
            CHECK(id < kBooks);
            CHECK(!seen[id]);
            seen[id] = true;
            CHECK(static_cast<std::size_t>(venue_of(id)) == v);
            CHECK(static_cast<std::size_t>(instr_of(id)) == i);
        }
    }
    CHECK(chain_of(Instr::BTCINR) == Chain::Bitcoin);
    CHECK(chain_of(Instr::ETHINR) == Chain::Ethereum);

    // Feed model is not cosmetic: it changes how latency must be reported.
    CHECK(feed_model(Venue::CoinDCX) == FeedModel::SnapshotAndDelta);
    CHECK(feed_model(Venue::Zebpay)  == FeedModel::SnapshotOnly);
    t::end();
}

// ---------------------------------------------------------------- known states

static void test_known_book() {
    t::begin("book: known state, walks and VWAP");

    // A hand-built book with round numbers so every expected value is obvious.
    const std::vector<Level> bids{
        {rs(100), units(2)}, {rs(99), units(3)}, {rs(98), units(5)}};
    const std::vector<Level> asks{
        {rs(101), units(1)}, {rs(102), units(4)}, {rs(103), units(10)}};

    Book b;
    b.apply_snapshot(bids, asks, 1, 0, 0);

    CHECK(b.ok());
    CHECK_EQ(b.best_bid(), rs(100));
    CHECK_EQ(b.best_ask(), rs(101));
    CHECK_EQ(b.spread(), rs(1));
    CHECK_EQ(b.mid(), rs(100) + 50);
    CHECK_EQ(b.bid_count(), std::size_t{3});

    // Buy 1 unit: fills entirely at the touch.
    Fill f = b.walk_buy(units(1));
    CHECK(f.complete);
    CHECK_EQ(f.notional, rs(101));
    CHECK_EQ(f.vwap(), rs(101));
    CHECK_EQ(int(f.levels), 1);

    // Buy 3 units: 1 @ 101 + 2 @ 102 = 305, VWAP 101.666...
    f = b.walk_buy(units(3));
    CHECK(f.complete);
    CHECK_EQ(f.notional, rs(305));
    CHECK_EQ(int(f.levels), 2);
    CHECK(f.vwap() > rs(101) && f.vwap() < rs(102));

    // Slippage is measured from the book, not assumed. Both sides truncate
    // the same way, which is exactly why money stays in integers.
    CHECK_EQ(f.vwap(), rs(305) / 3);
    CHECK_EQ(f.vwap() - b.best_ask(), rs(305) / 3 - rs(101));

    // Ask for more than exists: partial fill, and that is a real outcome.
    f = b.walk_buy(units(100));
    CHECK(!f.complete);
    CHECK_EQ(f.qty, units(15));
    CHECK_EQ(int(f.levels), 3);

    // Sell side walks bids.
    f = b.walk_sell(units(4));
    CHECK(f.complete);
    CHECK_EQ(f.notional, rs(2 * 100 + 2 * 99));

    // Depth queries.
    CHECK_EQ(b.depth_levels(Side::Bid, 2), units(5));
    CHECK_EQ(b.depth_within(Side::Bid, rs(99)), units(5));
    CHECK_EQ(b.depth_within(Side::Ask, rs(102)), units(5));

    // OBI: bids 10, asks 15 over 3 levels -> (10-15)/25 = -0.2
    const double o = b.obi(3);
    CHECK(o < -0.19 && o > -0.21);
    t::end();
}

static void test_delta_mechanics() {
    t::begin("book: insert, update, erase");

    const std::vector<Level> bids{{rs(100), units(2)}, {rs(98), units(5)}};
    const std::vector<Level> asks{{rs(101), units(1)}};

    Book b;
    b.apply_snapshot(bids, asks, 10, 0, 0);

    // Insert in the middle.
    CHECK(b.apply_delta(Side::Bid, rs(99), units(3), 11, 0, 0));
    CHECK_EQ(b.bid_count(), std::size_t{3});
    CHECK_EQ(b.bids()[1].price, rs(99));

    // Update in place.
    CHECK(b.apply_delta(Side::Bid, rs(99), units(7), 12, 0, 0));
    CHECK_EQ(b.bid_count(), std::size_t{3});
    CHECK_EQ(b.bids()[1].qty, units(7));

    // Erase via qty 0.
    CHECK(b.apply_delta(Side::Bid, rs(99), 0, 13, 0, 0));
    CHECK_EQ(b.bid_count(), std::size_t{2});
    CHECK_EQ(b.bids()[1].price, rs(98));

    // New best bid.
    CHECK(b.apply_delta(Side::Bid, rs(100) + 50, units(1), 14, 0, 0));
    CHECK_EQ(b.best_bid(), rs(100) + 50);

    // Erasing a level we never held is a no-op, not a corruption.
    CHECK(b.apply_delta(Side::Bid, rs(55), 0, 15, 0, 0));
    CHECK_EQ(b.bid_count(), std::size_t{3});
    t::end();
}

static void test_sequence_gap() {
    t::begin("book: sequence gap invalidates");

    const std::vector<Level> bids{{rs(100), units(1)}};
    const std::vector<Level> asks{{rs(101), units(1)}};

    Book b;
    b.apply_snapshot(bids, asks, 100, 0, 0);
    CHECK(b.ok());

    CHECK(b.apply_delta(Side::Bid, rs(99), units(1), 101, 0, 0));
    CHECK(b.ok());

    // 102 skipped. Must refuse and invalidate rather than apply out of order.
    CHECK(!b.apply_delta(Side::Bid, rs(98), units(1), 103, 0, 0));
    CHECK(b.state() == BookState::SequenceGap);
    CHECK(!b.ok());
    CHECK_EQ(b.bid_count(), std::size_t{0});

    // Further deltas stay rejected until a snapshot re-seeds the book.
    CHECK(!b.apply_delta(Side::Bid, rs(97), units(1), 104, 0, 0));

    b.apply_snapshot(bids, asks, 200, 0, 0);
    CHECK(b.ok());
    CHECK(b.apply_delta(Side::Bid, rs(99), units(1), 201, 0, 0));

    // Replayed or duplicated messages are ignored, not applied twice.
    CHECK(b.apply_delta(Side::Bid, rs(96), units(9), 150, 0, 0));
    CHECK_EQ(b.best_bid(), rs(100));

    // Unsequenced feeds (Zebpay, WazirX) pass seq 0 and skip the check.
    CHECK(b.apply_delta(Side::Bid, rs(100) + 25, units(1), 0, 0, 0));
    CHECK_EQ(b.best_bid(), rs(100) + 25);

    // One message, many levels: a real depth-update carries every changed
    // level under a single sequence number, so a repeat of the current seq is
    // the rest of that message and must apply. Rejecting it kept only the
    // first level of each update and silently discarded the others.
    b.apply_snapshot(bids, asks, 300, 0, 0);
    CHECK(b.ok());
    CHECK(b.apply_delta(Side::Bid, rs(101), units(3), 301, 0, 0));
    CHECK(b.apply_delta(Side::Bid, rs(102), units(4), 301, 0, 0));
    CHECK(b.apply_delta(Side::Ask, rs(110), units(5), 301, 0, 0));
    CHECK_EQ(b.best_bid(), rs(102));
    CHECK_EQ(b.seq(), std::uint64_t{301});

    // ... but the message after it must still be exactly one on, and a jump
    // past it is still a gap.
    CHECK(b.apply_delta(Side::Bid, rs(103), units(1), 302, 0, 0));
    CHECK(!b.apply_delta(Side::Bid, rs(104), units(1), 999, 0, 0));
    CHECK(b.state() == BookState::SequenceGap);
    t::end();
}

static void test_crossed_and_capacity() {
    t::begin("book: crossed detection, capacity cap");

    Book b;
    b.apply_snapshot(std::vector<Level>{{rs(100), units(1)}},
                     std::vector<Level>{{rs(101), units(1)}}, 1, 0, 0);
    CHECK(b.ok());

    // A bid at or above the best ask means the feed is lying to us.
    CHECK(b.apply_delta(Side::Bid, rs(102), units(1), 2, 0, 0));
    CHECK(b.state() == BookState::Crossed);

    // Recovers once the crossing level is withdrawn.
    CHECK(b.apply_delta(Side::Bid, rs(102), 0, 3, 0, 0));
    CHECK(b.ok());

    // Feed 200 levels into a 64-slot book: keep the best 64, drop the rest.
    std::vector<Level> many;
    for (int i = 0; i < 200; ++i) many.push_back(Level{rs(1000 - i), units(1)});
    b.apply_snapshot(many, std::vector<Level>{{rs(2000), units(1)}}, 5, 0, 0);

    CHECK_EQ(b.bid_count(), kMaxLevels);
    CHECK_EQ(b.best_bid(), rs(1000));                       // best kept
    CHECK_EQ(b.bids()[kMaxLevels - 1].price, rs(1000 - 63)); // worst kept
    t::end();
}

// ------------------------------------------------------- differential oracle

// Compare the fast book against the obvious one. Any disagreement, at any
// point in the stream, is a bug in book.hpp.
static bool same(const Book& a, const BookMap& m, std::string& why) {
    if (a.state() != m.state()) {
        why = std::string("state ") + name(a.state()) + " vs " + name(m.state());
        return false;
    }
    if (a.bid_count() != m.bid_count()) {
        why = "bid count " + std::to_string(a.bid_count()) +
              " vs " + std::to_string(m.bid_count());
        return false;
    }
    if (a.ask_count() != m.ask_count()) {
        why = "ask count " + std::to_string(a.ask_count()) +
              " vs " + std::to_string(m.ask_count());
        return false;
    }

    const auto mb = m.bids();
    const auto ma = m.asks();
    const auto ab = a.bids();
    const auto aa = a.asks();

    for (std::size_t i = 0; i < mb.size(); ++i) {
        if (ab[i].price != mb[i].price || ab[i].qty != mb[i].qty) {
            why = "bid[" + std::to_string(i) + "] " +
                  std::to_string(ab[i].price) + "x" + std::to_string(ab[i].qty) + " vs " +
                  std::to_string(mb[i].price) + "x" + std::to_string(mb[i].qty);
            return false;
        }
    }
    for (std::size_t i = 0; i < ma.size(); ++i) {
        if (aa[i].price != ma[i].price || aa[i].qty != ma[i].qty) {
            why = "ask[" + std::to_string(i) + "] mismatch";
            return false;
        }
    }

    // Derived values must agree too, not just the raw levels.
    for (Qty q : {kQtyScale / 100, kQtyScale / 2, kQtyScale, kQtyScale * 7}) {
        const Fill fa = a.walk_buy(q), fm = m.walk_buy(q);
        if (fa.qty != fm.qty || fa.notional != fm.notional || fa.levels != fm.levels) {
            why = "walk_buy(" + std::to_string(q) + ") mismatch";
            return false;
        }
        const Fill sa = a.walk_sell(q), sm = m.walk_sell(q);
        if (sa.qty != sm.qty || sa.notional != sm.notional || sa.levels != sm.levels) {
            why = "walk_sell(" + std::to_string(q) + ") mismatch";
            return false;
        }
    }
    if (a.best_bid() != m.best_bid() || a.best_ask() != m.best_ask()) {
        why = "touch mismatch";
        return false;
    }
    if (a.depth_levels(Side::Bid, 5) != m.depth_levels(Side::Bid, 5) ||
        a.depth_levels(Side::Ask, 5) != m.depth_levels(Side::Ask, 5)) {
        why = "depth mismatch";
        return false;
    }
    return true;
}

static void test_differential(int events) {
    t::begin("book: differential vs std::map oracle");

    std::mt19937_64 rng(20260820);   // fixed seed: failures are reproducible
    Book fast;
    BookMap oracle;

    // Prices cluster around a realistic BTC/INR level so the test exercises
    // the magnitudes the system will actually see.
    const Paise base = rs(6'700'000);
    const Paise tick = rs(10);

    auto seed_books = [&](std::uint64_t seq) {
        std::vector<Level> bids, asks;
        for (int i = 1; i <= 20; ++i) {
            bids.push_back(Level{base - i * tick, kQtyScale / (i + 1)});
            asks.push_back(Level{base + i * tick, kQtyScale / (i + 1)});
        }
        fast.apply_snapshot(bids, asks, seq, 0, 0);
        oracle.apply_snapshot(bids, asks, seq, 0, 0);
    };

    seed_books(1);
    std::string why;
    CHECK_MSG(same(fast, oracle, why), "after seed: " + why);

    std::uint64_t seq = 1;
    int resyncs = 0, gaps = 0;

    for (int n = 0; n < events; ++n) {
        const int roll = static_cast<int>(rng() % 100);

        if (roll < 3) {                       // occasional full re-snapshot
            seed_books(++seq);
            ++resyncs;
        } else if (roll < 5) {                // deliberate sequence gap
            const std::uint64_t skipped = seq + 2;
            const bool a = fast.apply_delta(Side::Bid, base, kQtyScale, skipped, 0, 0);
            const bool b = oracle.apply_delta(Side::Bid, base, kQtyScale, skipped, 0, 0);
            CHECK_MSG(a == b, "gap return value diverged");
            ++gaps;
            seed_books(++seq);               // recover, as the adapter would
        } else {
            const Side side = (rng() % 2) ? Side::Bid : Side::Ask;
            const int offset = static_cast<int>(rng() % 40) + 1;
            const Paise price = side == Side::Bid ? base - offset * tick
                                                  : base + offset * tick;
            // One update in four is a deletion.
            const Qty qty = (rng() % 4 == 0) ? 0
                                             : static_cast<Qty>(rng() % (kQtyScale * 2) + 1);
            ++seq;
            const bool a = fast.apply_delta(side, price, qty, seq, 0, 0);
            const bool b = oracle.apply_delta(side, price, qty, seq, 0, 0);
            CHECK_MSG(a == b, "delta return value diverged at event " + std::to_string(n));
        }

        if (!same(fast, oracle, why)) {
            CHECK_MSG(false, "event " + std::to_string(n) + ": " + why);
            break;
        }
    }

    std::printf(" [%d events, %d resyncs, %d gaps]", events, resyncs, gaps);
    t::end();
}

int main() {
    std::printf("\norder book test suite\n\n");
    test_fixed_point();
    test_ids();
    test_known_book();
    test_delta_mechanics();
    test_sequence_gap();
    test_crossed_and_capacity();
    test_differential(200'000);
    return t::report();
}
