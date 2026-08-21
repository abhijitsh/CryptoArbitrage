// Performance and cost attribution.
//
// The headline number is not net PnL. It is the attribution: which cost line
// destroyed the edge. "The strategy lost money" is not a finding; "the strategy
// lost money because the breakeven threshold is 117 bps and the market offers
// 3" is.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "../exec/trade.hpp"

namespace arb {

struct Attribution {
    Paise gross          = 0;
    Paise taker_fees     = 0;
    Paise gst            = 0;
    Paise tds_carry      = 0;
    Paise slippage       = 0;   // informational; already inside gross
    Paise transfer       = 0;
    Paise net            = 0;

    Paise peak_tds_withheld = 0;   // the working-capital constraint
    Paise total_tds_withheld = 0;
};

struct Performance {
    std::uint64_t trades      = 0;
    std::uint64_t wins        = 0;
    std::uint64_t losses      = 0;
    std::uint64_t filled      = 0;
    std::uint64_t partial     = 0;
    std::uint64_t one_legged  = 0;
    std::uint64_t missed      = 0;

    Paise  net_pnl        = 0;
    Paise  gross_pnl      = 0;
    Paise  latency_cost   = 0;
    double win_rate       = 0.0;
    double sharpe         = 0.0;
    Paise  max_drawdown   = 0;
    double fill_rate      = 0.0;

    double mean_net_bps   = 0.0;
    double mean_breakeven_bps = 0.0;

    Attribution attribution{};
};

inline Performance summarize(const std::vector<SimulatedTrade>& trades) {
    Performance p;
    if (trades.empty()) return p;

    std::vector<double> returns;
    returns.reserve(trades.size());

    Paise equity = 0, peak = 0, worst_dd = 0;
    Paise withheld_outstanding = 0;

    for (const SimulatedTrade& t : trades) {
        switch (t.outcome) {
            case Outcome::Filled:      ++p.filled;     break;
            case Outcome::PartialBoth: ++p.partial;    break;
            case Outcome::OneLegged:   ++p.one_legged; break;
            case Outcome::Missed:      ++p.missed;     break;
            case Outcome::Rejected:                    break;
        }
        if (t.outcome == Outcome::Missed || t.outcome == Outcome::Rejected) continue;

        ++p.trades;
        p.net_pnl      += t.actual_net;
        p.gross_pnl    += t.actual_gross;
        p.latency_cost += t.latency_cost();

        if (t.actual_net > 0) ++p.wins; else ++p.losses;

        p.attribution.gross      += t.actual_gross;
        p.attribution.taker_fees += t.costs.taker_fee_buy + t.costs.taker_fee_sell;
        p.attribution.gst        += t.costs.gst_on_fees;
        p.attribution.tds_carry  += t.costs.tds_carry;
        p.attribution.slippage   += t.costs.slippage_total();
        p.attribution.transfer   += t.costs.withdrawal_fee + t.costs.network_fee
                                  + t.costs.deposit_fee;

        // Withheld capital accumulates and is not returned within the run.
        // This is the binding constraint the plan predicts, made measurable.
        withheld_outstanding += t.costs.tds_withheld;
        p.attribution.total_tds_withheld += t.costs.tds_withheld;
        p.attribution.peak_tds_withheld =
            std::max(p.attribution.peak_tds_withheld, withheld_outstanding);

        equity += t.actual_net;
        peak = std::max(peak, equity);
        worst_dd = std::max(worst_dd, peak - equity);

        if (t.actual_buy_vwap > 0 && t.filled_qty > 0) {
            const Paise base = notional(t.actual_buy_vwap, t.filled_qty);
            if (base > 0) returns.push_back(to_bps(t.actual_net, base));
        }
    }

    p.attribution.net = p.net_pnl;
    p.max_drawdown = worst_dd;

    const std::uint64_t attempts = p.trades + p.missed;
    p.fill_rate = attempts ? static_cast<double>(p.filled) / static_cast<double>(attempts) : 0.0;
    p.win_rate  = p.trades ? static_cast<double>(p.wins) / static_cast<double>(p.trades) : 0.0;

    if (returns.size() > 1) {
        double sum = 0;
        for (double r : returns) sum += r;
        const double mean = sum / static_cast<double>(returns.size());
        double var = 0;
        for (double r : returns) var += (r - mean) * (r - mean);
        var /= static_cast<double>(returns.size() - 1);
        const double sd = std::sqrt(var);
        p.mean_net_bps = mean;
        // Per-trade Sharpe. Deliberately NOT annualized: annualizing a short
        // sample is how backtests produce impressive meaningless numbers.
        p.sharpe = sd > 0 ? mean / sd : 0.0;
    }
    return p;
}

}  // namespace arb
