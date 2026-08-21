// The slow order book. Deliberately obvious, deliberately unoptimized.
//
// This exists for exactly one reason: to be so simple that it is clearly
// correct, so that book.hpp can be tested against it. Feed both the same event
// stream and assert they hold identical state after *every* event, and the
// ordering bugs that hand-written unit tests miss have nowhere to hide.
//
// It is never shipped and never benchmarked as a candidate. It is the oracle.
//
// Rule: if you are tempted to optimize this file, don't. Its value is that a
// reader can verify it by inspection.
#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <span>
#include <vector>

#include "../core/clock.hpp"
#include "../core/ids.hpp"
#include "book_types.hpp"

namespace arb {

class BookMap {
public:
    BookMap() = default;

    void bind(Venue v, Instr i) noexcept { venue_ = v; instr_ = i; }
    Venue venue() const noexcept { return venue_; }
    Instr instr() const noexcept { return instr_; }

    BookState state() const noexcept { return state_; }
    bool ok() const noexcept { return state_ == BookState::Ok; }
    std::uint64_t seq() const noexcept { return seq_; }
    Nanos exch_ts() const noexcept { return exch_ts_; }
    Nanos recv_ts() const noexcept { return recv_ts_; }

    Nanos age_ns(Nanos now) const noexcept {
        return (recv_ts_ == 0 || now < recv_ts_) ? 0 : now - recv_ts_;
    }

    std::size_t bid_count() const noexcept { return bids_.size(); }
    std::size_t ask_count() const noexcept { return asks_.size(); }

    std::vector<Level> bids() const { return flatten(bids_); }
    std::vector<Level> asks() const { return flatten(asks_); }

    void clear() noexcept {
        bids_.clear(); asks_.clear();
        seq_ = 0; exch_ts_ = recv_ts_ = 0;
        state_ = BookState::NeverSeeded;
    }

    void invalidate(BookState why) noexcept {
        bids_.clear(); asks_.clear();
        state_ = why;
    }

    void apply_snapshot(std::span<const Level> bids,
                        std::span<const Level> asks,
                        std::uint64_t seq, Nanos exch_ts, Nanos recv_ts) {
        bids_.clear();
        asks_.clear();
        for (const Level& l : bids) if (l.qty > 0) bids_[l.price] = l.qty;
        for (const Level& l : asks) if (l.qty > 0) asks_[l.price] = l.qty;
        truncate(bids_);
        truncate(asks_);
        seq_ = seq;
        exch_ts_ = exch_ts;
        recv_ts_ = recv_ts;
        state_ = BookState::Ok;
        check_crossed();
    }

    bool apply_delta(Side side, Paise price, Qty qty,
                     std::uint64_t seq, Nanos exch_ts, Nanos recv_ts) {
        if (state_ == BookState::NeverSeeded) return false;

        if (seq != 0) {
            if (seq <= seq_) return true;
            if (seq != seq_ + 1) { invalidate(BookState::SequenceGap); return false; }
            seq_ = seq;
        }

        if (side == Side::Bid) {
            if (qty > 0) bids_[price] = qty; else bids_.erase(price);
            truncate(bids_);
        } else {
            if (qty > 0) asks_[price] = qty; else asks_.erase(price);
            truncate(asks_);
        }

        if (exch_ts) exch_ts_ = exch_ts;
        if (recv_ts) recv_ts_ = recv_ts;
        if (state_ == BookState::Crossed) state_ = BookState::Ok;
        check_crossed();
        return state_ != BookState::SequenceGap;
    }

    Paise best_bid() const noexcept { return bids_.empty() ? 0 : bids_.begin()->first; }
    Paise best_ask() const noexcept { return asks_.empty() ? 0 : asks_.begin()->first; }
    Qty best_bid_qty() const noexcept { return bids_.empty() ? 0 : bids_.begin()->second; }
    Qty best_ask_qty() const noexcept { return asks_.empty() ? 0 : asks_.begin()->second; }

    Paise mid() const noexcept {
        if (bids_.empty() || asks_.empty()) return 0;
        return (best_bid() + best_ask()) / 2;
    }

    Paise spread() const noexcept {
        if (bids_.empty() || asks_.empty()) return 0;
        return best_ask() - best_bid();
    }

    double spread_bps() const noexcept {
        return (bids_.empty() || asks_.empty()) ? 0.0 : to_bps(spread(), best_bid());
    }

    Fill walk_buy(Qty want) const { return walk(asks_, want); }
    Fill walk_sell(Qty want) const { return walk(bids_, want); }

    Qty depth_within(Side side, Paise limit) const {
        Qty total = 0;
        if (side == Side::Bid) {
            for (const auto& [p, q] : bids_) { if (p < limit) break; total += q; }
        } else {
            for (const auto& [p, q] : asks_) { if (p > limit) break; total += q; }
        }
        return total;
    }

    Qty depth_levels(Side side, std::size_t levels) const {
        Qty total = 0;
        std::size_t i = 0;
        if (side == Side::Bid) {
            for (const auto& [p, q] : bids_) { (void)p; if (i++ >= levels) break; total += q; }
        } else {
            for (const auto& [p, q] : asks_) { (void)p; if (i++ >= levels) break; total += q; }
        }
        return total;
    }

    double obi(std::size_t levels) const {
        const Qty b = depth_levels(Side::Bid, levels);
        const Qty a = depth_levels(Side::Ask, levels);
        const Qty sum = b + a;
        return sum == 0 ? 0.0 : static_cast<double>(b - a) / static_cast<double>(sum);
    }

private:
    using BidMap = std::map<Paise, Qty, std::greater<Paise>>;  // best first
    using AskMap = std::map<Paise, Qty, std::less<Paise>>;     // best first

    // Mirror the capacity limit of the array book so the two stay comparable.
    template <class M>
    static void truncate(M& m) {
        while (m.size() > 64) m.erase(std::prev(m.end()));
    }

    template <class M>
    static std::vector<Level> flatten(const M& m) {
        std::vector<Level> out;
        out.reserve(m.size());
        for (const auto& [p, q] : m) out.push_back(Level{p, q});
        return out;
    }

    template <class M>
    static Fill walk(const M& m, Qty want) {
        Fill f{};
        if (want <= 0) return f;
        std::size_t i = 0;
        for (const auto& [price, qty] : m) {
            if (f.qty >= want) break;
            ++i;
            const Qty take = std::min(qty, want - f.qty);
            if (take <= 0) continue;
            f.qty      += take;
            f.notional += notional(price, take);
            f.levels    = static_cast<std::uint8_t>(i);
        }
        f.complete = (f.qty == want);
        return f;
    }

    void check_crossed() noexcept {
        if (!bids_.empty() && !asks_.empty() && best_bid() >= best_ask()) {
            state_ = BookState::Crossed;
        }
    }

    BidMap bids_;
    AskMap asks_;
    std::uint64_t seq_ = 0;
    Nanos exch_ts_ = 0;
    Nanos recv_ts_ = 0;
    BookState state_ = BookState::NeverSeeded;
    Venue venue_ = Venue::CoinDCX;
    Instr instr_ = Instr::BTCINR;
};

}  // namespace arb
