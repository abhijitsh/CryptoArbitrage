#!/usr/bin/env python3
"""
Did anyone ACTUALLY trade at cross-venue profitable prices?

This is the question the order books cannot answer and the trade tape can.

Every apparent opportunity so far has been an offer sitting on one side of the
book. An offer is a claim; it may be dormant, may be withdrawn the instant you
try to lift it, may belong to an exchange that is not really operating. A
TRADE is proof that two parties actually transacted at that price.

So: for each executed trade on venue A, was the contemporaneous best bid on
venue B far enough above it to cover the ~117 bps breakeven? If the answer is
"frequently", the opportunity is real and the books were telling the truth. If
the answer is "never", then the book-derived edges were offers nobody was
taking — which is the outcome the liveness analysis already implies.

Usage:
    python did_it_trade.py [data_dir]
"""
import glob
import json
import os
import sys
from bisect import bisect_left
from collections import defaultdict

BREAKEVEN_BPS = 117.3      # from the cost engine, test_cost.cpp
MATCH_WINDOW_MS = 10_000   # a book snapshot must be within 10 s of the trade


def load_books(raw_dir):
    """(venue, instr) -> sorted [(ts_ms, best_bid, best_ask)]"""
    books = defaultdict(list)
    for f in glob.glob(os.path.join(raw_dir, "*.jsonl")):
        if "_trades_" in os.path.basename(f):
            continue
        for line in open(f):
            line = line.strip()
            if not line:
                continue
            r = json.loads(line)
            if not r.get("bids") or not r.get("asks"):
                continue
            books[(r["venue"], r["instr"])].append(
                (r["ts_ms"], r["bids"][0][0], r["asks"][0][0]))
    for k in books:
        books[k].sort()
    return books


def load_trades(raw_dir):
    """(venue, instr) -> [{ts_ms, price, qty, side}]"""
    trades = defaultdict(list)
    for f in glob.glob(os.path.join(raw_dir, "*_trades_*.jsonl")):
        for line in open(f):
            line = line.strip()
            if not line:
                continue
            t = json.loads(line)
            if t.get("ts_ms", 0) <= 0:
                continue
            trades[(t["venue"], t["instr"])].append(t)
    for k in trades:
        trades[k].sort(key=lambda x: x["ts_ms"])
    return trades


def book_at(rows, ts):
    """Nearest book snapshot to ts, or None if none is close enough."""
    if not rows:
        return None
    i = bisect_left(rows, (ts,))
    best = None
    for j in (i - 1, i):
        if 0 <= j < len(rows):
            d = abs(rows[j][0] - ts)
            if d <= MATCH_WINDOW_MS and (best is None or d < best[0]):
                best = (d, rows[j])
    return best[1] if best else None


def main(raw_dir):
    books = load_books(raw_dir)
    trades = load_trades(raw_dir)

    n_trades = sum(len(v) for v in trades.values())
    print(f"\n  {n_trades} executed trades, {sum(len(v) for v in books.values())} book snapshots")
    if n_trades == 0:
        print("  no trade tape recorded yet — the recorder writes *_trades_* files\n")
        return 0

    print(f"\n  {'executed on':<22}{'trades':>8}{'matched':>9}"
          f"{'best sell venue':>18}{'>breakeven':>12}")
    print("  " + "-" * 72)

    grand_hits = 0
    grand_matched = 0
    detail = []

    for (venue, instr), rows in sorted(trades.items()):
        others = [v for (v, i) in books if i == instr and v != venue]
        matched = 0
        hits = 0
        best_pair = ""
        per_pair = defaultdict(int)
        edges = []

        for t in rows:
            b_here = book_at(books.get((venue, instr), []), t["ts_ms"])
            if b_here is None:
                continue
            matched += 1
            # We BOUGHT at this executed price. Could we have sold it on
            # another venue's bid, right then, for more than breakeven?
            for ov in others:
                ob = book_at(books.get((ov, instr), []), t["ts_ms"])
                if ob is None:
                    continue
                edge_bps = (ob[1] - t["price"]) / t["price"] * 10_000
                if edge_bps > BREAKEVEN_BPS:
                    hits += 1
                    per_pair[ov] += 1
                    edges.append(edge_bps)
                    break

        if per_pair:
            best_pair = max(per_pair, key=per_pair.get)
        grand_hits += hits
        grand_matched += matched
        pct = (100.0 * hits / matched) if matched else 0.0
        print(f"  {venue + ' ' + instr:<22}{len(rows):>8}{matched:>9}"
              f"{best_pair or '-':>18}{hits:>7} ({pct:.1f}%)")
        if edges:
            edges.sort()
            detail.append((venue, instr, best_pair, len(edges),
                           edges[len(edges) // 2], edges[-1]))

    pct = (100.0 * grand_hits / grand_matched) if grand_matched else 0.0
    print(f"\n  {grand_hits} of {grand_matched} executed trades ({pct:.2f}%) could have been")
    print(f"  resold on another venue above the {BREAKEVEN_BPS:.0f} bps breakeven.")

    if detail:
        print(f"\n  {'venue':<12}{'instr':<10}{'vs':<12}{'n':>6}{'med bps':>10}{'max bps':>10}")
        print("  " + "-" * 60)
        for v, i, p, n, med, mx in detail:
            print(f"  {v:<12}{i:<10}{p:<12}{n:>6}{med:>10.1f}{mx:>10.1f}")
        print("\n  --> executed prices DID sit outside another venue's bid.")
        print("      Next question is whether that bid had size, and whether it")
        print("      would still be there after execution latency.")
    else:
        print("\n  --> no executed trade was resellable above breakeven anywhere.")
        print("      The book-derived edges were offers nobody was taking.")
    return 0


if __name__ == "__main__":
    d = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "data", "raw")
    sys.exit(main(d))
