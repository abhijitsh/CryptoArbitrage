// The record of one attempted arbitrage.
//
// Records what we EXPECTED at decision time alongside what we GOT at execution
// time. The difference between those two columns is the cost of latency, and
// it is the only honest way to measure adverse selection.
#pragma once

#include <cstdint>

#include "../cost/model.hpp"
#include "../strategy/opportunity.hpp"

namespace arb {

enum class Outcome : std::uint8_t {
    Filled       = 0,   // both legs, full size
    PartialBoth  = 1,   // both legs, reduced size — still flat
    OneLegged    = 2,   // one leg filled, the other did not: naked position
    Missed       = 3,   // opportunity gone by execution time
    Rejected     = 4,   // never sent — risk or inventory gate
};

inline constexpr const char* name(Outcome o) noexcept {
    switch (o) {
        case Outcome::Filled:      return "filled";
        case Outcome::PartialBoth: return "partial";
        case Outcome::OneLegged:   return "one-legged";
        case Outcome::Missed:      return "missed";
        case Outcome::Rejected:    return "rejected";
        default:                   return "?";
    }
}

struct SimulatedTrade {
    // ---- when
    Nanos decided_ns  = 0;
    Nanos executed_ns = 0;
    Nanos latency_ns  = 0;

    // ---- what
    Venue buy_venue  = Venue::CoinDCX;
    Venue sell_venue = Venue::Zebpay;
    Instr instr      = Instr::BTCINR;

    Qty requested_qty = 0;
    Qty filled_qty    = 0;

    // ---- expected, at decision time
    Paise expected_buy_vwap  = 0;
    Paise expected_sell_vwap = 0;
    Paise expected_net       = 0;

    // ---- actual, at execution time
    Paise actual_buy_vwap  = 0;
    Paise actual_sell_vwap = 0;
    Paise actual_gross     = 0;
    CostBreakdown costs{};
    Paise actual_net       = 0;

    // ---- context
    double w_state = 0.0;
    Outcome outcome = Outcome::Rejected;

    // The whole point of modelling latency: what the delay cost us.
    constexpr Paise latency_cost() const noexcept {
        return expected_net - actual_net;
    }

    constexpr bool flat() const noexcept {
        return outcome == Outcome::Filled || outcome == Outcome::PartialBoth;
    }
};

}  // namespace arb
