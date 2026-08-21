// Network state test suite: the W(t) engine, and the SPSC ring.
//
// The W tests encode the four corrections to the paper's formulation:
// per chain, winsorized, fixed calibration window, and alpha estimated rather
// than assumed. Plus the thing that actually matters operationally — W gates
// the rebalancing ROUTE, it does not veto trades.
#include <cstdio>
#include <thread>
#include <vector>

#include "../src/core/spsc_ring.hpp"
#include "../src/network/w_engine.hpp"
#include "harness.hpp"

using namespace arb;

static void test_w_normalization() {
    t::begin("W: normalized, clamped, per chain");

    WEngine eng;
    WCalibration btc;
    btc.t_min = 600;  btc.t_max = 3600;     // 10 min .. 1 h
    btc.g_min = 1;    btc.g_max = 100;      // sat/vB
    btc.alpha = 0.6;  btc.beta = 0.4;
    btc.fitted = true;
    eng.calibrate(Chain::Bitcoin, btc);

    // Midpoint of both ranges -> W = 0.5 regardless of the weights.
    eng.update(Chain::Bitcoin, NetworkSample{1000, 2100.0, 50.5});
    WState w = eng.get(Chain::Bitcoin);
    CHECK(w.t_norm > 0.49 && w.t_norm < 0.51);
    CHECK(w.g_norm > 0.49 && w.g_norm < 0.51);
    CHECK(w.W > 0.49 && w.W < 0.51);
    CHECK(w.fitted);

    // Beyond the calibrated range, clamp rather than run past 1.
    eng.update(Chain::Bitcoin, NetworkSample{2000, 99999.0, 99999.0});
    w = eng.get(Chain::Bitcoin);
    CHECK_MSG(w.W <= 1.0, "W must stay in [0,1]");
    CHECK(w.t_norm == 1.0);

    eng.update(Chain::Bitcoin, NetworkSample{3000, 0.0, 0.0});
    w = eng.get(Chain::Bitcoin);
    CHECK(w.W >= 0.0);
    CHECK(w.t_norm == 0.0);

    // Weights are respected: all weight on fee ignores confirmation time.
    WCalibration fee_only = btc;
    fee_only.alpha = 0.0; fee_only.beta = 1.0;
    eng.calibrate(Chain::Bitcoin, fee_only);
    eng.update(Chain::Bitcoin, NetworkSample{4000, 3600.0, 1.0});
    w = eng.get(Chain::Bitcoin);
    CHECK_MSG(w.W < 0.01, "alpha=0 must ignore confirmation time entirely");
    t::end();
}

static void test_w_per_chain_independent() {
    t::begin("W: chains are independent");

    WEngine eng;
    WCalibration c;
    c.t_min = 0; c.t_max = 100; c.g_min = 0; c.g_max = 100;
    c.alpha = 0.5; c.beta = 0.5; c.fitted = true;
    eng.calibrate(Chain::Bitcoin, c);
    eng.calibrate(Chain::Ethereum, c);

    eng.update(Chain::Bitcoin,  NetworkSample{1000, 90.0, 90.0});   // congested
    eng.update(Chain::Ethereum, NetworkSample{1000, 10.0, 10.0});   // quiet

    const WState b = eng.get(Chain::Bitcoin);
    const WState e = eng.get(Chain::Ethereum);
    CHECK(b.W > 0.85);
    CHECK(e.W < 0.15);
    CHECK_MSG(b.W != e.W, "one W applied to both chains teaches nothing");

    // Instruments route to the right chain.
    CHECK(eng.get(Instr::BTCINR).W == b.W);
    CHECK(eng.get(Instr::ETHINR).W == e.W);
    t::end();
}

static void test_w_staleness() {
    t::begin("W: stale samples are marked, not trusted");

    WEngine eng;
    WCalibration c;
    c.t_min = 0; c.t_max = 100; c.g_min = 0; c.g_max = 100; c.fitted = true;
    eng.calibrate(Chain::Bitcoin, c);

    // Never fed: stale from the start.
    CHECK(eng.get(Chain::Bitcoin, 1'000'000).stale);

    eng.update(Chain::Bitcoin, NetworkSample{1'000'000, 50.0, 50.0});
    CHECK(!eng.get(Chain::Bitcoin, 1'000'000).stale);
    CHECK(!eng.get(Chain::Bitcoin, 1'300'000).stale);      // 5 min old, fine
    // An hour-old gas price looks authoritative and is not.
    CHECK(eng.get(Chain::Bitcoin, 4'600'000).stale);
    t::end();
}

