// A fully evaluated arbitrage opportunity.
//
// The v2 plan is explicit that this must not be `if (spread > threshold)
// execute()`. An opportunity carries everything needed to explain itself:
// what it would cost, why it was rejected, and how confident we are that it
// still exists.
#pragma once

#include <cstdint>

#include "../book/book_types.hpp"
#include "../cost/model.hpp"
#include "../core/ids.hpp"

namespace arb {

enum class Reject : std::uint8_t {
    None            = 0,
    BookNotOk       = 1,   // gap, disconnect, crossed, or never seeded
    NoQuantity      = 2,   // nothing fills on one side
    NegativeGross   = 3,   // the venues are not mispriced at all
    CostsExceedEdge = 4,   // gross positive, net negative — the common case
    BelowThreshold  = 5,   // net positive but too small to bother
    Stale           = 6,   // book older than the staleness budget
    InventoryLimit  = 7,   // would breach a position cap
};

inline constexpr const char* name(Reject r) noexcept {
    switch (r) {
        case Reject::None:            return "ok";
        case Reject::BookNotOk:       return "book-not-ok";
        case Reject::NoQuantity:      return "no-quantity";
        case Reject::NegativeGross:   return "negative-gross";
        case Reject::CostsExceedEdge: return "costs-exceed-edge";
        case Reject::BelowThreshold:  return "below-threshold";
        case Reject::Stale:           return "stale";
        case Reject::InventoryLimit:  return "inventory-limit";
        default:                      return "?";
    }
}

struct Opportunity {
    // ---- what
    Venue buy_venue  = Venue::CoinDCX;
    Venue sell_venue = Venue::Zebpay;
    Instr instr      = Instr::BTCINR;

    Qty   quantity   = 0;
    Fill  buy_fill{};
    Fill  sell_fill{};

    // ---- prices, all paise
    Paise buy_touch  = 0;
    Paise sell_touch = 0;
    Paise buy_vwap   = 0;
    Paise sell_vwap  = 0;

    // ---- money
    Paise gross_pnl = 0;          // sell notional - buy notional
    CostBreakdown costs{};
    Paise net_pnl   = 0;          // gross - costs.economic()
    Paise cash_required = 0;      // buy notional + cash_out(); the real constraint

    // ---- context
    double w_state          = 0.0;   // W(t) for this instrument's chain
    Nanos  book_age_ns      = 0;     // oldest of the two books
    Nanos  est_latency_ns   = 0;
    std::uint64_t detected_ns = 0;

    // ---- verdict
    bool   executable = false;
    Reject reject     = Reject::None;

    double gross_bps() const noexcept {
        return buy_fill.notional == 0 ? 0.0 : to_bps(gross_pnl, buy_fill.notional);
    }
    double net_bps() const noexcept {
        return buy_fill.notional == 0 ? 0.0 : to_bps(net_pnl, buy_fill.notional);
    }
    // How much gross edge a trade of this shape needs just to break even.
    double breakeven_bps() const noexcept {
        return buy_fill.notional == 0
                   ? 0.0
                   : to_bps(costs.economic(), buy_fill.notional);
    }
};

}  // namespace arb
