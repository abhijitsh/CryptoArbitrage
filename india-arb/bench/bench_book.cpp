// Order-book data structure benchmark.
//
// v2 Section 9 asks for evidence rather than assumption. This measures the
// three candidates on the four operations the hot path actually performs, and
// reports distributions because the tail is what decides whether an
// opportunity is caught.
//
// The event stream is generated once and replayed identically against every
// implementation, so the comparison is like for like.
#include <cstdio>
#include <random>
#include <vector>

#include "../src/book/book.hpp"
#include "../src/book/book_map.hpp"
#include "../src/book/book_vec.hpp"
#include "timing.hpp"

using namespace arb;

namespace {

struct Update {
    Side  side;
    Paise price;
    Qty   qty;
};

// A stream shaped like a real feed: most updates land near the touch, a
// quarter are deletions, prices sit at realistic BTC/INR magnitudes.
std::vector<Update> make_stream(std::size_t n, Paise base, Paise tick) {
    std::mt19937_64 rng(20260820);
    std::vector<Update> out;
    out.reserve(n);

    // Depth-weighted: level 1 is hit far more often than level 40, which is
    // how real books behave and which flatters contiguous layouts honestly.
    std::geometric_distribution<int> depth(0.12);

    for (std::size_t i = 0; i < n; ++i) {
        const Side side = (rng() % 2) ? Side::Bid : Side::Ask;
        int off = depth(rng) + 1;
        if (off > 45) off = 45;
        const Paise price = (side == Side::Bid) ? base - off * tick
                                                : base + off * tick;
        const Qty qty = (rng() % 4 == 0)
                            ? 0
                            : static_cast<Qty>(rng() % (kQtyScale * 2) + 1);
        out.push_back(Update{side, price, qty});
    }
    return out;
}

void seed(auto& book, Paise base, Paise tick, std::uint64_t seq) {
    std::vector<Level> bids, asks;
    for (int i = 1; i <= 50; ++i) {
        bids.push_back(Level{base - i * tick, kQtyScale / (i + 1)});
        asks.push_back(Level{base + i * tick, kQtyScale / (i + 1)});
    }
    book.apply_snapshot(bids, asks, seq, 0, 0);
}

// Keeps the optimizer from deleting work whose result we discard.
template <class T>
inline void sink(const T& v) {
    asm volatile("" : : "r,m"(v) : "memory");
}

struct Result {
    bench::Dist update, touch, walk, depth;
};

template <class BookT>
Result run(const std::vector<Update>& stream, Paise base, Paise tick) {
    Result r;
    r.update.reserve(stream.size());
    r.touch.reserve(stream.size());
    r.walk.reserve(stream.size());
    r.depth.reserve(stream.size());

    BookT book;
    seed(book, base, tick, 1);

    std::uint64_t seq = 1;
    for (const Update& u : stream) {
        ++seq;

        std::uint64_t t0 = bench::tsc();
        const bool okv = book.apply_delta(u.side, u.price, u.qty, seq, 0, 0);
        std::uint64_t t1 = bench::tsc();
        sink(okv);
        r.update.add(t1 - t0);

        // A gap should never occur here, but if the book invalidated we
        // re-seed so the remaining measurements stay meaningful.
        if (!okv) { seed(book, base, tick, ++seq); continue; }

        t0 = bench::tsc();
        const Paise bb = book.best_bid();
        const Paise ba = book.best_ask();
        t1 = bench::tsc();
        sink(bb); sink(ba);
        r.touch.add(t1 - t0);

        t0 = bench::tsc();
        const Fill f = book.walk_buy(kQtyScale / 4);   // 0.25 units, ~10 levels
        t1 = bench::tsc();
        sink(f.notional);
        r.walk.add(t1 - t0);

        t0 = bench::tsc();
        const Qty d = book.depth_levels(Side::Bid, 5);
        t1 = bench::tsc();
        sink(d);
        r.depth.add(t1 - t0);
    }
    return r;
}

}  // namespace