static void test_route_choice() {
    t::begin("W: gates the rebalance route, not the trade");

    WState calm;      calm.W = 0.05;  calm.stale = false;
    WState congested; congested.W = 0.95; congested.stale = false;
    WState unknown;   unknown.stale = true;

    const Paise onchain = rs(500);      // withdrawal + network fee
    const Paise selling = rs(900);      // fees + GST + TDS carry

    // Calm chain: moving coin is cheaper, and it incurs no TDS because
    // moving your own asset between your own accounts is not a sale.
    RouteDecision d = choose_route(onchain, selling, calm, 0.9);
    CHECK(d.route == RebalanceRoute::OnChain);

    // Congested chain: the transfer strands inventory for hours, so selling
    // wins despite the withholding.
    d = choose_route(onchain, selling, congested, 0.9);
    CHECK(d.route == RebalanceRoute::SellAndRebuy);

    // Nothing urgent: do neither. Rebalancing costs money.
    d = choose_route(onchain, selling, calm, 0.05);
    CHECK(d.route == RebalanceRoute::Defer);

    // No trustworthy W: do not gamble on a transfer of unknown duration.
    d = choose_route(onchain, selling, unknown, 0.5);
    CHECK(d.route == RebalanceRoute::Defer);
    d = choose_route(onchain, selling, unknown, 0.95);
    CHECK(d.route == RebalanceRoute::SellAndRebuy);
    t::end();
}

// ------------------------------------------------------------- SPSC ring

static void test_ring_basics() {
    t::begin("ring: fifo, wraparound, full detection");

    SpscRing<int> r(8);
    CHECK(r.empty());
    int v = 0;
    CHECK(!r.pop(v));

    for (int i = 0; i < 5; ++i) CHECK(r.push(i));
    CHECK_EQ(r.size(), std::size_t{5});
    for (int i = 0; i < 5; ++i) { CHECK(r.pop(v)); CHECK_EQ(v, i); }
    CHECK(r.empty());

    // Capacity is one less than the buffer: full is head+1 == tail.
    std::size_t pushed = 0;
    while (r.push(1)) ++pushed;
    CHECK_EQ(pushed, r.capacity());
    CHECK_MSG(r.push_failures() > 0,
              "a full ring must report backpressure, not swallow it");
    t::end();
}

static void test_ring_threaded() {
    t::begin("ring: one producer, one consumer, no loss");

    constexpr int kN = 500'000;
    SpscRing<std::uint64_t> r(1 << 12);

    std::uint64_t received = 0;
    bool ordered = true;

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kN; ) {
            if (r.push(i)) ++i;          // retry on full; never drop
        }
    });

    std::uint64_t expect = 0, got = 0;
    while (received < kN) {
        if (r.pop(got)) {
            if (got != expect) ordered = false;
            ++expect;
            ++received;
        }
    }
    producer.join();

    CHECK_EQ(received, static_cast<std::uint64_t>(kN));
    CHECK_MSG(ordered, "events arrived out of order — ordering is not optional");
    // The producer here RETRIES on full, so backpressure costs nothing but a
    // spin. push_failures() counts full-ring encounters, not lost data — the
    // distinction matters because LiveSource does NOT retry (it must not stall
    // a socket read), so there the same counter does mean lost market events.
    CHECK_MSG(r.push_failures() > 0, "a small ring under load must hit backpressure");
    std::printf(" [%d events, %llu backpressure hits, none lost]",
                kN, (unsigned long long)r.push_failures());
    t::end();
}

int main() {
    std::printf("\nnetwork state test suite\n\n");
    test_w_normalization();
    test_w_per_chain_independent();
    test_w_staleness();
    test_route_choice();
    test_ring_basics();
    test_ring_threaded();
    return t::report();
}
