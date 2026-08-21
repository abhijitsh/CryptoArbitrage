// Record and replay test suite: event plumbing, round trip, and determinism.
//
// The determinism test is the load-bearing one. If the same input file does not
// produce byte-identical books, then every ablation comparison is measuring
// noise as well as the model change, and the research result is worthless.
#include <array>
#include <cstdio>
#include <string>
#include <vector>

#include "../src/book/book.hpp"
#include "../src/feed/event_source.hpp"
#include "../src/feed/replay_source.hpp"
#include "../src/feed/synthetic.hpp"
#include "../src/record/format.hpp"
#include "harness.hpp"

using namespace arb;

namespace {

using BookSet = std::array<Book, kBooks>;

BookSet fresh_books() {
    BookSet bs;
    for (std::size_t b = 0; b < kBooks; ++b) bs[b].bind(venue_of(b), instr_of(b));
    return bs;
}

// A cheap structural fingerprint of the whole market. Two runs that agree here
// on every event agree everywhere that matters.
std::uint64_t fingerprint(const BookSet& bs) {
    std::uint64_t h = 1469598103934665603ULL;         // FNV-1a offset
    auto mix = [&h](std::uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    for (const Book& b : bs) {
        mix(static_cast<std::uint64_t>(b.state()));
        mix(b.seq());
        mix(b.bid_count());
        mix(b.ask_count());
        for (const Level& l : b.bids()) { mix(static_cast<std::uint64_t>(l.price));
                                          mix(static_cast<std::uint64_t>(l.qty)); }
        for (const Level& l : b.asks()) { mix(static_cast<std::uint64_t>(l.price));
                                          mix(static_cast<std::uint64_t>(l.qty)); }
    }
    return h;
}

std::string tmp_path(const char* leaf) {
    return std::string("build/") + leaf;
}

}  // namespace

// ------------------------------------------------------------ event basics

static void test_event_shape() {
    t::begin("event: trivially copyable, round trips");

    const std::vector<Level> bids{{rs(100), units(1)}, {rs(99), units(2)}};
    const std::vector<Level> asks{{rs(101), units(1)}};

    const MarketEvent snap = MarketEvent::make_snapshot(
        Venue::CoinDCX, Instr::BTCINR, bids, asks, 7, 1234, 5678);
    CHECK(snap.kind == EventKind::Snapshot);
    CHECK_EQ(int(snap.n_bids), 2);
    CHECK_EQ(int(snap.n_asks), 1);
    CHECK_EQ(snap.book(), book_id(Venue::CoinDCX, Instr::BTCINR));
    CHECK_EQ(snap.bids[1].price, rs(99));

    const MarketEvent d = MarketEvent::make_delta(
        Venue::Zebpay, Instr::ETHINR, Side::Ask, rs(500), units(3), 0, 0, 99);
    CHECK(d.kind == EventKind::Delta);
    CHECK(d.side == Side::Ask);
    CHECK_EQ(d.seq, std::uint64_t{0});          // unsequenced venue

    // memcpy survivability is what lets it cross a ring and a file.
    MarketEvent copy;
    std::memcpy(&copy, &snap, sizeof(MarketEvent));
    CHECK_EQ(copy.bids[0].price, snap.bids[0].price);
    CHECK(copy.kind == snap.kind);
    t::end();
}

static void test_apply_semantics() {
    t::begin("event: apply() shared by live and replay");

    BookSet bs = fresh_books();
    const std::vector<Level> bids{{rs(100), units(1)}};
    const std::vector<Level> asks{{rs(101), units(1)}};
    const std::size_t id = book_id(Venue::CoinDCX, Instr::BTCINR);

    CHECK(apply_event(bs, MarketEvent::make_snapshot(
        Venue::CoinDCX, Instr::BTCINR, bids, asks, 1, 0, 10)));
    CHECK(bs[id].ok());
    CHECK_EQ(bs[id].best_bid(), rs(100));

    CHECK(apply_event(bs, MarketEvent::make_delta(
        Venue::CoinDCX, Instr::BTCINR, Side::Bid, rs(100) + 50, units(1), 2, 0, 11)));
    CHECK_EQ(bs[id].best_bid(), rs(100) + 50);

    // A gap must be reported as unusable, not silently applied.
    CHECK(!apply_event(bs, MarketEvent::make_delta(
        Venue::CoinDCX, Instr::BTCINR, Side::Bid, rs(99), units(1), 9, 0, 12)));
    CHECK(bs[id].state() == BookState::SequenceGap);

    // Disconnect invalidates until re-seeded.
    bs[id].apply_snapshot(bids, asks, 1, 0, 0);
    CHECK(bs[id].ok());
    CHECK(!apply_event(bs, MarketEvent::make_disconnect(Venue::CoinDCX, Instr::BTCINR, 13)));
    CHECK(!bs[id].ok());
    t::end();
}

// ------------------------------------------------------------ synthetic feed

static void test_synthetic_exercises_pathologies() {
    t::begin("synthetic: produces gaps and disconnects");

    SyntheticConfig cfg;
    cfg.events = 50'000;
    SyntheticSource src(cfg);

    BookSet bs = fresh_books();
    MarketEvent e;
    std::size_t applied = 0, rejected = 0, snapshots = 0;

    while (src.next(e)) {
        ++applied;
        if (e.kind == EventKind::Snapshot) ++snapshots;
        if (!apply_event(bs, e)) ++rejected;
    }

    CHECK_EQ(applied, cfg.events);
    CHECK(snapshots > 0);
    // The whole point of the synthetic feed is that it produces the failure
    // modes a live exchange will not produce on demand.
    CHECK_MSG(src.gaps() > 0, "no sequence gaps generated");
    CHECK_MSG(src.disconnects() > 0, "no disconnects generated");
    CHECK_MSG(rejected > 0, "nothing was ever rejected — pathologies not reaching books");

    std::printf(" [%zu gaps, %zu disconnects, %zu rejected]",
                src.gaps(), src.disconnects(), rejected);
    t::end();
}

// ------------------------------------------------------------ record/replay

static void test_record_replay_roundtrip() {
    t::begin("replay: record -> read back identical");

    const std::string path = tmp_path("rt.arb1");

    SyntheticConfig cfg;
    cfg.events = 20'000;

    std::vector<MarketEvent> written;
    written.reserve(cfg.events);

    {
        EventFileWriter w;
        std::string err;
        CHECK_MSG(w.open(path, 1234567890, err), err);
        SyntheticSource src(cfg);
        MarketEvent e;
        while (src.next(e)) { w.write(e); written.push_back(e); }
        w.close();
        CHECK_EQ(w.count(), static_cast<std::uint64_t>(cfg.events));
    }

    ReplaySource r;
    std::string err;
    CHECK_MSG(r.open(path, err), err);

    std::size_t i = 0;
    MarketEvent e;
    while (r.next(e)) {
        CHECK(i < written.size());
        if (i >= written.size()) break;
        const MarketEvent& w = written[i];
        if (std::memcmp(&e, &w, sizeof(MarketEvent)) != 0) {
            CHECK_MSG(false, "event " + std::to_string(i) + " differs after round trip");
            break;
        }
        ++i;
    }
    CHECK_EQ(i, written.size());
    t::end();
}

static void test_replay_determinism() {
    t::begin("replay: same file -> identical books, every event");

    const std::string path = tmp_path("det.arb1");

    {
        EventFileWriter w;
        std::string err;
        CHECK_MSG(w.open(path, 1, err), err);
        SyntheticConfig cfg;
        cfg.events = 60'000;
        SyntheticSource src(cfg);
        MarketEvent e;
        while (src.next(e)) w.write(e);
        w.close();
    }

    // Two independent runs over the same file must agree after EVERY event,
    // not merely at the end. An end-only check would miss a divergence that
    // happens to reconverge.
    auto run = [&](std::vector<std::uint64_t>& prints) {
        ReplaySource r;
        std::string err;
        CHECK_MSG(r.open(path, err), err);
        BookSet bs = fresh_books();
        MarketEvent e;
        while (r.next(e)) {
            apply_event(bs, e);
            prints.push_back(fingerprint(bs));
        }
    };

    std::vector<std::uint64_t> a, b;
    run(a);
    run(b);

    CHECK(!a.empty());
    CHECK_EQ(a.size(), b.size());

    std::size_t first_diff = SIZE_MAX;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
        if (a[i] != b[i]) { first_diff = i; break; }
    }
    CHECK_MSG(first_diff == SIZE_MAX,
              "books diverged at event " + std::to_string(first_diff));

