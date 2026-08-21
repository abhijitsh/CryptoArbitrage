// The order book. Fixed-capacity sorted arrays, one per side.
//
// Why not std::map: a map node is a separate heap allocation carrying three
// pointers and a colour bit, so a ten-level VWAP walk chases ten scattered
// cache lines. Here four levels share a cache line, so the same walk touches
// three. Insert and delete cost a memmove of at most 1 KB, which modern
// hardware does in tens of nanoseconds — cheaper than a single allocation.
//
// This is a hypothesis, not a fact, until bench/bench_book.cpp says otherwise.
// book_map.hpp exists to prove this implementation *correct*; the benchmark
// exists to prove it *faster*. Neither claim is taken on faith.
//
// Depth is bounded because the feeds are bounded: CoinDCX publishes 50 levels,
// WazirX 20, Zebpay 15. Capacity 64 holds all three with room to spare. A book
// truncated at 64 levels is a truncated *view*, which is correct here — we
// cannot trade against depth the exchange never told us about.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <span>

#include "../core/clock.hpp"
#include "../core/ids.hpp"
#include "book_types.hpp"

namespace arb {

inline constexpr std::size_t kMaxLevels = 64;

class Book {
public:
    Book() = default;

    // ---- identity ------------------------------------------------------
    void bind(Venue v, Instr i) noexcept { venue_ = v; instr_ = i; }
    Venue venue() const noexcept { return venue_; }
    Instr instr() const noexcept { return instr_; }

    // ---- state ---------------------------------------------------------
    BookState state() const noexcept { return state_; }
    bool ok() const noexcept { return state_ == BookState::Ok; }
    std::uint64_t seq() const noexcept { return seq_; }
    Nanos exch_ts() const noexcept { return exch_ts_; }
    Nanos recv_ts() const noexcept { return recv_ts_; }

    // Age of the book in nanoseconds, given a current time. Stale books are a
    // documented source of false positives in the reference framework; here
    // staleness is measurable rather than implicit.
    Nanos age_ns(Nanos now) const noexcept {
        return (recv_ts_ == 0 || now < recv_ts_) ? 0 : now - recv_ts_;
    }

    std::size_t bid_count() const noexcept { return n_bids_; }
    std::size_t ask_count() const noexcept { return n_asks_; }

    std::span<const Level> bids() const noexcept { return {bids_.data(), n_bids_}; }
    std::span<const Level> asks() const noexcept { return {asks_.data(), n_asks_}; }

    void clear() noexcept {
        n_bids_ = n_asks_ = 0;
        seq_ = 0;
        exch_ts_ = recv_ts_ = 0;
        state_ = BookState::NeverSeeded;
    }

    // Mark unusable until a fresh snapshot arrives. Called on a sequence gap,
    // on disconnect, and by the adapter when it cannot trust what it parsed.
    void invalidate(BookState why) noexcept {
        n_bids_ = n_asks_ = 0;
        state_ = why;
    }

    // ---- ingest --------------------------------------------------------

    // Replace the whole book. Input need not be sorted or deduplicated; both
    // sides are normalized here so adapters stay dumb. Levels with qty <= 0
    // are dropped, which is what every venue means by a zero-size level.
    void apply_snapshot(std::span<const Level> bids,
                        std::span<const Level> asks,
                        std::uint64_t seq,
                        Nanos exch_ts,
                        Nanos recv_ts) noexcept {
        n_bids_ = load_side(bids_, bids, /*descending=*/true);
        n_asks_ = load_side(asks_, asks, /*descending=*/false);
        seq_ = seq;
        exch_ts_ = exch_ts;
        recv_ts_ = recv_ts;
        state_ = BookState::Ok;
        check_crossed();
    }

