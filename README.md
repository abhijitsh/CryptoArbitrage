# Cross-Exchange Cryptocurrency Arbitrage in Indian Markets

A C++20 research system measuring whether cross-exchange crypto arbitrage survives
India's cost structure — and in particular the 1% TDS withheld on every sale, which at
realistic exchange fees is not what decides the answer but is what caps turnover: it
withholds a median of 5.6x a viable trade's profit for nine months.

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
numbered empty updates being read as packet loss.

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

**The cost floor.** For the pair the engine actually trades, CoinDCX↔WazirX, breakeven
is **17.0 bps** — 10 bps of taker fees (5 a side, operator-supplied 2026-08-31), 1.8 bps of
GST on them, and 5.18 bps of TDS carry.
The widely quoted **117.3 bps** is a *CoinDCX→Zebpay* figure, and Zebpay is `Monitor`:
`scan()` refuses to pair it and a test asserts that. It is pinned as a regression test in
`test_cost.cpp`, which is legitimate as a fixture but is not this system's cost floor.

Note what dominates, and how much that moved. Fees and GST are 11.8 of those 17.0 bps and
TDS carry is 5.18 — so carry is now **31%** of the stack, against 6% under the old 50/20
placeholder. TDS is still not the largest per-trade cost, but at real fee levels it is no
longer a rounding error either. The fees remain operator-supplied rather than verified
against published tier tables, which is why the census sweeps them instead of resting on
one row.

**Apparent gap over time,** from public candles — a naive screen, model A only, no depth:

| Resolution | Span | Median gap | Above 17.0 bps |
|---|---|---|---|
| Hourly | 41.6 days | 83.0 bps | 26.3% (BTC) |
| Daily | 999 days | 75.7 bps | 26.4% |

Three independent screens agree within 1 bps. But candles are traded prices, not quotes —
these are upper bounds, and the live L2 analysis finds the executable answer far smaller.
**That difference is the finding the project is built to measure.**

---

## The result

Measured by `edge.exe` over the whole recorded corpus: 51 files, 1.96 M events, 3.92 M
scans, 46.8 h of event time, of which only **17.6 h** had a valid book on both tradeable
venues at once.

**At the configured schedule — 5 bps taker a side on CoinDCX and WazirX, plus 18% GST —
cross-exchange arbitrage clears its costs.** The cost floor is **16.98 bps** (10 bps of
fees, 1.8 of GST on them, 5.18 of TDS carry), and **12.8% of live scans clear it**.

| Taker fee / leg | Cost floor | Viable scans | Median notional | Median net | Withheld ÷ profit | Return on withheld |
|---|---:|---:|---:|---:|---:|---:|
| 0 bps (statutory only) | 5.2 bps | 16.00% | Rs 35,481 | Rs 17.78 | 4.5x | 30.3%/yr |
| **5 bps (configured)** | **17.0 bps** | **12.80%** | **Rs 14,125** | **Rs 11.22** | **5.6x** | **24.0%/yr** |
| 10 bps | 28.8 bps | 9.37% | Rs 4,467 | Rs 4.47 | 8.9x | 15.2%/yr |
| 20 bps | 52.4 bps | 1.86% | Rs 708 | Rs 0.22 | 11.2x | 12.1%/yr |
| 50 bps | 123.2 bps | 0.11% | Rs 22 | Rs 0.01 | 22.4x | 6.0%/yr |

Two artifact explanations were tested and neither holds. Viable scans sit at a median book
age of 3.45 s against 2.85 s for scans in general, so this is not stale data being read
against a fresher venue. And 79.5% of scans survive a filter requiring both touches to have
moved within five minutes, so it is not WazirX's dormant resting orders either.

**What TDS actually does.** Every sale withholds 1% of notional under s.194S, returned
around 270 days later. On the median viable trade that is Rs 141.25 held against Rs 11.22
of profit — a median per-trade ratio of **5.6x**. That capital earns an implied **24.0%/yr**
while outstanding, against the 7%/yr it is assumed to cost, so at this fee level **the trade
does fund its own withholding**. TDS caps how many positions can run concurrently; it no
longer decides whether the trade is worth doing.

Note how much the fee schedule moves this. At the old 50/20 placeholder the floor was 87.8
bps and essentially nothing survived; at 5/5 it is 17.0 bps and an eighth of all scans do.
The sweep exists because that sensitivity is the honest way to report a result that depends
on a number the venues can change without notice.

Full output: [`india-arb/results/edge_census.txt`](india-arb/results/edge_census.txt).
Robustness re-run on the most recent three days:
[`edge_census_recent.txt`](india-arb/results/edge_census_recent.txt) — same shape, larger
trades (median Rs 56,234 notional at Rs 35.48 net).

**What this still does not establish.** Rs 11.22 a trade is a real edge and a tiny one;
whether it is a business depends on turnover this sample cannot measure, with only 17.6 h of
two-sided market in it. The latency model is a placeholder distribution rather than measured
T1..T7, so model D is untested. Section 115BBH — 30% flat on gains with **no loss set-off** —
is declared in `cost/config.hpp` and read by nothing, so it is in none of these numbers; with
no set-off, a failed leg cannot be netted against a winning trade, and that asymmetry is
exactly what an untested execution model hides. `backtest.exe` still prints `NOT VERIFIED`,
correctly.

---

## Layout

| Path | What |
|---|---|
| [`india-arb/`](india-arb/) | the C++ system — start with its README |
| `india-arb/src/feed/` | WebSocket transport, socket.io framing, venue adapters |
| `india-arb/src/book/` | the order book, and the oracle it is tested against |
| `india-arb/src/cost/` | fees, GST, TDS withheld vs carry |
| [`research/`](research/) | offline Python: cross-check, gap analysis, W(t) estimation |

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
