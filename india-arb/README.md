# india-arb

Low-latency cross-exchange cryptocurrency arbitrage research for Indian markets.

Three venues (CoinDCX, Zebpay, WazirX), two instruments (BTC/INR, ETH/INR), six order books,
roughly 10 KB of market state. C++20 on the hot path, Python offline, joined only by files.

---

## Build

```sh
bash build.sh
```

**The PATH line inside `build.sh` is not optional.** `g++` loads its runtime DLLs from
`C:\msys64\mingw64\bin`; without that directory on PATH the compiler exits 1 with *no output
whatsoever*, which looks exactly like a mysterious compiler bug and is not one. If
`g++ --version` reports 6.3.0, the old 32-bit MinGW at `C:\MinGW\bin` is shadowing the real one.

Toolchain: MSYS2, GCC 16.2.0 (`x86_64-w64-mingw32`), C++20.
Warnings: `-Wall -Wextra -Werror -Wshadow -Wconversion -Wsign-conversion`, clean.

## Run

```sh
./build/test_book.exe      # core types, order book, differential oracle
./build/test_replay.exe    # events, record/replay, determinism
./build/test_cost.exe      # cost engine, TDS, executable spread, sizing
./build/test_network.exe   # W(t) per chain, SPSC ring
./build/bench_book.exe     # order-book structure benchmark
./build/backtest.exe       # full ablation on synthetic data
./build/backtest.exe f.arb1   #   ... or on a recorded event log

./build/record.exe out.arb1 [seconds]   # live WebSocket recorder, writes .arb1
./build/bookhealth.exe f.arb1           # was the feed usable, or was the market quiet?
./build/ingest.exe                      # convert legacy .jsonl -> .arb1
```

`build.sh` builds and runs all four suites. Last full run 2026-08-21: **ALL SUITES PASS**
(194,108 + 20,039 + 56 + 47 checks, 0 failures).

---

## What is built

| Component | State | Notes |
|---|---|---|
| Toolchain and build | **done** | MSYS2 + GCC 16.2 + CMake + Ninja |
| Core types and order book | **done** | 194,108 checks pass |
| Order-book structure benchmark | **done** | `results/bench_book.txt` |
| Events, synthetic feed, replay | **done** | determinism verified over 60,000 events |
| Live feed — CoinDCX | **done** | socket.io WebSocket, sequenced deltas |
| Cost engine and executable spread | **done** | includes TDS, GST, carry |
| Live feed — WazirX | **done** | raw WebSocket, full snapshots |
| Live feed — Zebpay | **done, monitoring only** | REST poll; excluded from arbitrage by design |
| Network state W(t) and collectors | **done** | 47 checks pass; alpha not yet fitted from data |
| Execution simulator and backtester | **done** | anti-look-ahead, verification report |
| Paper trading | **not written** | |

**The live feed is WebSocket.** `record.exe` holds one socket per venue on its own
thread, parses into `MarketEvent`, and writes the binary log directly. The two venues differ
in kind, and both shapes were read off the live wire rather than off a documentation page:

| Venue | Transport | Feed | Sequenced | Role |
|---|---|---|---|---|
| CoinDCX | socket.io v4, `stream.coindcx.com` | incremental deltas, ~1.0 s | **yes** — `vs`, +1/message | **analysis** |
| WazirX | raw WS, `stream.wazirx.com/stream` | snapshots, 17 levels | no | **analysis** |
| Zebpay | REST poll, `zebapi.com` | snapshots, 15 levels | no | **monitor only** |

### Why Zebpay is booked but never traded

All three venues are recorded and all six books are built. Only CoinDCX and WazirX
enter an arbitrage pair.

The reason is not that Zebpay's data is bad — it is that a polled quote and a pushed
quote are different kinds of object. **When a pushed feed is silent, the book did not
change. When a poller is silent, nobody looked.** Comparing one against the other turns
the 5 s sampling interval into apparent edge: CoinDCX moves, Zebpay's quote has not been
re-fetched yet, and the stale gap reads as an arbitrage that never existed. It is the
same failure as the disabled staleness check that once invented 740 trades, wearing a
different hat.

This is not hypothetical. Of the 714 positive-net events found in the 3.7 h REST-era
cross-check, **701 had Zebpay on the sell leg** — so the venue with the slowest feed was
deciding 98% of the result.

