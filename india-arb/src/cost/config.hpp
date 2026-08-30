// Every rate the system charges, in one place.
//
// Nothing here is a constant in code. Exchange fees change, and Indian tax
// rates change with each Finance Act — TDS in particular has already moved
// once since it was introduced. These defaults are a starting point and MUST
// be confirmed against current exchange schedules and with a chartered
// accountant before any number derived from them is published.
//
// Rates are in basis points throughout: 100 bps = 1%.
#pragma once

#include <array>
#include <cstdint>

#include "../core/fixed.hpp"
#include "../core/ids.hpp"

namespace arb {

struct VenueFees {
    std::int64_t taker_bps = 50;      // crossing the spread
    std::int64_t maker_bps = 25;      // resting; unused while we are taker-only
    Paise withdrawal_flat  = 0;       // per crypto withdrawal, venue-specific
};

// India-specific statutory costs. This block is the substance of the research:
// it is absent from the source paper and from the v2 plan, and it is larger
// than every cost either of them does model.
struct TaxConfig {
    // Section 194S: 1% withheld on the transfer (sale) of a virtual digital
    // asset. Charged on gross notional, whether or not the trade made money.
    std::int64_t tds_bps = 100;

    // 18% GST on the exchange's fee — a tax on a fee, not on the trade.
    std::int64_t gst_on_fee_bps = 1800;

    // Section 115BBH: flat 30% on gains, no loss set-off, no deductions
    // beyond cost of acquisition. Applied at the portfolio level, not per
    // trade, so it lives in the metrics layer rather than CostBreakdown.
    std::int64_t capital_gains_bps = 3000;

    // TDS is a WITHHOLDING, not a tax: it is creditable at filing and comes
    // back. So the true per-trade economic cost is not 1% — it is the cost of
    // financing the withheld amount until refund. Modelling it as a flat 1%
    // haircut overstates the damage; modelling it as zero misses that it is
    // the binding constraint on turnover.
    std::int64_t carry_annual_bps = 700;   // cost of capital, 7%/yr
    std::int32_t refund_days      = 270;   // withheld until well after year end

    bool tds_enabled = true;               // ablation switch: model C vs C'
    bool gst_enabled = true;
};

struct CostConfig {
    std::array<VenueFees, kVenues> venue{};
    TaxConfig tax{};

    // Ablation switches. Each corresponds to a row in the experiment table, so
    // a model variant is a config, not a code branch.
    bool charge_fees      = true;   // model C onward
    bool charge_slippage  = true;   // implicit in walking the book; see note
    bool charge_transfer  = false;  // only when a leg requires settlement

    static CostConfig defaults() {
        CostConfig c;
        // Taker fees for the two ANALYSED venues are operator-supplied
        // (2026-08-31): 5 bps a side on both CoinDCX and WazirX. They are not
        // independently verified against either exchange's published tier
        // table, and both exchanges revise those tables with promotions, so
        // confirm before publishing a figure that depends on them.
        //
        // They matter enormously. At the previous placeholder of 50/20 the
        // cost floor was 87.8 bps and nothing survived it; at 5/5 it is 17.0
        // bps and the answer changes. That sensitivity is why edge.exe sweeps
        // the fee rather than trusting any single row, this one included.
        //
        // There is one taker_bps per venue, applied to whichever leg that
        // venue is on. If a venue ever charges differently for buying and
        // selling, this struct cannot express it and will need a second field.
        c.venue[static_cast<std::size_t>(Venue::CoinDCX)] = VenueFees{5, 25, 0};
        c.venue[static_cast<std::size_t>(Venue::WazirX)]  = VenueFees{5, 20, 0};
        // Zebpay is Monitor-only - scan() never pairs it - so this remains an
        // unverified placeholder and reaches no traded number.
        c.venue[static_cast<std::size_t>(Venue::Zebpay)]  = VenueFees{45, 15, 0};
        return c;
    }

    const VenueFees& fees(Venue v) const noexcept {
        return venue[static_cast<std::size_t>(v)];
    }
};

}  // namespace arb