    // Apply one incremental change. qty == 0 removes the level.
    //
    // Returns false if a sequence gap was detected, in which case the book is
    // invalidated and the caller must request a fresh snapshot. Correctness
    // before latency: a corrupted book is worse than a slow one.
    //
    // seq == 0 means "this feed does not number its messages" and skips the
    // check — Zebpay and WazirX publish snapshots rather than sequenced deltas.
    bool apply_delta(Side side, Paise price, Qty qty,
                     std::uint64_t seq, Nanos exch_ts, Nanos recv_ts) noexcept {
        if (state_ == BookState::NeverSeeded) return false;

        if (seq != 0) {
            // A sequence number belongs to the MESSAGE, not the level. CoinDCX
            // sends every changed level of one depth-update under a single
            // `vs`, so a repeat of the current seq is the rest of the message
            // arriving, not a duplicate. Rejecting it on `seq <= seq_` silently
            // dropped every level after the first — no crash, no warning, just
            // a book missing most of its updates. Found when the real delta
            // feed replaced the poller, which is the only way it could be.
            //
            // Re-applying a level is harmless in any case: a delta assigns an
            // absolute quantity at a price rather than incrementing one, so it
            // is idempotent.
            // A book seeded from an unsequenced snapshot adopts the first
            // sequence it is given. CoinDCX's REST snapshot carries no
            // sequence at all, and the seed usually completes before any delta
            // has been buffered, so there is nothing to inherit — leaving
            // seq_ at 0 and treating the next delta (seq ~61,417,440) as a
            // 61-million-message gap. Measured live: the book invalidated on
            // its first delta, re-seeded, and did it again forever.
            if (seq_ == 0) {
                seq_ = seq;
            } else if (seq < seq_) {
                return true;                           // strictly older: replay; ignore
            } else if (seq > seq_ + 1) {               // missed a whole message
                invalidate(BookState::SequenceGap);
                return false;
            } else {
                seq_ = seq;
            }
        }

        if (side == Side::Bid) {
            n_bids_ = splice(bids_, n_bids_, price, qty, /*descending=*/true);
        } else {
            n_asks_ = splice(asks_, n_asks_, price, qty, /*descending=*/false);
        }

        if (exch_ts) exch_ts_ = exch_ts;
        if (recv_ts) recv_ts_ = recv_ts;
        if (state_ == BookState::Crossed) state_ = BookState::Ok;
        check_crossed();
        return state_ != BookState::SequenceGap;
    }

    // Advance the sequence for a message that changed no levels.
    //
    // CoinDCX emits depth-updates with empty `asks`/`bids` objects — a real
    // message, correctly numbered, carrying no level changes. Such a message
    // produces no deltas, so without this the NEXT message arrives as seq+2
    // and reads as a dropped packet. The book then invalidates, re-seeds, and
    // does it again moments later; measured on a live 45 s capture this turned
    // an intact feed into a permanently gapped one and produced zero tradeable
    // books. The gap detector was right about the numbers and wrong about what
    // they meant.
    bool advance_seq(std::uint64_t seq) noexcept {
        if (state_ == BookState::NeverSeeded) return false;
        if (seq == 0) return ok();
        if (seq_ == 0) { seq_ = seq; return ok(); }    // adopt, as apply_delta does
        if (seq < seq_) return true;                   // replay; ignore
        if (seq > seq_ + 1) {
            invalidate(BookState::SequenceGap);
            return false;
        }
        seq_ = seq;
        return ok();
    }

    // ---- queries -------------------------------------------------------

    Paise best_bid() const noexcept { return n_bids_ ? bids_[0].price : 0; }
    Paise best_ask() const noexcept { return n_asks_ ? asks_[0].price : 0; }
    Qty   best_bid_qty() const noexcept { return n_bids_ ? bids_[0].qty : 0; }
    Qty   best_ask_qty() const noexcept { return n_asks_ ? asks_[0].qty : 0; }

    // Half the sum of touch prices. Zero if either side is empty — callers
    // must check, because a one-sided book has no meaningful mid.
    Paise mid() const noexcept {
        if (!n_bids_ || !n_asks_) return 0;
        return (bids_[0].price + asks_[0].price) / 2;
    }

    Paise spread() const noexcept {
        if (!n_bids_ || !n_asks_) return 0;
        return asks_[0].price - bids_[0].price;
    }

    double spread_bps() const noexcept {
        return (!n_bids_ || !n_asks_) ? 0.0 : to_bps(spread(), bids_[0].price);
    }

    // Buy `want` units by consuming asks from the touch outward.
    Fill walk_buy(Qty want) const noexcept {
        return walk(asks_.data(), n_asks_, want);
    }

    // Sell `want` units by consuming bids from the touch outward.
    Fill walk_sell(Qty want) const noexcept {
        return walk(bids_.data(), n_bids_, want);
    }

    // Total quantity resting at or better than `limit`.
    Qty depth_within(Side side, Paise limit) const noexcept {
        const Level* a = side == Side::Bid ? bids_.data() : asks_.data();
        const std::size_t n = side == Side::Bid ? n_bids_ : n_asks_;
        Qty total = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const bool inside = side == Side::Bid ? (a[i].price >= limit)
                                                  : (a[i].price <= limit);
            if (!inside) break;
            total += a[i].qty;
        }
        return total;
    }

    // Total quantity across the top `levels` of one side.
    Qty depth_levels(Side side, std::size_t levels) const noexcept {
        const Level* a = side == Side::Bid ? bids_.data() : asks_.data();
        const std::size_t n = std::min(levels, side == Side::Bid ? n_bids_ : n_asks_);
        Qty total = 0;
        for (std::size_t i = 0; i < n; ++i) total += a[i].qty;
        return total;
    }

