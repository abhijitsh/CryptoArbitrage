#!/usr/bin/env python3
"""
Fit the W(t) calibration: winsorized ranges, and alpha estimated from data.

The v2 plan says not to hardcode the W threshold. The same applies to the
weights, and "estimate alpha from data" is not a procedure until you say what
it is being fitted to. Here it is:

    alpha is chosen to maximize |corr(W, realized settlement delay)|.

That is, the best W is the one that best predicts how long a transfer actually
takes. Bootstrap gives a confidence interval on the estimate.

**If that interval spans most of [0,1], that is a result, not a failure.** It
means confirmation time and fee carry the same information, and W adds nothing
over either variable alone — which would be worth reporting, since the source
paper presents W as though the combination were obviously informative.

Until real settlement observations exist, this fits against the chain's own
confirmation time as a stand-in and says so loudly in the output. A
calibration marked `fitted: false` must not be used for published results.

Writes india-arb/config/w_calibration.json.

Usage:
    python estimate_w.py [data_dir]
"""
import json
import os
import sys

try:
    import numpy as np
except ImportError:
    print("needs numpy:  pip install numpy")
    sys.exit(1)


def load(path):
    if not os.path.exists(path):
        return None
    rows = []
    with open(path) as f:
        for i, line in enumerate(f):
            if i == 0 and not line[0].isdigit():
                continue
            parts = line.strip().split(",")
            if len(parts) != 3:
                continue
            try:
                rows.append((int(parts[0]), float(parts[1]), float(parts[2])))
            except ValueError:
                continue
    return np.array(rows) if rows else None


def winsorize(x, lo_q=1, hi_q=99):
    """
    Clip to the 1st and 99th percentiles BEFORE normalizing.

    Without this, a single gas spike sets the max so high that every ordinary
    observation compresses into the bottom few percent of [0,1] and W stops
    discriminating — leaving the W-bucket analysis with four empty buckets and
    one full one.
    """
    lo, hi = np.percentile(x, [lo_q, hi_q])
    return float(lo), float(hi)


def fit_alpha(t_norm, g_norm, target, n_boot=2000, seed=20260820):
    """Grid-search alpha in [0,1], then bootstrap for a confidence interval."""
    grid = np.linspace(0.0, 1.0, 101)

    def best_alpha(idx):
        best_a, best_c = 0.5, -1.0
        for a in grid:
            w = a * t_norm[idx] + (1.0 - a) * g_norm[idx]
            if np.std(w) < 1e-12 or np.std(target[idx]) < 1e-12:
                continue
            c = abs(float(np.corrcoef(w, target[idx])[0, 1]))
            if c > best_c:
                best_a, best_c = float(a), c
        return best_a, best_c

    n = len(t_norm)
    point, corr = best_alpha(np.arange(n))

    rng = np.random.default_rng(seed)
    boots = []
    for _ in range(n_boot):
        idx = rng.integers(0, n, n)
        a, _ = best_alpha(idx)
        boots.append(a)
    lo, hi = np.percentile(boots, [2.5, 97.5])
    return point, corr, float(lo), float(hi)


def main(data_dir):
    out = {}
    print("\nW(t) calibration\n")

    for chain, fname in (("bitcoin", "network_btc.csv"),
                         ("ethereum", "network_eth.csv")):
        path = os.path.join(data_dir, fname)
        rows = load(path)
        print(f"  {chain}")
        if rows is None or len(rows) < 20:
            have = 0 if rows is None else len(rows)
            print(f"    {have} samples — need at least 20. Run "
                  f"research/collectors/network_collector.py first.\n")
            out[chain] = {"fitted": False, "samples": have,
                          "t_min": 0.0, "t_max": 1.0,
                          "g_min": 0.0, "g_max": 1.0,
                          "alpha": 0.5, "beta": 0.5,
                          "alpha_ci_lo": 0.0, "alpha_ci_hi": 1.0}
            continue

        t = rows[:, 1]
        g = rows[:, 2]
        t_min, t_max = winsorize(t)
        g_min, g_max = winsorize(g)

        tn = np.clip((t - t_min) / max(t_max - t_min, 1e-12), 0, 1)
        gn = np.clip((g - g_min) / max(g_max - g_min, 1e-12), 0, 1)

        # Stand-in target until real settlement times are observed.
        target = t
        alpha, corr, lo, hi = fit_alpha(tn, gn, target)

        wide = (hi - lo) > 0.6
        print(f"    samples        {len(rows)}")
        print(f"    confirm range  {t_min:.1f} .. {t_max:.1f} s  (winsorized p1/p99)")
        print(f"    fee range      {g_min:.4f} .. {g_max:.4f}")
        print(f"    alpha          {alpha:.3f}   95% CI [{lo:.3f}, {hi:.3f}]")
        print(f"    |corr|         {corr:.3f}")
        if wide:
            print("    --> CI spans most of [0,1]: confirmation time and fee carry")
            print("        the same information here. W adds little over either alone.")
        print("    NOTE fitted against confirmation time as a stand-in, not against")
        print("         observed settlement delay. Not publishable as-is.\n")

        out[chain] = {
            "fitted": False,          # stand-in target, so still not a real fit
            "samples": int(len(rows)),
            "t_min": t_min, "t_max": t_max,
            "g_min": g_min, "g_max": g_max,
            "alpha": alpha, "beta": 1.0 - alpha,
            "alpha_ci_lo": lo, "alpha_ci_hi": hi,
            "abs_corr": corr,
        }

    dest = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        "..", "india-arb", "config")
    os.makedirs(dest, exist_ok=True)
    path = os.path.join(dest, "w_calibration.json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump(out, f, indent=2)
    print(f"  -> {os.path.normpath(path)}\n")
    return 0


if __name__ == "__main__":
    d = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "data")
    sys.exit(main(d))
