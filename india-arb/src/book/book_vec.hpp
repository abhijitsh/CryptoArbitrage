// Third benchmark candidate: sorted std::vector, unbounded depth.
//
// Same shape as book.hpp but heap-allocated and growable. This is the honest
// competitor to the fixed array — it keeps the cache locality, and it drops the
// capacity limit. If it measures as fast as the array, prefer it: unbounded
// depth is strictly more capable, and the observed feeds (50/20/15 levels)
// could grow.
//
// Only the subset of the API that the benchmark exercises is implemented.
// This is not a production book.
#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <vector>

#include "../core/clock.hpp"
#include "book_types.hpp"

namespace arb {

class BookVec {
public:
    void apply_snapshot(std::span<const Level> bids,
                        std::span<const Level> asks,
                        std::uint64_t seq, Nanos, Nanos) {
        bids_.assign(bids.begin(), bids.end());
        asks_.assign(asks.begin(), asks.end());
        std::erase_if(bids_, [](const Level& l) { return l.qty <= 0; });
        std::erase_if(asks_, [](const Level& l) { return l.qty <= 0; });
        std::sort(bids_.begin(), bids_.end(),
                  [](const Level& a, const Level& b) { return a.price > b.price; });
        std::sort(asks_.begin(), asks_.end(),
                  [](const Level& a, const Level& b) { return a.price < b.price; });
        seq_ = seq;
        seeded_ = true;
    }

    bool apply_delta(Side side, Paise price, Qty qty,
                     std::uint64_t seq, Nanos, Nanos) {
        if (!seeded_) return false;
        if (seq != 0) {
            if (seq <= seq_) return true;
            if (seq != seq_ + 1) { bids_.clear(); asks_.clear(); seeded_ = false; return false; }
            seq_ = seq;
        }
        auto& v = (side == Side::Bid) ? bids_ : asks_;
        const bool desc = (side == Side::Bid);

        auto it = std::lower_bound(
            v.begin(), v.end(), price,
            [desc](const Level& l, Paise p) { return desc ? l.price > p : l.price < p; });

        if (it != v.end() && it->price == price) {
            if (qty > 0) it->qty = qty;
            else v.erase(it);
        } else if (qty > 0) {
            v.insert(it, Level{price, qty});
        }
        return true;
    }

    Paise best_bid() const noexcept { return bids_.empty() ? 0 : bids_.front().price; }
    Paise best_ask() const noexcept { return asks_.empty() ? 0 : asks_.front().price; }

    Fill walk_buy(Qty want) const noexcept { return walk(asks_, want); }
    Fill walk_sell(Qty want) const noexcept { return walk(bids_, want); }

    Qty depth_levels(Side side, std::size_t levels) const noexcept {
        const auto& v = (side == Side::Bid) ? bids_ : asks_;
        const std::size_t n = std::min(levels, v.size());
        Qty total = 0;
        for (std::size_t i = 0; i < n; ++i) total += v[i].qty;
        return total;
    }

    std::size_t bid_count() const noexcept { return bids_.size(); }
    std::size_t ask_count() const noexcept { return asks_.size(); }

    // Bytes of heap held by the two sides. Capacity, not size — that is what
    // the allocator actually took.
    std::size_t heap_bytes() const noexcept {
        return (bids_.capacity() + asks_.capacity()) * sizeof(Level);
    }

private:
    static Fill walk(const std::vector<Level>& v, Qty want) noexcept {
        Fill f{};
        if (want <= 0) return f;
        for (std::size_t i = 0; i < v.size() && f.qty < want; ++i) {
            const Qty take = std::min(v[i].qty, want - f.qty);
            if (take <= 0) continue;
            f.qty      += take;
            f.notional += notional(v[i].price, take);
            f.levels    = static_cast<std::uint8_t>(i + 1);
        }
        f.complete = (f.qty == want);
        return f;
    }

    std::vector<Level> bids_;
    std::vector<Level> asks_;
    std::uint64_t seq_ = 0;
    bool seeded_ = false;
};

}  // namespace arb