    // Order-book imbalance over the top N levels, in [-1, +1].
    //  +1 bid dominance, 0 balanced, -1 ask dominance.
    // Research signal only. Not wired into any decision until it survives
    // statistical validation.
    double obi(std::size_t levels) const noexcept {
        const Qty b = depth_levels(Side::Bid, levels);
        const Qty a = depth_levels(Side::Ask, levels);
        const Qty sum = b + a;
        return sum == 0 ? 0.0 : static_cast<double>(b - a) / static_cast<double>(sum);
    }

private:
    // ---- sorted-array mechanics ----------------------------------------

    // Position of the first element not "better than" price, i.e. where this
    // price belongs. Linear scan: at depth <= 64 with four levels per cache
    // line this beats a branchy binary search, and most real updates land in
    // the first few levels anyway. bench_book.cpp revisits this.
    static std::size_t locate(const Level* a, std::size_t n,
                              Paise price, bool descending) noexcept {
        std::size_t i = 0;
        if (descending) {
            while (i < n && a[i].price > price) ++i;
        } else {
            while (i < n && a[i].price < price) ++i;
        }
        return i;
    }

    // Insert, update, or erase one level. Returns the new count.
    static std::size_t splice(std::array<Level, kMaxLevels>& a, std::size_t n,
                              Paise price, Qty qty, bool descending) noexcept {
        const std::size_t i = locate(a.data(), n, price, descending);

        if (i < n && a[i].price == price) {
            if (qty > 0) {                       // update in place
                a[i].qty = qty;
                return n;
            }
            // erase
            if (i + 1 < n) {
                std::memmove(&a[i], &a[i + 1], (n - i - 1) * sizeof(Level));
            }
            return n - 1;
        }

        if (qty <= 0) return n;                  // deleting a level we don't hold
        if (i >= kMaxLevels) return n;           // worse than everything we track

        const std::size_t last = std::min(n, kMaxLevels - 1);
        if (i < last) {
            std::memmove(&a[i + 1], &a[i], (last - i) * sizeof(Level));
        }
        a[i] = Level{price, qty};
        return std::min(n + 1, kMaxLevels);
    }

    // Sort, dedupe and truncate an unordered input side.
    static std::size_t load_side(std::array<Level, kMaxLevels>& dst,
                                 std::span<const Level> src,
                                 bool descending) noexcept {
        std::array<Level, kMaxLevels> tmp{};
        std::size_t n = 0;
        for (const Level& l : src) {
            if (l.qty <= 0) continue;
            if (n < kMaxLevels) tmp[n++] = l;
            else {
                // Keep the best kMaxLevels: replace the current worst if better.
                std::size_t worst = 0;
                for (std::size_t i = 1; i < n; ++i) {
                    const bool w = descending ? (tmp[i].price < tmp[worst].price)
                                              : (tmp[i].price > tmp[worst].price);
                    if (w) worst = i;
                }
                const bool better = descending ? (l.price > tmp[worst].price)
                                               : (l.price < tmp[worst].price);
                if (better) tmp[worst] = l;
            }
        }

        std::sort(tmp.begin(), tmp.begin() + n,
                  [descending](const Level& x, const Level& y) {
                      return descending ? x.price > y.price : x.price < y.price;
                  });

        // Collapse duplicate prices; last one wins, matching venue semantics.
        std::size_t out = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (out > 0 && dst[out - 1].price == tmp[i].price) dst[out - 1].qty = tmp[i].qty;
            else dst[out++] = tmp[i];
        }
        return out;
    }

    static Fill walk(const Level* a, std::size_t n, Qty want) noexcept {
        Fill f{};
        if (want <= 0) return f;
        for (std::size_t i = 0; i < n && f.qty < want; ++i) {
            const Qty take = std::min(a[i].qty, want - f.qty);
            if (take <= 0) continue;
            f.qty      += take;
            f.notional += notional(a[i].price, take);
            f.levels    = static_cast<std::uint8_t>(i + 1);
        }
        f.complete = (f.qty == want);
        return f;
    }

    void check_crossed() noexcept {
        if (n_bids_ && n_asks_ && bids_[0].price >= asks_[0].price) {
            state_ = BookState::Crossed;
        }
    }

    std::array<Level, kMaxLevels> bids_{};   // descending by price
    std::array<Level, kMaxLevels> asks_{};   // ascending by price
    std::size_t n_bids_ = 0;
    std::size_t n_asks_ = 0;

    std::uint64_t seq_ = 0;
    Nanos exch_ts_ = 0;
    Nanos recv_ts_ = 0;
    BookState state_ = BookState::NeverSeeded;

    Venue venue_ = Venue::CoinDCX;
    Instr instr_ = Instr::BTCINR;
};

}  // namespace arb
