#!/usr/bin/env python3
"""
Independent reimplementation of the strategy, in slow obvious Python.

Its only job is to disagree with the C++ engine if the C++ engine is wrong.
Two implementations written from the same spec, agreeing on trade count and
edge distribution, is far stronger evidence than one implementation passing
its own tests.

Reads the raw recorder JSONL directly — NOT the .arb1 file — so it also checks
the ingest step rather than trusting it.
"""
import glob
import json
import os
import sys
from collections import defaultdict

# Must match india-arb/src/cost/config.hpp
TAKER_BPS = {"coindcx": 50, "zebpay": 45, "wazirx": 20}
GST_BPS = 1800
TDS_BPS = 100
CARRY_ANNUAL_BPS = 700
REFUND_DAYS = 270

STALENESS_MS = 2000        # matches StrategyConfig::max_book_age_ns
LADDER = [0.0001, 0.0005, 0.001, 0.002, 0.005, 0.01, 0.02, 0.05, 0.1, 0.25, 0.5, 1.0]


def walk(levels, want):
    """Consume levels until `want` filled. Returns (qty, notional)."""
    qty = 0.0
    notional = 0.0
    for price, size in levels:
        if qty >= want:
            break
        take = min(size, want - qty)
        qty += take
        notional += price * take
    return qty, notional


def tds_carry(withheld):
    return withheld * CARRY_ANNUAL_BPS / 10_000 * REFUND_DAYS / 365


def evaluate(buy_venue, buy_asks, sell_venue, sell_bids, qty):
    bq, bn = walk(buy_asks, qty)
    sq, sn = walk(sell_bids, qty)
    q = min(bq, sq)
    if q <= 0:
        return None
    bq, bn = walk(buy_asks, q)
    sq, sn = walk(sell_bids, q)

    gross = sn - bn
    fee_b = bn * TAKER_BPS[buy_venue] / 10_000
    fee_s = sn * TAKER_BPS[sell_venue] / 10_000
    gst = (fee_b + fee_s) * GST_BPS / 10_000
    withheld = sn * TDS_BPS / 10_000
    carry = tds_carry(withheld)

    economic = fee_b + fee_s + gst + carry
    net = gross - economic
    return {
        "qty": q, "gross": gross, "net": net, "buy_notional": bn,
        "gross_bps": gross / bn * 10_000 if bn else 0.0,
        "net_bps": net / bn * 10_000 if bn else 0.0,
        "breakeven_bps": economic / bn * 10_000 if bn else 0.0,
    }


def liveness(snaps):
    """
    Fraction of distinct touch prices per (venue, instr).

    A quote that never moves is not a market. WazirX's ETH ask sat at exactly
    Rs 2,05,000.00 — a round number — for 45 minutes across 552 polls, showing
    4 distinct prices, while Zebpay's bid showed 161. Every "arbitrage" the
    naive scan found was against that dormant order.

    If it were genuinely executable 60-100 bps inside another venue's bid,
    someone would have lifted it within seconds. It sat untouched. Counting it
    once per poll manufactures hundreds of fictitious opportunities out of one
    stale resting order.

    This is the same failure as the frozen post-hack daily close in
    historical_gap.py, at a different timescale.
    """
    seen = defaultdict(lambda: {"bid": set(), "ask": set(), "n": 0})
    for r in snaps:
        k = (r["venue"], r["instr"])
        seen[k]["bid"].add(r["bids"][0][0])
        seen[k]["ask"].add(r["asks"][0][0])
        seen[k]["n"] += 1
    return {k: {"bid_uniq": len(v["bid"]), "ask_uniq": len(v["ask"]), "n": v["n"],
                "bid_ratio": len(v["bid"]) / v["n"], "ask_ratio": len(v["ask"]) / v["n"]}
            for k, v in seen.items()}


MIN_LIVENESS = 0.05   # touch must change on at least 5% of polls


