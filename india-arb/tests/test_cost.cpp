// Cost engine test suite: costs and tax, executable spread, sizing.
//
// The TDS tests are the substance. They encode the distinction the whole
// project rests on: TDS is withheld cash (constrains the next trade) but only
// its carry is a permanent loss (constrains PnL). Conflating the two gives
// either a wildly pessimistic or a wildly optimistic answer.
#include <array>
#include <cstdio>
#include <vector>

#include "../src/book/book.hpp"
#include "../src/cost/model.hpp"
#include "../src/strategy/spread.hpp"
#include "harness.hpp"

using namespace arb;

namespace {

using BookSet = std::array<Book, kBooks>;

// Build a book with `levels` levels each side, `step` apart, `qty` per level.
Book make_book(Venue v, Instr i, Paise mid, Paise step, Qty qty, int levels = 20) {
    Book b;
    b.bind(v, i);
    std::vector<Level> bids, asks;
    for (int k = 1; k <= levels; ++k) {
        bids.push_back(Level{mid - k * step, qty});
        asks.push_back(Level{mid + k * step, qty});
    }
    b.apply_snapshot(bids, asks, 1, 0, 1000);
    return b;
}

}  // namespace

static void test_tds_arithmetic() {
    t::begin("cost: TDS withheld vs carry");

    CostEngine eng;
    // Sell Rs 1,00,000 worth. TDS is 1% = Rs 1,000 withheld.
    const Paise sell_notional = rs(100'000);
    const Paise withheld = apply_bps(sell_notional, eng.config().tax.tds_bps);
    CHECK_EQ(withheld, rs(1'000));

    // But the carry, at 7%/yr for 270 days, is far smaller than the 1%.
    const Paise carry = eng.carry_on(withheld);
    CHECK(carry > 0);
    CHECK_MSG(carry < withheld / 10,
              "carry should be a small fraction of the withholding");

    // 1000 * 700bps * 270/365 = ~51.8 rupees
    CHECK(carry > rs(50) && carry < rs(53));
    t::end();
}

static void test_cost_breakdown() {
    t::begin("cost: breakdown separates cash from economic");

    CostEngine eng;
    Fill buy{units(1), rs(100'000), 1, true};
    Fill sell{units(1), rs(101'000), 1, true};

    const CostBreakdown c = eng.evaluate(Venue::CoinDCX, Venue::Zebpay,
                                         buy, sell, rs(100'000), rs(101'000));

    // Fees come from the configured schedule, not from a number written here.
    // This test is about the arithmetic; pinning it to one fee table made it
    // fail the moment a real schedule replaced the placeholder, which is a
    // test breaking for the wrong reason.
    const CostConfig& cfg = eng.config();
    CHECK_EQ(c.taker_fee_buy,
             apply_bps(rs(100'000), cfg.fees(Venue::CoinDCX).taker_bps));
    CHECK_EQ(c.taker_fee_sell,
             apply_bps(rs(101'000), cfg.fees(Venue::Zebpay).taker_bps));
    // GST 18% on the two fees
    CHECK_EQ(c.gst_on_fees, apply_bps(c.taker_fee_buy + c.taker_fee_sell, 1800));
    // TDS on the SELL leg only
    CHECK_EQ(c.tds_withheld, apply_bps(rs(101'000), 100));

    // cash_out includes the full withholding; economic includes only its carry.
    CHECK(c.cash_out() > c.economic());
    CHECK_EQ(c.cash_out() - c.economic(), c.tds_withheld - c.tds_carry);

    // economic() must be exactly its parts, recomputed here from the config
    // rather than read back off the breakdown. If the two ever disagree, one
    // of them is wrong and this is the only place that would notice.
    const Paise want_fees  = c.taker_fee_buy + c.taker_fee_sell;
    const Paise want_gst   = apply_bps(want_fees, cfg.tax.gst_on_fee_bps);
    const Paise want_carry = eng.carry_on(apply_bps(rs(101'000), cfg.tax.tds_bps));
    CHECK_EQ(c.economic(), want_fees + want_gst + want_carry);

    // Whether 100 bps of gross survives is a fact about the fee schedule, not
    // about this code, so it is REPORTED and not asserted. It did not survive
    // at the 50/45 placeholder and it does at 5/45. The previous version of
    // this test asserted the verdict, which meant a unit test was quietly
    // holding a market conclusion in place while the inputs moved underneath it.
    const Paise gross = sell.notional - buy.notional;
    CHECK_EQ(gross, rs(1'000));
    std::printf(" [100 bps gross vs %.1f bps breakeven - %s]",
                to_bps(c.economic(), buy.notional),
                gross > c.economic() ? "survives" : "does not survive");
    t::end();
}

static void test_tds_ablation_switch() {
    t::begin("cost: TDS switch is the C -> C' ablation");

    Fill buy{units(1), rs(100'000), 1, true};
    Fill sell{units(1), rs(102'000), 1, true};   // 200 bps gross

    CostConfig with = CostConfig::defaults();
    CostConfig without = CostConfig::defaults();
    without.tax.tds_enabled = false;

    const CostBreakdown c1 = CostEngine(with).evaluate(
        Venue::CoinDCX, Venue::Zebpay, buy, sell, 0, 0);
    const CostBreakdown c0 = CostEngine(without).evaluate(
        Venue::CoinDCX, Venue::Zebpay, buy, sell, 0, 0);

    CHECK_EQ(c0.tds_withheld, Paise{0});
    CHECK_EQ(c0.tds_carry, Paise{0});
    CHECK(c1.tds_withheld > 0);

    // Turning TDS off changes cash requirements dramatically but economic
    // cost only slightly. That gap IS the finding.
    CHECK(c1.cash_out() - c0.cash_out() > rs(1'000));
    CHECK(c1.economic() - c0.economic() < rs(100));
    t::end();
}

static void test_rebalance_route_choice() {
    t::begin("cost: transfer vs sell is a real trade-off");

    CostEngine eng;
    const Paise amount = rs(1'000'000);          // Rs 10 lakh to move

    // Moving your own coin between your own accounts is not a sale: no TDS,
    // just withdrawal and network fees.
    const Paise by_transfer = eng.transfer_cost(Venue::CoinDCX, rs(500));
    // Selling to rebalance pays fees, GST, and the TDS carry.
    const Paise by_selling  = eng.sell_to_rebalance_cost(Venue::CoinDCX, amount);

    CHECK(by_transfer > 0);
    CHECK(by_selling > 0);
    CHECK_MSG(by_transfer < by_selling,
              "at Rs 10L, transferring should beat selling");

    // But at small size the fixed network fee dominates and selling wins.
    const Paise small = rs(2'000);
    CHECK(eng.sell_to_rebalance_cost(Venue::CoinDCX, small) < by_transfer);
    t::end();
}

static void test_executable_spread() {
    t::begin("spread: executable edge shrinks with size");

    CostConfig cfg = CostConfig::defaults();
    cfg.charge_fees = false;          // isolate slippage from fees
    cfg.tax.tds_enabled = false;
    cfg.tax.gst_enabled = false;
    CostEngine eng(cfg);

    // Buy venue is cheap, sell venue is dear: a genuine mispricing.
    const Book buy  = make_book(Venue::CoinDCX, Instr::BTCINR,
                                rs(6'700'000), rs(100), kQtyScale / 100);
    const Book sell = make_book(Venue::Zebpay, Instr::BTCINR,
                                rs(6'750'000), rs(100), kQtyScale / 100);

    // Small size: fills at the touch, edge close to the quoted difference.
    const Opportunity small = evaluate_at(buy, sell, Instr::BTCINR,
                                          kQtyScale / 1000, eng);
    // Large size: walks deep into both books, slippage erodes the edge.
    const Opportunity large = evaluate_at(buy, sell, Instr::BTCINR,
                                          kQtyScale / 10, eng);

    CHECK(small.gross_pnl > 0);
    CHECK(large.gross_pnl > 0);
    CHECK_MSG(small.gross_bps() > large.gross_bps(),
              "edge in bps must decay as size grows");
    CHECK(large.buy_fill.levels > small.buy_fill.levels);
    CHECK(large.costs.slippage_total() > small.costs.slippage_total());
    t::end();
}

static void test_sizing_picks_net_not_gross() {
    t::begin("spread: sizing maximizes net, not volume");

    CostEngine eng;   // full costs on
    const Book buy  = make_book(Venue::CoinDCX, Instr::BTCINR,
                                rs(6'700'000), rs(500), kQtyScale / 200);
    const Book sell = make_book(Venue::Zebpay, Instr::BTCINR,
                                rs(6'900'000), rs(500), kQtyScale / 200);

    StrategyConfig sc;
    const Opportunity best = best_size(buy, sell, Instr::BTCINR, eng, sc);

    // Whatever it picked, no other ladder rung may beat it on net.
    for (const Qty q : sc.ladder) {
        const Opportunity o = evaluate_at(buy, sell, Instr::BTCINR, q, eng);
        CHECK_MSG(o.net_pnl <= best.net_pnl,
                  "a ladder rung beat the chosen size on net PnL");
    }
    // And it must not simply be the largest available volume.
    CHECK(best.quantity > 0);
    t::end();
}

static void test_realistic_market_is_unprofitable() {
    t::begin("spread: real observed spreads do not survive costs");

    CostEngine eng;   // full costs: fees, GST, TDS

    // Prices measured live on 2026-08-19: the best cross-venue gross edge
    // across all six directed pairs was +3.4 bps, CoinDCX -> Zebpay.
    Book buy;  buy.bind(Venue::CoinDCX, Instr::BTCINR);
    Book sell; sell.bind(Venue::Zebpay, Instr::BTCINR);
    buy.apply_snapshot(std::vector<Level>{{rs(6'712'775), kQtyScale}},
                       std::vector<Level>{{rs(6'716'040), kQtyScale}}, 1, 0, 0);
    sell.apply_snapshot(std::vector<Level>{{rs(6'718'346), kQtyScale}},
                        std::vector<Level>{{rs(6'770'066), kQtyScale}}, 1, 0, 0);

    const Opportunity o = evaluate_at(buy, sell, Instr::BTCINR,
                                      kQtyScale / 100, eng);   // 0.01 BTC

    CHECK_MSG(o.gross_pnl > 0, "these prices do show a positive gross edge");
    CHECK_MSG(o.net_pnl < 0, "but it must not survive real costs");
    CHECK(o.reject == Reject::CostsExceedEdge);
    CHECK(!o.executable);

    std::printf(" [gross %+.1f bps, breakeven %.1f bps, net %+.1f bps]",
                o.gross_bps(), o.breakeven_bps(), o.net_bps());
    t::end();
}

static void test_scan_all_pairs() {
    t::begin("spread: scan covers every directed pair");

    BookSet books;
    for (std::size_t b = 0; b < kBooks; ++b) {
        const Venue v = venue_of(b);
        const Instr i = instr_of(b);
        const Paise mid = (i == Instr::BTCINR) ? rs(6'700'000) : rs(205'000);
        books[b] = make_book(v, i, mid + static_cast<Paise>(b) * rs(100),
                             rs(50), kQtyScale / 100);
    }

    CostEngine eng;
    StrategyConfig sc;
    const auto found = scan(books, Instr::BTCINR, eng, sc);

    // Two ANALYSIS venues -> 2*1 = 2 directed pairs. Zebpay is recorded and
    // booked but monitored only, because it is polled over REST at 5 s while
    // the other two push: comparing a polled quote against a pushed one turns
    // the sampling interval into apparent edge. This is enforced here so the
    // limitation cannot quietly regress into the results.
    CHECK_EQ(found.size(), std::size_t{2});
    for (const Opportunity& o : found) {
        CHECK(o.buy_venue != o.sell_venue);
        CHECK(o.instr == Instr::BTCINR);
        CHECK(o.buy_venue  != Venue::Zebpay);
        CHECK(o.sell_venue != Venue::Zebpay);
        CHECK(tradeable(o.buy_venue));
        CHECK(tradeable(o.sell_venue));
    }

    // The roles themselves, so a future edit to role_of() fails loudly here
    // rather than silently changing what the paper is about.
    CHECK(tradeable(Venue::CoinDCX));
    CHECK(tradeable(Venue::WazirX));
    CHECK(!tradeable(Venue::Zebpay));

    // A monitored venue is still BOOKED — it is excluded from arbitrage, not
    // from the data. Losing that distinction would silently stop the recording.
    CHECK(books[book_id(Venue::Zebpay, Instr::BTCINR)].ok());
    t::end();
}

int main() {
    std::printf("\ncost engine test suite\n\n");
    test_tds_arithmetic();
    test_cost_breakdown();
    test_tds_ablation_switch();
    test_rebalance_route_choice();
    test_executable_spread();
    test_sizing_picks_net_not_gross();
    test_realistic_market_is_unprofitable();
    test_scan_all_pairs();
    return t::report();
}
