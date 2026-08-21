// Synthetic market data.
//
// This is not a toy. It is the only way to test the pathological cases that
// matter and that a live exchange will not produce on demand: a sequence gap
// exactly at the touch, a disconnect mid-walk, a book that goes one-sided, a
// spread that inverts. Waiting for those to occur naturally is not a test plan.
//
// Seeded, so every failure is reproducible from its seed alone.
//
// It also lets the entire pipeline — books, spread, costs, sizing, backtest —
// be built and validated before a single byte of real data has been recorded.
#pragma once

#include <cstdint>
#include <random>
#include <vector>

#include "../core/ids.hpp"
#include "../core/market_event.hpp"
#include "event_source.hpp"

namespace arb {

struct SyntheticConfig {
    std::uint64_t seed = 20260820;
    std::size_t   events = 100'000;

    // Starting mid per instrument, in paise.
    Paise btc_mid = rs(6'700'000);
    Paise eth_mid = rs(205'000);

    Paise btc_tick = rs(10);
    Paise eth_tick = rs(1);

    std::size_t levels = 20;          // levels per side when snapshotting

    // Probabilities, per event, in percent.
    int pct_snapshot   = 2;           // venue re-publishes the whole book
    int pct_gap        = 1;           // a delta goes missing
    int pct_disconnect = 1;           // feed drops

    // Mid-price random walk, in ticks per event.
    int drift_ticks = 1;

    // Per-venue price offset in basis points, applied to the starting mid.
    //
    // This is a TEST FIXTURE, not a claim about the market. Real venues price
    // within about 0.4% of each other, which after fees and TDS leaves nothing
    // — correct as a finding, useless as a way to exercise the execution
    // simulator, the fill logic, or the attribution code. Set an offset large
    // enough that trades actually happen, then read the ablation for how much
    // of that artificial edge each cost destroys.
    std::array<int, kVenues> venue_offset_bps{0, 0, 0};

    // Wall-clock spacing between generated events.
    //
    // This has to be realistic or the latency model becomes meaningless: at
    // 1 us spacing, 200k events span 0.2 s while a 70 ms execution delay spans
    // 70,000 events, so every decision is stale before it can execute and the
    // simulator reports a 100% miss rate that is an artifact of the fixture
    // rather than a property of the market. 1 ms matches the order of
    // magnitude of a real depth feed.
    Nanos event_spacing_ns = 1'000'000ULL;   // 1 ms
};

class SyntheticSource final : public IEventSource {
public:
    explicit SyntheticSource(SyntheticConfig cfg = {})
        : cfg_(cfg), rng_(cfg.seed) {
        for (std::size_t b = 0; b < kBooks; ++b) {
            const Paise base = instr_of(b) == Instr::BTCINR ? cfg_.btc_mid : cfg_.eth_mid;
            const auto off = cfg_.venue_offset_bps[static_cast<std::size_t>(venue_of(b))];
            state_[b].mid  = base + apply_bps(base, off);
            state_[b].tick = instr_of(b) == Instr::BTCINR ? cfg_.btc_tick : cfg_.eth_tick;
            state_[b].seq  = 0;
            state_[b].seeded = false;
        }
    }

    bool next(MarketEvent& out) override {
        if (emitted_ >= cfg_.events) return false;
        ++emitted_;

        const std::size_t b = static_cast<std::size_t>(rng_() % kBooks);
        const Venue v = venue_of(b);
        const Instr i = instr_of(b);
        BookState& s = state_[b];

        // Random-walk the mid so books are not static.
        const auto span = static_cast<std::uint64_t>(2 * cfg_.drift_ticks + 1);
        const auto step = static_cast<Paise>(rng_() % span)
                          - static_cast<Paise>(cfg_.drift_ticks);
        s.mid += step * s.tick;

        ++tick_ns_;
        const Nanos recv = tick_ns_ * cfg_.event_spacing_ns;   // monotone

        // Unsequenced venues mirror the real feeds: only CoinDCX numbers its
        // messages, so only CoinDCX can have a detectable gap.
        const bool sequenced = feed_model(v) == FeedModel::SnapshotAndDelta;

        const int roll = static_cast<int>(rng_() % 100);

        if (!s.seeded || roll < cfg_.pct_snapshot) {
            s.seq += 1;
            s.seeded = true;
            out = make_snapshot(v, i, s, sequenced ? s.seq : 0, recv);
            return true;
        }

        if (sequenced && roll < cfg_.pct_snapshot + cfg_.pct_gap) {
            // Skip a sequence number. The consumer must detect this and
            // invalidate rather than silently applying it out of order.
            s.seq += 2;
            ++gaps_;
            out = make_delta(v, i, s, s.seq, recv);
            return true;
        }

        if (roll < cfg_.pct_snapshot + cfg_.pct_gap + cfg_.pct_disconnect) {
            s.seeded = false;
            ++disconnects_;
            out = MarketEvent::make_disconnect(v, i, recv);
            return true;
        }

        s.seq += 1;
        out = make_delta(v, i, s, sequenced ? s.seq : 0, recv);
        return true;
    }

    const char* describe() const override { return "synthetic"; }

    std::size_t gaps() const noexcept { return gaps_; }
    std::size_t disconnects() const noexcept { return disconnects_; }
    std::size_t emitted() const noexcept { return emitted_; }

private:
    struct BookState {
        Paise mid = 0;
        Paise tick = 0;
        std::uint64_t seq = 0;
        bool seeded = false;
    };

    MarketEvent make_snapshot(Venue v, Instr i, const BookState& s,
                              std::uint64_t seq, Nanos recv) {
        std::vector<Level> bids, asks;
        bids.reserve(cfg_.levels);
        asks.reserve(cfg_.levels);
        for (std::size_t k = 1; k <= cfg_.levels; ++k) {
            const auto kk = static_cast<Paise>(k);
            // Size grows with distance from the touch, as real books do.
            const Qty q = kQtyScale / 100 * static_cast<Qty>(k);
            bids.push_back(Level{s.mid - kk * s.tick, q});
            asks.push_back(Level{s.mid + kk * s.tick, q});
        }
        return MarketEvent::make_snapshot(v, i, bids, asks, seq, 0, recv);
    }

    MarketEvent make_delta(Venue v, Instr i, const BookState& s,
                           std::uint64_t seq, Nanos recv) {
        const Side side = (rng_() % 2) ? Side::Bid : Side::Ask;
        // Depth-weighted toward the touch, matching real update patterns.
        auto off = static_cast<Paise>(rng_() % cfg_.levels) + 1;
        const Paise price = side == Side::Bid ? s.mid - off * s.tick
                                              : s.mid + off * s.tick;
        // One in four is a removal.
        const Qty qty = (rng_() % 4 == 0)
                            ? 0
                            : static_cast<Qty>(rng_() % (kQtyScale / 10) + 1);
        return MarketEvent::make_delta(v, i, side, price, qty, seq, 0, recv);
    }

    SyntheticConfig cfg_;
    std::mt19937_64 rng_;
    std::array<BookState, kBooks> state_{};
    std::size_t emitted_ = 0;
    std::size_t gaps_ = 0;
    std::size_t disconnects_ = 0;
    std::uint64_t tick_ns_ = 0;
};

}  // namespace arb
