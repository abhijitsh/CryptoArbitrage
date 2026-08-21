// What a round-trip arbitrage actually costs.
//
// The structure the v2 plan specified, plus the three India-specific lines it
// omitted: TDS withholding, the carry on that withholding, and GST on fees.
//
// Everything is integer paise. Every field is reported separately, because the
// research question is not "what is net PnL" but "which cost destroys the
// edge" — and a single lumped number cannot answer that.
#pragma once

#include <cstdint>

#include "../book/book_types.hpp"
#include "../core/fixed.hpp"
#include "../core/ids.hpp"
#include "config.hpp"

namespace arb {

struct CostBreakdown {
    // ---- exchange
    Paise taker_fee_buy  = 0;
    Paise taker_fee_sell = 0;
    Paise gst_on_fees    = 0;

    // ---- statutory (India)
    Paise tds_withheld   = 0;   // cash that leaves today; refundable later
    Paise tds_carry      = 0;   // the part of it you never get back

    // ---- microstructure
    // Slippage is not charged separately — walking the book already prices it
    // into buy and sell notionals. It is reported here so the attribution
    // table can show it, and computed as (vwap - touch) * qty.
    Paise slippage_buy   = 0;
    Paise slippage_sell  = 0;

    // ---- settlement, only when a leg requires moving coin
    Paise withdrawal_fee = 0;
    Paise network_fee    = 0;
    Paise deposit_fee    = 0;

    // ---- carried positions
    Paise inventory_carry = 0;

    // Cash actually leaving the account on this trade.
    constexpr Paise cash_out() const noexcept {
        return taker_fee_buy + taker_fee_sell + gst_on_fees + tds_withheld
             + withdrawal_fee + network_fee + deposit_fee;
    }

    // Economic cost: excludes the refundable portion of TDS, includes its carry.
    // This is the number that belongs in PnL. cash_out() is the number that
    // determines whether you can afford the next trade.
    constexpr Paise economic() const noexcept {
        return taker_fee_buy + taker_fee_sell + gst_on_fees + tds_carry
             + withdrawal_fee + network_fee + deposit_fee + inventory_carry;
    }

    // Slippage is informational; it is already inside the fill notionals.
    constexpr Paise slippage_total() const noexcept {
        return slippage_buy + slippage_sell;
    }
};

class CostEngine {
public:
    explicit CostEngine(CostConfig cfg = CostConfig::defaults()) : cfg_(cfg) {}

    const CostConfig& config() const noexcept { return cfg_; }
    CostConfig& config() noexcept { return cfg_; }

    // Cost of buying `buy` on `bv` and selling `sell` on `sv`.
    //
    // touch_buy / touch_sell are the best ask and best bid at decision time,
    // used only to attribute slippage. They do not affect the totals.
    CostBreakdown evaluate(Venue bv, Venue sv,
                           const Fill& buy, const Fill& sell,
                           Paise touch_buy, Paise touch_sell) const {
        CostBreakdown c;

        if (cfg_.charge_fees) {
            c.taker_fee_buy  = apply_bps(buy.notional,  cfg_.fees(bv).taker_bps);
            c.taker_fee_sell = apply_bps(sell.notional, cfg_.fees(sv).taker_bps);
            if (cfg_.tax.gst_enabled) {
                c.gst_on_fees = apply_bps(c.taker_fee_buy + c.taker_fee_sell,
                                          cfg_.tax.gst_on_fee_bps);
            }
        }

        // TDS is charged on the SELL leg only — it is a tax on transfer, and
        // buying is not a transfer of your asset.
        if (cfg_.tax.tds_enabled) {
            c.tds_withheld = apply_bps(sell.notional, cfg_.tax.tds_bps);
            c.tds_carry    = carry_on(c.tds_withheld);
        }

        if (cfg_.charge_slippage) {
            // Buying above the touch and selling below it are both losses.
            if (buy.qty > 0 && touch_buy > 0) {
                c.slippage_buy = buy.notional - notional(touch_buy, buy.qty);
            }
            if (sell.qty > 0 && touch_sell > 0) {
                c.slippage_sell = notional(touch_sell, sell.qty) - sell.notional;
            }
        }

        return c;
    }

    // Financing cost of capital withheld until refund.
    Paise carry_on(Paise withheld) const noexcept {
        const __int128 num = static_cast<__int128>(withheld)
                           * cfg_.tax.carry_annual_bps
                           * cfg_.tax.refund_days;
        return static_cast<Paise>(num / (10'000LL * 365LL));
    }

    // Cost of moving coin between venues, in paise. Called by the rebalancer,
    // never by the trade path — with pre-positioned inventory the arbitrage
    // legs never touch a blockchain.
    //
    // The point of this function is the comparison it enables: moving your own
    // coin between your own accounts is NOT a sale, so it incurs no TDS.
    // Selling to rebalance incurs 1%. That trade-off is where W(t) earns its
    // place in the system.
    Paise transfer_cost(Venue from, Paise network_fee_paise) const noexcept {
        return cfg_.fees(from).withdrawal_flat + network_fee_paise;
    }

    // What the same rebalance would cost if done by selling instead.
    Paise sell_to_rebalance_cost(Venue at, Paise notional_paise) const noexcept {
        Paise c = apply_bps(notional_paise, cfg_.fees(at).taker_bps);
        if (cfg_.tax.gst_enabled) c += apply_bps(c, cfg_.tax.gst_on_fee_bps);
        if (cfg_.tax.tds_enabled) c += carry_on(apply_bps(notional_paise, cfg_.tax.tds_bps));
        return c;
    }

private:
    CostConfig cfg_;
};

}  // namespace arb