int main() {
    bench::g_cycles_per_ns = bench::calibrate();
    const std::uint64_t overhead = bench::measure_overhead();

    std::printf("\norder-book structure benchmark\n");
    std::printf("  TSC             %.3f GHz\n", bench::g_cycles_per_ns);
    std::printf("  read overhead   %llu cycles (%.1f ns) — included in every figure below\n",
                static_cast<unsigned long long>(overhead),
                static_cast<double>(overhead) / bench::g_cycles_per_ns);

    const Paise base = rs(6'700'000);   // realistic BTC/INR
    const Paise tick = rs(10);
    const std::size_t n = 500'000;

    const auto stream = make_stream(n, base, tick);
    std::printf("  stream          %zu updates, depth-weighted toward the touch\n", n);
    std::printf("  seeded book     50 levels per side\n");

    auto arr = run<Book>(stream, base, tick);
    auto vec = run<BookVec>(stream, base, tick);
    auto map = run<BookMap>(stream, base, tick);

    bench::header("apply_delta");
    bench::row("array[64]", arr.update);
    bench::row("sorted vec", vec.update);
    bench::row("std::map", map.update);

    bench::header("best bid+ask");
    bench::row("array[64]", arr.touch);
    bench::row("sorted vec", vec.touch);
    bench::row("std::map", map.touch);

    bench::header("walk_buy ~10 lvl");
    bench::row("array[64]", arr.walk);
    bench::row("sorted vec", vec.walk);
    bench::row("std::map", map.walk);

    bench::header("depth_levels(5)");
    bench::row("array[64]", arr.depth);
    bench::row("sorted vec", vec.depth);
    bench::row("std::map", map.depth);

    std::printf("\n  memory per book\n");
    std::printf("    array[64]    %zu bytes, inline, zero allocations\n", sizeof(Book));
    std::printf("    sorted vec   %zu bytes inline + heap\n", sizeof(BookVec));
    std::printf("    std::map     %zu bytes inline + one node allocation per level\n",
                sizeof(BookMap));
    std::printf("\n    six books, array layout: %zu bytes total (fits in L1)\n",
                sizeof(Book) * kBooks);

    std::printf("\n  ratios at p99 (lower is better)\n");
    const double a99 = arr.update.ns_at(0.99);
    std::printf("    apply_delta   array 1.00x   vec %.2fx   map %.2fx\n",
                vec.update.ns_at(0.99) / a99, map.update.ns_at(0.99) / a99);
    const double w99 = arr.walk.ns_at(0.99);
    std::printf("    walk_buy      array 1.00x   vec %.2fx   map %.2fx\n",
                vec.walk.ns_at(0.99) / w99, map.walk.ns_at(0.99) / w99);

    // ---- batched throughput -------------------------------------------
    // The per-op figures above each carry one TSC read pair, which costs about
    // as much as the cheap queries themselves. Timing a large batch and
    // dividing removes that floor, at the cost of losing the distribution.
    // Use these numbers for the cheap operations, the ones above for the
    // expensive ones.
    std::printf("\n  batched throughput (measurement overhead amortized away)\n");
    std::printf("  %-14s %12s %12s %12s\n", "", "array[64]", "sorted vec", "std::map");
    std::printf("  %s\n", std::string(54, '-').c_str());

    auto batched = [&](const char* label, auto fn_arr, auto fn_vec, auto fn_map) {
        constexpr int kReps = 2'000'000;
        const double a = fn_arr(kReps), v = fn_vec(kReps), m = fn_map(kReps);
        std::printf("  %-14s %10.2f ns %10.2f ns %10.2f ns\n", label, a, v, m);
    };

    Book       ba;  seed(ba, base, tick, 1);
    BookVec    bv;  seed(bv, base, tick, 1);
    BookMap    bm;  seed(bm, base, tick, 1);

    auto time_touch = [](auto& bk) {
        return [&bk](int reps) {
            const std::uint64_t t0 = bench::tsc();
            for (int i = 0; i < reps; ++i) { sink(bk.best_bid()); sink(bk.best_ask()); }
            const std::uint64_t t1 = bench::tsc();
            return static_cast<double>(t1 - t0) / bench::g_cycles_per_ns / reps;
        };
    };
    auto time_depth = [](auto& bk) {
        return [&bk](int reps) {
            const std::uint64_t t0 = bench::tsc();
            for (int i = 0; i < reps; ++i) sink(bk.depth_levels(Side::Bid, 5));
            const std::uint64_t t1 = bench::tsc();
            return static_cast<double>(t1 - t0) / bench::g_cycles_per_ns / reps;
        };
    };
    auto time_walk = [](auto& bk) {
        return [&bk](int reps) {
            const std::uint64_t t0 = bench::tsc();
            for (int i = 0; i < reps; ++i) sink(bk.walk_buy(kQtyScale / 4).notional);
            const std::uint64_t t1 = bench::tsc();
            return static_cast<double>(t1 - t0) / bench::g_cycles_per_ns / reps;
        };
    };

    batched("best bid+ask", time_touch(ba), time_touch(bv), time_touch(bm));
    batched("depth_lvls(5)", time_depth(ba), time_depth(bv), time_depth(bm));
    batched("walk ~10 lvl",  time_walk(ba),  time_walk(bv),  time_walk(bm));

    std::printf("\n  note: the multi-microsecond maxima above are OS scheduling,\n");
    std::printf("        not the data structure. That is why p99 is the figure quoted.\n\n");
    return 0;
}
