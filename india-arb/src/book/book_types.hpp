// Types shared by every order book implementation.
#pragma once

#include <cstdint>

#include "../core/fixed.hpp"

namespace arb {

enum class Side : std::uint8_t { Bid = 0, Ask = 1 };

inline constexpr Side opposite(Side s) noexcept {
    return s == Side::Bid ? Side::Ask : Side::Bid;
}

inline constexpr const char* name(Side s) noexcept {
    return s == Side::Bid ? "bid" : "ask";
}

// One price level. Exactly 16 bytes, so four fit in a 64-byte cache line.
// A ten-level VWAP walk therefore touches three cache lines, where a
// std::map would touch ten scattered node allocations.
struct Level {
    Paise price = 0;
    Qty   qty   = 0;

    friend constexpr bool operator==(const Level&, const Level&) = default;
};

static_assert(sizeof(Level) == 16, "Level must stay cache-line friendly");

// Result of walking the book for a requested quantity.
//
// Deliberately returns integer notional rather than a VWAP double: the
// accumulation stays exact and we divide once, only where a price is needed.
// `qty < requested` is a partial fill, which is a real outcome and not an
// error — a two-leg arbitrage is not successful just because both quoted
// prices looked profitable.
struct Fill {
    Qty          qty      = 0;   // actually filled
    Paise        notional = 0;   // total paise paid or received
    std::uint8_t levels   = 0;   // how many price levels were consumed
    bool         complete = false;

    // Volume-weighted average price, in paise per unit. Reporting value.
    constexpr Paise vwap() const noexcept {
        if (qty == 0) return 0;
        return static_cast<Paise>(
            (static_cast<__int128>(notional) * kQtyScale) / static_cast<__int128>(qty));
    }

    constexpr bool empty() const noexcept { return qty == 0; }
};

// Why a book is not usable. Anything other than Ok means do not trade on it.
enum class BookState : std::uint8_t {
    Ok            = 0,
    NeverSeeded   = 1,   // no snapshot has arrived yet
    SequenceGap   = 2,   // a delta was missed; awaiting fresh snapshot
    Crossed       = 3,   // best bid >= best ask; the feed is lying to us
    Synchronizing = 4,   // socket open, deltas buffering, snapshot in flight
};

inline constexpr const char* name(BookState s) noexcept {
    switch (s) {
        case BookState::Ok:          return "ok";
        case BookState::NeverSeeded: return "never-seeded";
        case BookState::SequenceGap: return "sequence-gap";
        case BookState::Crossed:     return "crossed";
        case BookState::Synchronizing: return "synchronizing";
        default:                     return "?";
    }
}

}  // namespace arb
