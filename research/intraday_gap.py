#!/usr/bin/env python3
"""
Intraday CoinDCX vs WazirX gap, from public OHLCV candles.

WHY THIS EXISTS, AND WHAT IT IS NOT
-----------------------------------
The order-book recorder produces the real evidence, but it accrues at
wall-clock speed. Candles are the one historical source both analysis venues
publish publicly, so this is the only way to say anything about a window longer
than the recording.

It is a NAIVE SCREEN — ablation model A and nothing more. Candles carry traded
prices, not an order book: there is no bid, no ask, no depth. So this measures
the *apparent* gap between two venues' trade prices and cannot say whether any
of it was executable. Models B onward (liquidity, VWAP, executable size) need
L2 depth and are impossible from this data by construction.

That distinction is the whole point of the project, so it is enforced here:
every number this script prints is labelled as an upper bound.

THE STALENESS TRAP
------------------
WazirX candles frequently repeat one price with zero volume for hours — the
same frozen post-hack book that produced 281 fictitious opportunities in the
live analysis and a 5,602 bps p90 in the daily screen. An hour in which a venue
did not trade is an hour in which its "price" is a memory, not a quote.
Comparing a live venue against a memory manufactures a gap out of nothing, so
those hours are dropped and counted.

Usage:
    python intraday_gap.py                 # 1h candles, ~41 days
    python intraday_gap.py --interval 1d   # daily, ~2.7 years
"""
import argparse
import json
import statistics
import sys
import time
import urllib.request

UA = {"User-Agent": "arb-research/0.1"}

# From the cost engine, pinned in test_cost.cpp: taker fees both legs, 18% GST
# on those fees, and TDS carry. A gap must clear this to be worth anything.
BREAKEVEN_BPS = 117.3


def get(url, tries=4):
    """Both venues rate-limit; back off rather than hammer them."""
    delay = 1.0
    for attempt in range(tries):
        try:
            req = urllib.request.Request(url, headers=UA)
            with urllib.request.urlopen(req, timeout=30) as r:
                return json.load(r)
        except Exception:
            if attempt == tries - 1:
                raise
            time.sleep(delay)
            delay *= 2
    return None


def coindcx(coin, interval, limit=1000):
    d = get(f"https://public.coindcx.com/market_data/candles"
            f"?pair=I-{coin}_INR&interval={interval}&limit={limit}")
    # time is ms; volume in base units
    return {int(c["time"]) // 1000: (float(c["close"]), float(c["volume"])) for c in d}


def wazirx(coin, interval, limit=1000):
    d = get(f"https://api.wazirx.com/sapi/v1/klines"
            f"?symbol={coin.lower()}inr&interval={interval}&limit={limit}")
    # [openTime(s), open, high, low, close, volume]
    return {int(c[0]): (float(c[4]), float(c[5])) for c in d}


def analyse(coin, interval):
    c = coindcx(coin, interval)
    time.sleep(2)                      # be polite between venues
    w = wazirx(coin, interval)

    common = sorted(set(c) & set(w))
    if not common:
        print(f"  {coin}: no overlapping candles")
        return

    rows, stale = [], 0
    for t in common:
        cc, cv = c[t]
        wc, wv = w[t]
        if cc <= 0 or wc <= 0:
            stale += 1
            continue
        # A venue that did not trade in this bucket has no price, only a
        # memory. Requiring BOTH to have traded is the whole guard.
        if cv <= 0 or wv <= 0:
            stale += 1
            continue
        mid = (cc + wc) / 2.0
        rows.append((t, abs(cc - wc) / mid * 1e4, cc, wc))

    span_h = (max(common) - min(common)) / 3600.0
    print(f"\n{'=' * 68}")
    print(f"  {coin}/INR — CoinDCX vs WazirX, {interval} candles")
    print(f"{'=' * 68}")
    print(f"  overlapping buckets : {len(common)}  ({span_h/24:.1f} days)")
    print(f"  dropped as stale    : {stale}  ({100.0*stale/len(common):.0f}%)"
          f"   — one or both venues did not trade")
    print(f"  usable              : {len(rows)}")

    if len(rows) < 10:
        print("\n  --> too few usable buckets to say anything")
        return

    gaps = sorted(r[1] for r in rows)
    def pct(p): return gaps[min(len(gaps) - 1, int(len(gaps) * p))]
    above = sum(1 for g in gaps if g > BREAKEVEN_BPS)

    print(f"\n  median gap          : {statistics.median(gaps):8.1f} bps")
    print(f"  p90                 : {pct(0.90):8.1f} bps")
    print(f"  p99                 : {pct(0.99):8.1f} bps")
    print(f"  max                 : {gaps[-1]:8.1f} bps")
    print(f"\n  breakeven needed    : {BREAKEVEN_BPS:8.1f} bps")
    print(f"  buckets above it    : {above} / {len(gaps)} ({100.0*above/len(gaps):.1f}%)")

    if above == 0:
        print("\n  --> the APPARENT gap never cleared the cost floor in this window")
    else:
        print(f"\n  --> {above} buckets show an apparent gap above breakeven.")
        print("      APPARENT is doing real work in that sentence: these are traded")
        print("      prices, not quotes. Without depth there is no way to know how")
        print("      much size any of them would have absorbed, and the live L2")
        print("      analysis found the executable answer was far smaller.")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--interval", default="1h",
                    help="1m, 5m, 15m, 30m, 1h, 2h, 4h, 1d (default 1h)")
    ap.add_argument("--coins", default="BTC,ETH")
    a = ap.parse_args()

    print("  NAIVE SCREEN (ablation model A) — traded prices, no order book.")
    print("  Every figure below is an UPPER BOUND on what was executable.")

    for coin in a.coins.split(","):
        try:
            analyse(coin.strip().upper(), a.interval)
        except Exception as e:
            print(f"  {coin}: failed — {type(e).__name__}: {e}", file=sys.stderr)
        time.sleep(2)


if __name__ == "__main__":
    main()
