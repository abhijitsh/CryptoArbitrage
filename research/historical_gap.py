#!/usr/bin/env python3
"""
Three-year historical cross-venue gap check — needs NO recorded data.

Free daily candles exist for CoinDCX (back to 2023-11) and WazirX. They cannot
support depth, slippage, latency or fill analysis, but they CAN answer the one
question that decides whether the rest of the project has anything to find:

    has the cross-venue gap ever plausibly reached the ~120 bps breakeven?

STALENESS FILTER — read this before trusting any number below.

The naive version of this script reported that 60.9% of days showed a gap above
breakeven, with a p90 of 5,602 bps. That was entirely false. WazirX was hacked
in July 2024 and suspended trading; its daily close then sat frozen at exactly
Rs 56,56,600 for over a year while CoinDCX moved from Rs 52L to Rs 99L. The
"arbitrage" was a dead quote on one side.

This is the project's own thesis biting in miniature: a price difference that
looks like free money and is actually an artifact. Any day where either venue
repeated the previous close exactly is therefore dropped.

Caveat that remains even after filtering: daily closes from two venues are not
simultaneous, so each observation carries timing error. Indicative, not a
measurement of a tradeable spread.
"""
import json
import time
import urllib.request
from datetime import datetime, timezone

UA = {"User-Agent": "arb-research/0.1"}
BREAKEVEN_BPS = 117.3   # from the cost engine; see test_cost.cpp


def get(url, retries=3):
    for i in range(retries):
        try:
            return json.load(urllib.request.urlopen(
                urllib.request.Request(url, headers=UA), timeout=30))
        except Exception:
            if i == retries - 1:
                raise
            time.sleep(3 * (i + 1))
    return None


def coindcx_daily(coin):
    d = get(f"https://public.coindcx.com/market_data/candles"
            f"?pair=I-{coin}_INR&interval=1d&limit=1000")
    return {datetime.fromtimestamp(c["time"] / 1000, timezone.utc).strftime("%Y-%m-%d"):
            float(c["close"]) for c in d}


def wazirx_daily(coin):
    d = get(f"https://api.wazirx.com/sapi/v1/klines"
            f"?symbol={coin.lower()}inr&interval=1d&limit=1000")
    return {datetime.fromtimestamp(k[0], timezone.utc).strftime("%Y-%m-%d"): float(k[4])
            for k in d}


def stale_days(series):
    """Days where the close exactly repeats the previous day: a frozen quote."""
    days = sorted(series)
    out = set()
    for prev, cur in zip(days, days[1:]):
        if series[cur] == series[prev]:
            out.add(cur)
    return out


def pct(vals, q):
    return vals[min(len(vals) - 1, int(q * len(vals)))] if vals else 0.0


for coin in ("BTC", "ETH"):
    print(f"\n{'='*68}\n  {coin}/INR — CoinDCX vs WazirX, daily closes\n{'='*68}")
    try:
        a, b = coindcx_daily(coin), wazirx_daily(coin)
    except Exception as e:
        print(f"  fetch failed: {type(e).__name__} {e}")
        continue

    common = sorted(set(a) & set(b))
    bad = stale_days(a) | stale_days(b)
    clean = [d for d in common if d not in bad]

    if not clean:
        print("  nothing survives the staleness filter")
        continue

    gaps = []
    for d in clean:
        mid = (a[d] + b[d]) / 2
        if mid > 0:
            gaps.append(abs(a[d] - b[d]) / mid * 10_000)
    gaps.sort()

    over = [g for g in gaps if g > BREAKEVEN_BPS]
    dropped = len(common) - len(clean)

    print(f"  overlapping days   : {len(common)}  ({common[0]} .. {common[-1]})")
    print(f"  dropped as stale   : {dropped}  ({100.0*dropped/len(common):.0f}%)")
    print(f"  usable days        : {len(clean)}")
    print()
    print(f"  median gap         : {pct(gaps, 0.50):8.1f} bps")
    print(f"  p90                : {pct(gaps, 0.90):8.1f} bps")
    print(f"  p99                : {pct(gaps, 0.99):8.1f} bps")
    print(f"  max                : {max(gaps):8.1f} bps")
    print()
    print(f"  breakeven needed   : {BREAKEVEN_BPS:8.1f} bps")
    print(f"  days above it      : {len(over)} / {len(gaps)} "
          f"({100.0*len(over)/len(gaps):.1f}%)")

    if not over:
        print("\n  --> never reached breakeven on any clean day in ~3 years")
    else:
        print(f"\n  --> exceeded breakeven on {len(over)} clean days "
              f"— needs intraday resolution to judge")
    time.sleep(2)   # be polite to the public endpoints
