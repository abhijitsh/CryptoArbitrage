# Runbook

Every command in order, with what to expect. Run from the repo root unless noted.

> **The PATH line is not optional.** `g++` loads its runtime DLLs from
> `C:\msys64\mingw64\bin`. Without that directory on PATH it exits 1 with *no output
> whatsoever*, which looks exactly like a mysterious compiler bug and is not one. If
> `g++ --version` reports 6.3.0, an old 32-bit MinGW is shadowing the real compiler.

```sh
export PATH="/c/msys64/mingw64/bin:$PATH"
```

---

## 1. Build and test

```sh
cd india-arb
bash build.sh
```

Builds four suites plus five apps and runs the suites. Takes about a minute.

```
order book test suite            PASS  194117 checks, 0 failures
record and replay test suite     PASS   20039 checks, 0 failures
cost engine test suite           PASS      60 checks, 0 failures
network state test suite         PASS      47 checks, 0 failures
ALL SUITES PASS
```

Individually, if you want to talk through one:

```sh
./build/test_book.exe      # differential oracle: 200k events vs a std::map book
./build/test_replay.exe    # determinism: 60k events, identical fingerprints
./build/test_cost.exe      # TDS withheld vs carry; venue roles
./build/test_network.exe   # W(t) per chain; SPSC ring under contention
```

## 2. Benchmark the order book

```sh
./build/bench_book.exe
```

Latency distributions p50–p99.9 for three structures. The interesting line is that
array and sorted vector tie — the design predicted the array would win outright.

## 3. Record live market data

```sh
bash supervise.sh 3600          # hourly files, restarts on crash, single instance
```

Writes `data/ws/ws_<UTC>.arb1` and logs to `data/ws/supervisor.log`. Leave it running.

For a short one-off capture instead:

```sh
./build/record.exe out.arb1 60  # 60 seconds, then exits cleanly
```

Check on it:

```sh
tail -f ../data/ws/supervisor.log
```

Stop it:

```sh
taskkill //F //IM record.exe                    # current run; supervisor restarts it
kill $(cat ../data/ws/supervisor.lock)          # stop supervision entirely
```

## 4. Was the feed healthy, or was the market quiet?

```sh
./build/bookhealth.exe "$(ls -t ../data/ws/*.arb1 | head -1)"
```

Answers the question that "the backtest found nothing" cannot. `usable` is the share of
events after which the book was in a valid state — a low figure means the feed is being
rejected, not that the market was calm.

```
  feed era: websocket
  book                 events   snap   delta   gaps  usable  final state
  coindcx BTC_INR        9382     14    9368      0  100.0%  ok
  wazirx  BTC_INR          94     94       0      0  100.0%  ok
```

## 4b. The edge census — what was actually on offer

```sh
./build/edge.exe ../data/ws/*.arb1        # the whole corpus at once
```

Answers the question the backtester cannot. A backtest that finds zero trades reports
zero of everything, which does not distinguish "one basis point short" from "two orders
of magnitude short". This walks every scan across every file and reports the
distribution of gross edge, book availability per venue, and a sweep of the cost floor.

The sweep is the point. Venue taker fees in `cost/config.hpp` are placeholders, so a
single verdict computed from them is not publishable. Sweeping reports the **fee level
at which arbitrage flips viable** instead — a result that survives the schedule
changing. The zero-fee row charges TDS and nothing else, and is a genuine lower bound.

## 5. Backtest and ablation

```sh
./build/backtest.exe "$(ls -t ../data/ws/*.arb1 | head -1)"    # on real recorded data
./build/backtest.exe                                            # on synthetic data
```

Prints the A→D ablation, full cost attribution including peak TDS withheld, and a
verification report ending in `STATUS: NOT VERIFIED`. That is intended: the program
runs what it can check automatically and lists what only a human can close.

## 6. Independent cross-check

```sh
cd ../research
python crosscheck.py
```

**Must be run from `research/`** — it defaults to `../data/raw` and prints
"no book data" from anywhere else. This is a separate Python reimplementation of the
whole pipeline; the two agreeing is the strongest correctness evidence in the project.

## 7. Historical gap, from public candles

```sh
python intraday_gap.py                  # 1h candles, ~41 days
python intraday_gap.py --interval 1d    # daily, ~2.7 years
python intraday_gap.py --interval 5m    # 5-minute, ~3.5 days
```

A naive screen — ablation model A only. Candles are traded prices, not quotes, so every
figure is an upper bound on what was executable. Fetches live, takes about a minute.

## 8. Other analysis

```sh
python historical_gap.py    # daily closes, three-year screen
python did_it_trade.py      # trade tape vs observed opportunities
python ablation.py          # parses backtest output into the ablation table
python estimate_w.py        # fits alpha for W(t) from collected network data
```

---

## Converting legacy REST recordings

The Python stopgap recorder wrote JSONL. To replay it through the C++ backtester:

```sh
cd india-arb
./build/ingest.exe out.arb1 ../data/raw/*_BTC_INR_*.jsonl ../data/raw/*_ETH_INR_*.jsonl
```

Do not use a bare `../data/raw/*.jsonl` glob — it sweeps in the `_trades_` files, which
have a different schema.

Files ingested this way are tagged `feed era: rest-poll`; live recordings are tagged
`websocket`. **Do not pool the two.** Under REST every venue was sampled on a 5 s timer,
so a book was ~2.6 s stale on average and a quote could sit unchanged simply because
nobody looked. Under WebSocket the analysed venues push, so silence means the book did
not change. Comparing across eras turns a sampling interval into apparent edge.

---

## A five-minute demo order

If you are showing this to someone:

1. `bash build.sh` — 214,263 assertions, clean at `-Werror`
2. `./build/test_book.exe` — the book is tested against a second implementation of itself
3. `./build/bench_book.exe` — the prediction that was measured and disproved
4. `./build/test_cost.exe` — TDS as two numbers, not one
5. `./build/bookhealth.exe <recent file>` — the feed is healthy
6. `./build/backtest.exe <same file>` — ablation, then `NOT VERIFIED`
7. `cd ../research && python crosscheck.py` — an independent implementation agrees