    std::printf(" [%zu events, %zu fingerprints identical]", a.size(), a.size());
    t::end();
}

static void test_format_rejects_mismatch() {
    t::begin("replay: refuses a file it cannot trust");

    const std::string path = tmp_path("bad.arb1");

    // Wrong magic.
    {
        std::FILE* f = std::fopen(path.c_str(), "wb");
        FileHeader h{};
        h.magic = 0xDEADBEEF;
        std::fwrite(&h, sizeof(h), 1, f);
        std::fclose(f);
    }
    ReplaySource r1;
    std::string err;
    CHECK(!r1.open(path, err));
    CHECK(err.find("ARB1") != std::string::npos);

    // Right magic, wrong event size — MarketEvent changed shape since the file
    // was written. Refusing beats reinterpreting bytes as the wrong struct.
    {
        std::FILE* f = std::fopen(path.c_str(), "wb");
        FileHeader h{};
        h.event_size = 7;
        std::fwrite(&h, sizeof(h), 1, f);
        std::fclose(f);
    }
    ReplaySource r2;
    err.clear();
    CHECK(!r2.open(path, err));
    CHECK(err.find("event size") != std::string::npos);
    t::end();
}

int main() {
    std::printf("\nrecord and replay test suite\n\n");
    test_event_shape();
    test_apply_semantics();
    test_synthetic_exercises_pathologies();
    test_record_replay_roundtrip();
    test_replay_determinism();
    test_format_rejects_mismatch();
    return t::report();
}