The exclusion is structural, not a convention: `VenueRole` in `core/ids.hpp` marks Zebpay
`Monitor`, `scan()` skips non-tradeable venues, and `test_cost.cpp` asserts both that no
opportunity ever names Zebpay and that its book is still being built. Promoting it later
means changing `role_of()` and nothing else.

**What this costs.** Directed pairs fall from twelve to four. The analysis rests on a
single venue pair, and WazirX — post-hack, and pushing BTC only every ~11.6 s — is the
sole counterparty. Any "no arbitrage survives" conclusion therefore rests on thin
evidence and must be reported as such.

**One REST call survives, and it has to.** CoinDCX's socket carries no snapshot — four channel
spellings were probed and only `depth-update` ever fires — and a book cannot be built from
deltas alone, because a level that never changes while you are connected is a level you never
hear about. So each book is seeded once per connect and once per gap: buffer deltas, fetch the
REST snapshot, discard the deltas it already contains, apply the rest, go live. Steady state is
pure WebSocket.

The boundary is a same-clock comparison, not an ID: CoinDCX's REST snapshot has no sequence
number, only a `timestamp`, and that timestamp and the deltas' `ts` are both stamped by CoinDCX.
Comparing those two is legitimate in a way that comparing either against our clock is not — ours
is 2.2 s off.

**Zebpay is not on WebSocket, and not for want of trying.** Its documented endpoint
`socket.zebapi.com/api/v1/websocket/public` accepts a connection and then rejects all 32
subscribe grammars tried with `{"response":"Invalid Request"}`. Its own published reference
client points at `ws-feed.zebpay.com`, which no longer resolves. Bitbns was evaluated as a
replacement and is worse: it requires an API key for public market data (`{"error":"invalid api
key","code":401}` on both the ticker and the order book), which breaks the no-authentication
property the rest of this project depends on. Zebpay stays out until the grammar is known.

`../recorder_stopgap.py` is the retired REST poller. It has no sequence numbers and a 5 s
floor, but it ran from day one and every recording before 2026-08-21 came from it, so it stays
in the tree as the provenance of that data.

---

## Status as of 2026-08-21

Honest accounting, because the numbers below are easy to over-read.

**The feed moved from REST polling to WebSocket.** Measured, not assumed:

| | REST poller | WebSocket | |
|---|---:|---:|---|
| Update interval | 5,000 ms fixed | 1,005 ms (CoinDCX p50) | venue's own publish rate |
| Transport delay | 76 ms round trip | ~38 ms, one leg | p50, measured |
| **Mean book staleness** | **~2,576 ms** | **~502 ms** | **5.1x better** |
| Sequence numbers | none | `vs`, +1 per message | gap detection is now real |

The gain is 5x, not the 65x a push-on-change model would predict, and the reason is worth
stating: **CoinDCX batches depth updates to roughly one per second.** The socket removes our
2.5 s average wait for the next poll; it does not make the venue publish faster. Sub-second
resolution is not available from this venue at any transport.

What WebSocket buys beyond latency is arguably worth more. Every change inside the window is
delivered rather than sampled, and `vs` makes a dropped message a detectable fact — so the
sequence-gap and resync machinery the order book was built around, and which a poller could
never exercise, is finally live code.

**Three bugs surfaced the moment a real delta feed replaced the poller**, each silent:

1. **Per-message sequence numbers.** `vs` numbers the *message*, not the level, and a message
   carries every level it changed. `apply_delta` rejected `seq <= seq_` as a duplicate, so it
   kept the first level of each update and silently discarded the rest.
2. **Empty updates read as packet loss.** CoinDCX sends correctly-numbered updates with no
   changed levels. Emitting nothing for them made the next message look like `seq+2`, which
   invalidated the book, forced a re-seed, and repeated forever.
3. **The seeded book had no sequence to continue from.** The REST snapshot carries none, and
   the seed usually completes before any delta is buffered, leaving `seq_` at 0 — so the first
   real delta (`seq` ~61,417,440) read as a 61-million-message gap. A book seeded without a
   sequence now adopts the first one it sees.

Verified on a 90 s live capture: all four books **100% usable, zero gaps**, and both venues
holding live touches. `bookhealth.exe` exists to make that check one command, because "the
backtest found nothing" has two very different causes and guessing between them is expensive.