def main(raw_dir):
    # Book files only. The recorder also writes *_trades_* files, which have a
    # different schema entirely — globbing everything and hoping is how you get
    # a KeyError three minutes into a run over 15,000 records.
    files = sorted(f for f in glob.glob(os.path.join(raw_dir, "*.jsonl"))
                   if "_trades_" not in os.path.basename(f))
    if not files:
        print(f"no book data in {raw_dir}")
        return 1

    # book[(venue, instr)] = (ts_ms, bids, asks), updated as we replay
    snaps = []
    for f in files:
        for line in open(f):
            line = line.strip()
            if not line:
                continue
            r = json.loads(line)
            snaps.append(r)
    snaps.sort(key=lambda r: r["ts_ms"])
    print(f"  {len(snaps)} snapshots from {len(files)} files\n")

    live = liveness(snaps)
    print(f"  {'venue/instr':<22}{'polls':>7}{'bid uniq':>10}{'ask uniq':>10}   verdict")
    print("  " + "-" * 62)
    dormant = set()
    for (v, i), s in sorted(live.items()):
        bad = s["bid_ratio"] < MIN_LIVENESS or s["ask_ratio"] < MIN_LIVENESS
        if bad:
            dormant.add((v, i))
        print(f"  {v + ' ' + i:<22}{s['n']:>7}{s['bid_uniq']:>10}{s['ask_uniq']:>10}"
              f"   {'DORMANT — excluded' if bad else 'live'}")
    if dormant:
        print(f"\n  excluding {len(dormant)} dormant book(s): a quote that never moves")
        print(f"  is a stale resting order, not a tradeable market.\n")

    books = {}
    results = []
    stale_rejects = 0
    considered = 0

    for r in snaps:
        books[(r["venue"], r["instr"])] = r
        instr = r["instr"]
        now = r["ts_ms"]

        venues = [v for v in TAKER_BPS
                  if (v, instr) in books and (v, instr) not in dormant]
        for a in venues:
            for b in venues:
                if a == b:
                    continue
                ba, sb = books[(a, instr)], books[(b, instr)]
                considered += 1
                if now - ba["ts_ms"] > STALENESS_MS or now - sb["ts_ms"] > STALENESS_MS:
                    stale_rejects += 1
                    continue
                best = None
                for q in LADDER:
                    e = evaluate(a, ba["asks"], b, sb["bids"], q)
                    if e and (best is None or e["net"] > best["net"]):
                        best = e
                if best and best["net"] > 0:
                    best["pair"] = f"{a}->{b}"
                    best["instr"] = instr
                    best["ts"] = now
                    results.append(best)

    print(f"  {considered} venue-pair evaluations, {stale_rejects} rejected as stale")
    print(f"  {len(results)} with positive NET edge after all costs\n")

    if not results:
        print("  --> no executable arbitrage in this sample")
        return 0

    by_pair = defaultdict(list)
    for r in results:
        by_pair[(r["instr"], r["pair"])].append(r)

    print(f"  {'instr':<9}{'pair':<20}{'n':>6}{'med gross':>11}{'med net':>10}{'med BE':>9}")
    print("  " + "-" * 66)
    for (instr, pair), rs in sorted(by_pair.items(), key=lambda kv: -len(kv[1])):
        g = sorted(x["gross_bps"] for x in rs)
        n = sorted(x["net_bps"] for x in rs)
        be = sorted(x["breakeven_bps"] for x in rs)
        mid = len(rs) // 2
        print(f"  {instr:<9}{pair:<20}{len(rs):>6}{g[mid]:>10.1f}{n[mid]:>10.1f}"
              f"{be[mid]:>9.1f}")

    tot = sum(r["net"] for r in results)
    print(f"\n  total net across all positive events: Rs {tot:,.2f}")
    print(f"  median trade size: {sorted(r['qty'] for r in results)[len(results)//2]:.6f} units")
    return 0


if __name__ == "__main__":
    d = sys.argv[1] if len(sys.argv) > 1 else "../data/raw"
    sys.exit(main(d))
