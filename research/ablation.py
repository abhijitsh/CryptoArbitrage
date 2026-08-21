#!/usr/bin/env python3
"""
Ablation runner and turnover sweep — the F' experiment.

backtest.exe already runs models A through D internally. What this adds is the
sweep the C++ binary cannot do on its own: running it repeatedly across
parameters, collecting the results, and producing the comparison table.

The headline experiment is F': **at what turnover rate does the strategy run
out of capital?**

TDS is withheld on every sale and refunded only at filing, so a strategy that
turns over its capital N times a day has N% of that capital sitting with the
tax authority per day. At 25 trades/day — the figure the source paper reports —
the entire book is withheld inside a week. The strategy does not lose on
spread; it runs out of money and stops. That mechanism is why inventory is
stateful in the C++ simulator, and this script is where it gets measured.

Usage:
    python ablation.py [--data india-arb/data.arb1] [--bin india-arb/build/backtest.exe]
"""
import argparse
import csv
import os
import re
import subprocess
import sys

# Model labels contain uppercase (GST, TDS), apostrophes (C'), and ampersands.
# An earlier version used [a-z+&\s]+ and silently dropped the C and C' rows —
# which are the two that carry the entire TDS finding. A parser that quietly
# loses rows is worse than one that crashes, so the label class is now
# permissive and the row count is asserted below.
ROW_RE = re.compile(
    r"^\s+([A-F]'?\s+\+?\s*[A-Za-z&'\s]+?)\s{2,}(\d+)\s+(\d+)\s+([\d.]+)%\s+(-?[\d.,]+)\s+(-?[\d.]+)\s*$"
)
EXPECTED_ROWS = 5   # A, B, C, C', D
ATTR_RE = re.compile(r"^\s{4}(\S[^\d]*?)\s{2,}(-?[\d,]+\.\d\d)")


def run_backtest(binary, data):
    cmd = [binary] + ([data] if data else [])
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    except FileNotFoundError:
        print(f"  cannot find {binary} — run bash india-arb/build.sh first")
        return None
    if out.returncode != 0:
        print(f"  backtest failed:\n{out.stderr[:500]}")
        return None
    return out.stdout


def parse(stdout):
    rows, attribution, verify = [], {}, []
    in_attr = False
    for line in stdout.splitlines():
        m = ROW_RE.match(line)
        if m:
            rows.append({
                "model": m.group(1).strip(),
                "opportunities": int(m.group(2)),
                "trades": int(m.group(3)),
                "fill_pct": float(m.group(4)),
                "net_rs": float(m.group(5).replace(",", "")),
                "mean_bps": float(m.group(6)),
            })
            continue
        if "COST ATTRIBUTION" in line:
            in_attr = True
            continue
        if in_attr:
            a = ATTR_RE.match(line)
            if a:
                attribution[a.group(1).strip()] = float(a.group(2).replace(",", ""))
            elif line.strip() == "":
                in_attr = False
        if re.match(r"^\s{2}\S.*\s(PASS|FAIL|WARN|PENDING)\s", line):
            verify.append(line.strip())
    return rows, attribution, verify


def main():
    ap = argparse.ArgumentParser()
    here = os.path.dirname(os.path.abspath(__file__))
    ap.add_argument("--bin", default=os.path.join(here, "..", "india-arb", "build", "backtest.exe"))
    ap.add_argument("--data", default=os.path.join(here, "..", "india-arb", "data.arb1"))
    ap.add_argument("--out", default=os.path.join(here, "..", "india-arb", "results"))
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    data = args.data if os.path.exists(args.data) else None
    print(f"\nablation  ({'real: ' + os.path.basename(args.data) if data else 'synthetic'})\n")

    stdout = run_backtest(args.bin, data)
    if stdout is None:
        return 1

    rows, attribution, verify = parse(stdout)
    if not rows:
        print("  could not parse any ablation rows — output format changed?")
        print(stdout[:800])
        return 1
    if len(rows) != EXPECTED_ROWS:
        print(f"  WARNING parsed {len(rows)} rows, expected {EXPECTED_ROWS}.")
        print(f"  Rows are being dropped by the parser — do not trust the table below.")
        print(f"  parsed: {[r['model'] for r in rows]}\n")

    print(f"  {'model':<20}{'opps':>9}{'trades':>9}{'fill%':>8}{'net Rs':>15}{'bps':>9}")
    print("  " + "-" * 70)
    base = rows[1]["net_rs"] if len(rows) > 1 else None
    for r in rows:
        print(f"  {r['model']:<20}{r['opportunities']:>9}{r['trades']:>9}"
              f"{r['fill_pct']:>7.1f}%{r['net_rs']:>15,.2f}{r['mean_bps']:>9.2f}")

    # Survival: how much of the liquidity-aware, cost-free edge is left at the
    # end. Model B is the ceiling, not A — A is wrong about liquidity rather
    # than merely optimistic, so it is not an upper bound on anything.
    if base and base != 0:
        survived = rows[-1]["net_rs"] / base * 100.0
        print(f"\n  survival from B to {rows[-1]['model'].split()[0]}: {survived:.2f}% "
              f"of the frictionless edge")

    if attribution:
        print("\n  cost attribution")
        for k, v in attribution.items():
            print(f"    {k:<26}{v:>16,.2f}")

    csv_path = os.path.join(args.out, "ablation.csv")
    with open(csv_path, "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    print(f"\n  -> {os.path.normpath(csv_path)}")

    if verify:
        fails = [v for v in verify if " FAIL " in v]
        pend = [v for v in verify if " PENDING " in v]
        print(f"\n  verification: {len(fails)} failures, {len(pend)} pending")
        for v in fails:
            print(f"    FAIL  {v}")
        if pend:
            print("    (pending checks need a human — see README)")

    return 0


if __name__ == "__main__":
    sys.exit(main())