**Recording is stopped.** Last write to `../data/raw/` was 2026-08-20 19:05 IST. Nothing is
polling now.

**The sample is 3.7 hours per book, not two days.** 2,595 snapshots per venue/instrument at a
5.1s median cadence, but split across three fragments by two outages — 38 minutes on 08-19
and **3 hours 58 minutes** on 08-20:

```
  08-19 19:26Z .. 23:05Z   2.98h covered   (2,090 snapshots)
  08-20 05:33Z .. 13:35Z   0.72h covered   (  505 snapshots, one 237-min hole)
  ------------------------------------------------------------
  3.70h covered per book, 6 books
```

**Published results are older than the data.** Everything in `results/` was generated
2026-08-20 01:46-02:01 from a 45-minute slice (3,364 snapshots), and `data.arb1` dates from
01:42. Roughly 5x more book data and six trade-tape files have been recorded since and have
never been ingested or re-run. The "no executable arbitrage in this sample" conclusion
currently rests on 45 minutes of one evening.

**The ablation stops at D.** `backtest.cpp` implements A, B, C, C', D. Models **E (W(t))**,
**F (inventory)** and **F' (turnover sweep)** do not exist — and F' is the intended headline
result: maximum viable turnover under the withholding cycle. The W(t) engine is built and
tested but nothing wires it into the backtester, and alpha has not been fitted from collected
data (`../data/network_*.csv` holds 7 and 4 rows).

**The backtester reports NOT VERIFIED, by design.** 0 failures, 1 warning, 3 pending. The
warning is that the latency model is a placeholder distribution rather than one measured from
live T1..T7. Pending are paper-trade agreement, hand recomputation of ten trades from raw
books, and independent reimplementation — that last one is arguably already satisfied, since
`research/crosscheck.py` ran and agreed within 2.5% on count and 1.5% on PnL, but the check is
still marked PENDING in code.

Nothing here should be quoted as a finding yet. What the project can currently defend is the
machinery and the method, not the market conclusion.

---

## Design decisions worth knowing before reading the code

**Everything is an integer.** Prices are paise, quantities are scaled by 1e8. Exact equality
when matching a level for deletion, exact accumulation in VWAP with a single division at the
end, and bit-identical replay — which the ablation depends on, since a floating-point
difference would be indistinguishable from a model difference.

**Identity is compile-time.** `Venue` and `Instr` are enums; a book is `venue * 2 + instr`.
No strings, no hashing, no graph. Three venues and two instruments give six directed pairwise
legs and no cycles to find.

**The fork between live and backtest is at `IEventSource`, not at the strategy.** One order
book, one spread calculation, one cost engine, one sizing routine. The backtest is the live
system fed from a file, so it cannot drift from what would actually run.

**`book_map.hpp` is slow on purpose and never ships.** It exists so `test_book.cpp` can assert
that the fast array book holds identical state after every one of 200,000 events, including
5,993 re-snapshots and 4,044 injected sequence gaps.

**The array book was chosen for determinism, not speed.** The benchmark found it statistically
tied with a sorted vector — I expected it to win outright, and I was half wrong. It allocates
nothing, which matters for tail latency and reproducibility.
`std::map` is genuinely ruled out: 2.2x slower on updates, 5.3x on depth queries.

**TDS is modelled as two separate numbers.** `tds_withheld` is cash leaving today, which
constrains how many more trades you can place. `tds_carry` is the financing cost of that money
until refund, which is the only part permanently lost. Conflating them gives either a wildly
pessimistic or a wildly optimistic answer, and the gap between them is the research finding.

**The backtester never calls its own results verified.** `metrics/verify.hpp` runs what can be
automated — accounting identity, look-ahead guard, bootstrap CI, ablation monotonicity,
frictionless ceiling — and lists what cannot (paper-trade agreement, hand recomputation,
independent reimplementation) as PENDING. Status stays NOT VERIFIED until a human closes those.

---

## Measured, not assumed

All three venues serve full L2 depth over public endpoints with **no authentication**
(probed 2026-08-19). API keys are needed only for order placement, which is out of scope.

First live cross-venue measurement, BTC/INR:

