// One market event, as it travels from socket to strategy.
//
// Fixed size and trivially copyable on purpose: events go through a lock-free
// ring, get written to a recorder file, and are read back by the replayer. A
// type with a heap pointer in it would need serialization at each hop and would
// break the guarantee that a recorded file replays to the identical book.
#pragma once

#include <array>
#include <cstdint>
#include <type_traits>

#include "clock.hpp"
#include "ids.hpp"
#include "../book/book_types.hpp"

namespace arb {

enum class EventKind : std::uint8_t {
    Snapshot   = 0,   // replaces the book
    Delta      = 1,   // one level changed
    Disconnect = 2,   // feed dropped; invalidate until re-seeded
    Heartbeat  = 3,   // liveness only, no book change
};

inline constexpr const char* name(EventKind k) noexcept {
    switch (k) {
        case EventKind::Snapshot:   return "snapshot";
        case EventKind::Delta:      return "delta";
        case EventKind::Disconnect: return "disconnect";
        case EventKind::Heartbeat:  return "heartbeat";
        default:                    return "?";
    }
}

// Snapshots carry their levels inline. 64 per side matches book capacity, so a
// snapshot can always express a full book without a second allocation.
inline constexpr std::size_t kEventLevels = 64;

struct MarketEvent {
    // ---- routing
    Venue     venue = Venue::CoinDCX;
    Instr     instr = Instr::BTCINR;
    EventKind kind  = EventKind::Heartbeat;
    Side      side  = Side::Bid;      // Delta only

    // ---- sequencing. seq == 0 means the venue does not number its messages.
    std::uint64_t seq = 0;

    // ---- time. exch_ts is the venue's own clock (never trust it for
    // durations); recv_ts is ours and is what latency is measured against.
    std::uint64_t exch_ts_ms = 0;
    Nanos         recv_ts    = 0;

    // ---- payload
    Paise price = 0;                  // Delta only
    Qty   qty   = 0;                  // Delta only; 0 removes the level

    std::uint8_t n_bids = 0;          // Snapshot only
    std::uint8_t n_asks = 0;
    std::array<Level, kEventLevels> bids{};
    std::array<Level, kEventLevels> asks{};

    std::size_t book() const noexcept { return book_id(venue, instr); }

    std::span<const Level> bid_span() const noexcept { return {bids.data(), n_bids}; }
    std::span<const Level> ask_span() const noexcept { return {asks.data(), n_asks}; }

    // ---- constructors for the three real kinds
    static MarketEvent make_delta(Venue v, Instr i, Side s, Paise p, Qty q,
                                  std::uint64_t seq, std::uint64_t exch_ms, Nanos recv) {
        MarketEvent e;
        e.venue = v; e.instr = i; e.kind = EventKind::Delta; e.side = s;
        e.price = p; e.qty = q; e.seq = seq;
        e.exch_ts_ms = exch_ms; e.recv_ts = recv;
        return e;
    }

    static MarketEvent make_snapshot(Venue v, Instr i,
                                     std::span<const Level> b, std::span<const Level> a,
                                     std::uint64_t seq, std::uint64_t exch_ms, Nanos recv) {
        MarketEvent e;
        e.venue = v; e.instr = i; e.kind = EventKind::Snapshot;
        e.seq = seq; e.exch_ts_ms = exch_ms; e.recv_ts = recv;
        e.n_bids = static_cast<std::uint8_t>(std::min(b.size(), kEventLevels));
        e.n_asks = static_cast<std::uint8_t>(std::min(a.size(), kEventLevels));
        for (std::size_t k = 0; k < e.n_bids; ++k) e.bids[k] = b[k];
        for (std::size_t k = 0; k < e.n_asks; ++k) e.asks[k] = a[k];
        return e;
    }

    static MarketEvent make_disconnect(Venue v, Instr i, Nanos recv) {
        MarketEvent e;
        e.venue = v; e.instr = i; e.kind = EventKind::Disconnect; e.recv_ts = recv;
        return e;
    }
};

static_assert(std::is_trivially_copyable_v<MarketEvent>,
              "MarketEvent must be memcpy-able: it crosses a ring and a file");

}  // namespace arb
