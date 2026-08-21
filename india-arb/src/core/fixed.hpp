// Integer money and quantity types.
//
// Everything in this system is an integer. Prices are paise, quantities are
// scaled by 1e8. Three reasons, all of which bit us if we used double:
//
//   1. Exact equality. Deleting a book level means matching a price exactly.
//      With double, 6716040.00 parsed twice can differ in the last bit and the
//      level never gets removed — the classic silent book-corruption bug.
//   2. Exact accumulation. Walking ten levels for a VWAP sums ten products.
//      In integers that sum is exact; we divide once, at the very end.
//   3. Deterministic replay. Same input file must produce byte-identical
//      output, or the ablation study cannot attribute a PnL difference to the
//      model change rather than to floating-point drift.
#pragma once

#include <cstdint>

namespace arb {

using Paise = std::int64_t;   // Rs 1 = 100 paise
using Qty   = std::int64_t;   // 1 unit (1 BTC, 1 ETH) = 100'000'000

inline constexpr Qty   kQtyScale   = 100'000'000;  // 1e8, satoshi convention
inline constexpr Paise kPaisePerRs = 100;

// Headroom check: BTC/INR near Rs 67,00,000 is 6.7e8 paise. One whole BTC is
// 1e8 in Qty. Their product is 6.7e16, comfortably inside int64's 9.2e18.
// We still widen to __int128 for the intermediate so that pathological sizes
// cannot overflow silently.

// Notional value in paise of `qty` units priced at `price` paise per unit.
// Truncates toward zero. All our values are positive, so this is floor.
inline constexpr Paise notional(Paise price, Qty qty) noexcept {
    return static_cast<Paise>(
        (static_cast<__int128>(price) * static_cast<__int128>(qty)) / kQtyScale);
}

// Inverse: how many units does `amount` paise buy at `price` paise per unit.
inline constexpr Qty qty_for(Paise amount, Paise price) noexcept {
    if (price == 0) return 0;
    return static_cast<Qty>(
        (static_cast<__int128>(amount) * kQtyScale) / static_cast<__int128>(price));
}

// Apply a rate expressed in basis points (1 bps = 0.01%). Used for fees, TDS,
// GST. Rounds half away from zero so a fee is never silently rounded to nothing.
inline constexpr Paise apply_bps(Paise amount, std::int64_t bps) noexcept {
    const __int128 num = static_cast<__int128>(amount) * bps;
    const __int128 den = 10'000;
    return static_cast<Paise>(num >= 0 ? (num + den / 2) / den
                                       : (num - den / 2) / den);
}

// Difference expressed in basis points of `base`. Returns double because this
// is a reporting value, never an input to further money arithmetic.
inline constexpr double to_bps(Paise diff, Paise base) noexcept {
    return base == 0 ? 0.0
                     : static_cast<double>(diff) * 10'000.0 / static_cast<double>(base);
}

// ---- conversions at the edges only -------------------------------------
// Exchange JSON arrives as decimal strings. Parsing those to Paise belongs in
// the venue adapters, which will do it digit-wise to avoid a double round-trip.
// These helpers exist for tests, config loading, and human-facing output.

inline constexpr Paise rs(std::int64_t rupees) noexcept {
    return rupees * kPaisePerRs;
}

inline constexpr Qty units(std::int64_t whole) noexcept {
    return whole * kQtyScale;
}

inline constexpr double to_rs(Paise p) noexcept {
    return static_cast<double>(p) / static_cast<double>(kPaisePerRs);
}

inline constexpr double to_units(Qty q) noexcept {
    return static_cast<double>(q) / static_cast<double>(kQtyScale);
}

}  // namespace arb