| Venue | Levels | Internal spread |
|---|---:|---:|
| CoinDCX | 50 | 4.9 bps |
| Zebpay | 15 | 77.0 bps |
| WazirX | 20 | 150.6 bps |

Best gross edge across all six directed pairs: **+3.4 bps**. Running that through the cost
engine gives a **breakeven of 117.3 bps** and a **net of −113.9 bps**. That case is pinned as
a regression test in `test_cost.cpp`.

**Read that number carefully.** Its fixture is `CoinDCX -> Zebpay`, and 117.3 bps decomposed
as CoinDCX 50 + Zebpay 45 taker, +18% GST, +5.2 bps TDS carry — all placeholder fees. Zebpay
is `Monitor`: `scan()` will not pair it. With the operator-supplied schedule of 5 bps a side
on the two analysed venues, the pair this system actually trades has a floor of **17.0 bps**,
and that fixture now prints 64.2. The regression test is a valid fixture and was never a
valid headline.

It is also a single observation from one minute on 2026-08-19. The corpus-wide answer is in
`results/edge_census.txt`, produced by `edge.exe`, and it is a different and more interesting
result: the edge is real, and far too small to carry the TDS withholding.

Numbers produced by `backtest.exe` on synthetic data use a deliberately mispriced fixture so
that trades occur and the downstream code is exercised. They say nothing about the real market.

---

## First result on real recorded data

*Superseded in coverage but not yet re-run — see Status above. The data behind this section
is 45 minutes of the 3.7 hours now on disk.*

45 minutes of live L2 from all three venues (3,364 snapshots), converted with `ingest.exe`,
run through both the C++ backtester and an independent Python reimplementation.

**The two implementations agree**: C++ found 274 opportunities netting Rs 53.54, Python found
281 netting Rs 52.72 — within 2.5% on count and 1.5% on PnL. That cross-check is the strongest
correctness evidence in the project so far.

**But every one of those "opportunities" was fictitious**, and finding out why produced the
more useful result. All 281 were the pair `wazirx -> zebpay` on ETH. WazirX's ETH ask showed
**4 distinct prices across 561 polls** and sat at exactly Rs 2,05,000.00 — a round number —
for the entire window. Zebpay's bid showed 164. That is a dormant resting order on a
post-hack exchange, not a market. If it were genuinely executable 60-100 bps inside another
venue's bid, it would have been lifted in seconds; it sat untouched for 45 minutes, and the
scan re-counted it once per poll.

With a liveness filter applied (touch must move on at least 5% of polls):

```
  venue/instr             polls  bid uniq  ask uniq   verdict
  coindcx BTC_INR           559       230        34   live
  coindcx ETH_INR           561       303        50   live
  wazirx  BTC_INR           561        40        19   DORMANT
  wazirx  ETH_INR           561        73         4   DORMANT
  zebpay  BTC_INR           561       158        28   DORMANT
  zebpay  ETH_INR           561       164        33   live

  0 with positive NET edge after all costs
  --> no executable arbitrage in this sample
```

Caveat on that threshold: 5% is a judgment call, and `zebpay BTC_INR` fails it at exactly
5.0%. The unambiguous case is WazirX ETH at 0.7%. The zero result should be re-tested as more
data accumulates and the threshold justified from the distribution rather than asserted.

Three bugs in the harness were found by running on real data rather than synthetic, each of
the exact class this project exists to catch:

1. **Staleness check disabled.** `scan()` was passed `now = 0`, so a book recorded forty
   minutes earlier could be compared against a fresh one, manufacturing a gap from elapsed
   time alone. 740 fictitious trades before the fix.
2. **Ablation monotonicity mis-specified.** Model A is not "B with a cost removed" — it is
   wrong about liquidity, and on thin real books it performs far *worse* than B. The check now
   starts at B; the naive baseline is exempt and documented as such.
3. **Frictionless ceiling taken from the wrong row.** A is not an upper bound because it is
   wrong rather than merely optimistic. The ceiling is now model B.

Same story at daily resolution in `results/historical_gap.txt`: the naive three-year screen
reported a p90 gap of 5,602 bps and 60.9% of days above breakeven. That was WazirX's frozen
post-hack close sitting at Rs 56,56,600 for over a year while CoinDCX doubled. After filtering
stale days (48% of the sample), the median gap is 76 bps against a 117 bps breakeven.
