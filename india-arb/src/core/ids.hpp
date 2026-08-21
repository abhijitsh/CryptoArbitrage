// The universe, fixed at compile time.
//
// Three venues times two instruments is six order books. That is the entire
// market this system knows about, and knowing it at compile time is what lets
// every lookup be array indexing instead of string hashing.
//
// The reference C++ framework keyed its graph on currency strings and linearly
// scanned an edge vector on every price update. At six books there is nothing
// to scan and nothing to hash.
#pragma once

#include <cstddef>
#include <cstdint>

namespace arb {

enum class Venue : std::uint8_t {
    CoinDCX = 0,   // WebSocket, incremental deltas, sequenced, 50 levels. Primary.
    Zebpay  = 1,   // REST poll, full snapshots, 15 levels. Monitoring only.
    WazirX  = 2,   // WebSocket, full snapshots, 20 levels.
    Count   = 3,
};

// What a venue is allowed to contribute to.
//
// Not every venue we record is a venue we may draw conclusions from, and the
// difference has to be enforced rather than remembered. CoinDCX and WazirX
// both PUSH: when they are silent the book did not change. Zebpay is POLLED:
// when it is silent, nobody looked. Those are different objects, and comparing
// a pushed quote against a polled one manufactures edges out of the sampling
// interval — 2.5 s of one-sided staleness looks exactly like a 2.5 s-old
// arbitrage. In the 3.7 h cross-check, 701 of 714 positive events had Zebpay
// on the sell leg, so this is not a small correction.
//
// Zebpay is therefore recorded, booked, and monitored, but never traded in the
// analysis. `scan()` will not pair it, and a test asserts that.
enum class VenueRole : std::uint8_t {
    Analysis = 0,   // may appear in an arbitrage pair and in results
    Monitor  = 1,   // recorded and booked; excluded from every result
};

inline constexpr VenueRole role_of(Venue v) noexcept {
    return v == Venue::Zebpay ? VenueRole::Monitor : VenueRole::Analysis;
}

inline constexpr bool tradeable(Venue v) noexcept {
    return role_of(v) == VenueRole::Analysis;
}

enum class Instr : std::uint8_t {
    BTCINR = 0,
    ETHINR = 1,
    Count  = 2,
};

// Which chain an instrument settles on. Matters only for W(t), which must be
// computed per chain because Bitcoin and Ethereum fee and confirmation
// dynamics have essentially nothing to do with each other.
enum class Chain : std::uint8_t {
    Bitcoin  = 0,
    Ethereum = 1,
    Count    = 2,
};

inline constexpr std::size_t kVenues = static_cast<std::size_t>(Venue::Count);
inline constexpr std::size_t kInstrs = static_cast<std::size_t>(Instr::Count);
inline constexpr std::size_t kBooks  = kVenues * kInstrs;   // 6
inline constexpr std::size_t kChains = static_cast<std::size_t>(Chain::Count);

// Index into the flat book array. This is the only "lookup" the hot path does.
inline constexpr std::size_t book_id(Venue v, Instr i) noexcept {
    return static_cast<std::size_t>(v) * kInstrs + static_cast<std::size_t>(i);
}

inline constexpr Venue venue_of(std::size_t book) noexcept {
    return static_cast<Venue>(book / kInstrs);
}

inline constexpr Instr instr_of(std::size_t book) noexcept {
    return static_cast<Instr>(book % kInstrs);
}

inline constexpr Chain chain_of(Instr i) noexcept {
    return i == Instr::BTCINR ? Chain::Bitcoin : Chain::Ethereum;
}

inline constexpr const char* name(Venue v) noexcept {
    switch (v) {
        case Venue::CoinDCX: return "coindcx";
        case Venue::Zebpay:  return "zebpay";
        case Venue::WazirX:  return "wazirx";
        default:             return "?";
    }
}

inline constexpr const char* name(Instr i) noexcept {
    switch (i) {
        case Instr::BTCINR: return "BTC_INR";
        case Instr::ETHINR: return "ETH_INR";
        default:            return "?";
    }
}

inline constexpr const char* name(Chain c) noexcept {
    switch (c) {
        case Chain::Bitcoin:  return "BTC";
        case Chain::Ethereum: return "ETH";
        default:              return "?";
    }
}

// How a venue publishes its book. Not cosmetic: a snapshot-only feed carries a
// quantization delay equal to its push interval, which is invisible in the
// message timestamps and will otherwise masquerade as real latency in the P95
// and P99 figures — and manufacture a false lead-lag result between venues.
enum class FeedModel : std::uint8_t {
    SnapshotAndDelta = 0,
    SnapshotOnly     = 1,
};

inline constexpr FeedModel feed_model(Venue v) noexcept {
    return v == Venue::CoinDCX ? FeedModel::SnapshotAndDelta
                               : FeedModel::SnapshotOnly;
}

}  // namespace arb
