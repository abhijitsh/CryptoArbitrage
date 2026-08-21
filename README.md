# Cross-Exchange Cryptocurrency Arbitrage in Indian Markets

A C++20 research system measuring whether cross-exchange crypto arbitrage survives
India's cost structure — and in particular the 1% TDS withheld on every sale, which is
an order of magnitude larger than every other cost in the model.

Three venues, two instruments, six order books. C++ on the hot path, Python offline,
joined only by files.

```
                         MARKET DATA
                              │
          ┌───────────────────┼───────────────────┐
          │                   │                   │
      CoinDCX               WazirX              ZebPay
   socket.io WS          raw WebSocket            REST
   sequenced deltas      full snapshots        full snapshots
          │                   │                   │
          ▼                   ▼                   ▼
    Order Book #1       Order Book #2       Order Book #3
          │                   │                   │
          └─────────┬─────────┘                   │
                    ▼                             ▼
            ARBITRAGE ENGINE              market-data monitoring
            CoinDCX ↔ WazirX               / future research
                    │
                    ▼
             cost model → ablation → verification
```

**Start here:** [`india-arb/README.md`](india-arb/README.md) — architecture, measurements,
and an honest account of what is and is not established.

---

## Status

| | |
|---|---|
| Test suite | **214,263 assertions, 0 failures** |
| Warnings | clean at `-Wall -Wextra -Werror -Wshadow -Wconversion -Wsign-conversion` |
| Toolchain | MSYS2, GCC 16.2.0, C++20 |
| Live feeds | CoinDCX + WazirX over WebSocket, ZebPay over REST |
| Research result | **not established** — data collection ongoing |

The system is built and tested. The market question it exists to answer is not yet
answered, and the code says so: the backtester prints `NOT VERIFIED` and lists the
checks a human still has to close. Nothing here should be quoted as a finding.

---

## What is interesting about it

**The order book is tested against a second implementation of itself.** A deliberately
slow `std::map` book exists only to be the truth. The test drives 200,000 events through
both and asserts identical state after *every one* — including 5,993 re-snapshots and
4,044 injected sequence gaps. 194,117 assertions.

**A prediction was measured and disproved.** The design argued a flat array book would
beat a sorted vector outright. It didn't — they tie at p99. The array was kept for a
different reason than the one it was chosen for: it allocates nothing, so tail latency
is predictable. `std::map` was genuinely ruled out at 2.2× on updates, 5.3× on depth
queries.

**Everything is an integer.** Prices in paise, quantities scaled by 1e8. Replay is
bit-identical, which the ablation depends on — a floating-point difference would be
indistinguishable from a model difference.

**TDS is modelled as two numbers, not one.** `tds_withheld` is cash leaving today, which
caps how many more trades can be placed; `tds_carry` is the financing cost until refund,
which is the only part permanently lost. Conflating them gives an answer that is wildly
wrong in one direction or the other, and the gap between them is the research question.

**The backtester refuses to certify itself.** It runs what a program can check —
accounting identity, look-ahead guard, bootstrap CI, ablation monotonicity — and lists
what only a human can close as `PENDING`.

**Real data found bugs synthetic data could not.** Six so far, every one producing a
plausible wrong answer rather than a crash: a disabled staleness check that invented 740
trades from elapsed time alone; a sequence number that numbered the *message* rather than
the level, silently discarding all but the first level of every depth update; correctly
numbered empty updates being read as packet loss. See [`challenges.md`](challenges.md).

**Venue choice is enforced by the type system.** ZebPay is polled over REST while the
other two push, and a polled quote compared against a pushed one turns the sampling
interval into apparent edge — 701 of 714 candidate opportunities in one analysis had
ZebPay on the sell leg. So ZebPay is recorded and booked but marked `Monitor`; `scan()`
will not pair it, and a test asserts that.

---

## Measured, not assumed

Every venue capability here was probed live rather than read from documentation — which
was wrong for two of the three venues.

**Feed transport.** Replacing REST polling with WebSocket cut mean book staleness from
~2,576 ms to ~502 ms, a 5.1× improvement. Not the order of magnitude a push-on-change
model predicts, because CoinDCX batches depth updates to roughly one per second: the
socket removes the 2.5 s average wait for the next poll, it does not make the venue
publish faster. The larger gain is that `vs` increments by exactly one per message, so a
dropped message is a detectable fact.

**The cost floor.** The engine puts breakeven at **117.3 bps**. The best gross edge
observed across all six directed pairs was **+3.4 bps** — a factor of 34 short. Pinned as
a regression test.

**Apparent gap over time,** from public candles — a naive screen, model A only, no depth:

| Resolution | Span | Median gap | Above 117.3 bps |
|---|---|---|---|
| Hourly | 41.6 days | 83.0 bps | 26.3% (BTC) |
| Daily | 999 days | 75.7 bps | 26.4% |

Three independent screens agree within 1 bps. But candles are traded prices, not quotes —
these are upper bounds, and the live L2 analysis finds the executable answer far smaller.
**That difference is the finding the project is built to measure.**

---

## Layout

| Path | What |
|---|---|
| [`india-arb/`](india-arb/) | the C++ system — start with its README |
| `india-arb/src/feed/` | WebSocket transport, socket.io framing, venue adapters |
| `india-arb/src/book/` | the order book, and the oracle it is tested against |
| `india-arb/src/cost/` | fees, GST, TDS withheld vs carry |
| [`research/`](research/) | offline Python: cross-check, gap analysis, W(t) estimation |
| [`challenges.md`](challenges.md) | every problem hit and how it was resolved |
| `crypto_arbitrage_india_build_plan_v3.md` | the design, written before the build |

## Build and run

```sh
export PATH="/c/msys64/mingw64/bin:$PATH"   # not optional; see RUNBOOK
cd india-arb && bash build.sh                # builds and runs all four suites
```

Requires MSYS2 with GCC 13+, `libwebsockets`, `libcurl`, `nlohmann-json`.

Every command in order, with expected output: **[`RUNBOOK.md`](RUNBOOK.md)**.

---

## Honest limitations

- **The sample is small.** Continuous WebSocket recording began 2026-08-21. Any result
  before several weeks have accrued rests on thin evidence.
- **Latency figures are poll-cadence figures.** CoinDCX publishes ~1/s; no transport gets
  below that. The latency model in the backtester is a placeholder distribution, and the
  verification report flags it.
- **The analysis rests on one venue pair.** WazirX — post-hack, publishing BTC only every
  ~11.6 s — is the sole counterparty.
- **Models E, F and F′ are not built.** F′, the turnover sweep, is the intended headline:
  the maximum trade frequency that survives the TDS withholding cycle.
- **Findings reverse on window length.** A 45-minute sample said zero executable
  opportunities; 3.7 hours said 714. Neither is the answer. That instability is why the
  recorder runs.
