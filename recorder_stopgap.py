#!/usr/bin/env python3
"""
Stopgap L2 order-book recorder — CoinDCX / Zebpay / WazirX, BTC-INR and ETH-INR.

This is NOT the final architecture. It polls public REST endpoints instead of holding
WebSocket connections, so it has no sequence numbers and coarse (seconds) granularity.
It exists for one reason: recorded market data accrues at wall-clock speed and cannot be
recreated later. The C++ recorder in india-arb/ replaces this entirely.

No API keys required — every endpoint below is public.

Output: data/raw/<venue>_<instr>_<YYYY-MM-DD>.jsonl   (one JSON object per line)

    {"ts_ms": <local receive time>, "lat_ms": <request duration>,
     "venue": "coindcx", "instr": "BTC_INR",
     "bids": [[price, qty], ...],   # descending
     "asks": [[price, qty], ...]}   # ascending

Usage:
    python recorder_stopgap.py                 # 5s interval, runs until Ctrl-C
    python recorder_stopgap.py --interval 10
    python recorder_stopgap.py --out D:/CRyptoCurrency_Arbitrage/data
"""

import argparse
import json
import os
import signal
import sys
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone

UA = {"User-Agent": "arb-research-recorder/0.1"}
TIMEOUT = 15

INSTRUMENTS = ("BTC", "ETH")

# Poll the trade tape once every N book rounds. See the comment at its use.
TRADE_EVERY = 6

_running = True


def _stop(signum, frame):
    global _running
    _running = False
    print("\n[stopping — flushing files]", flush=True)


def _get(url):
    req = urllib.request.Request(url, headers=UA)
    with urllib.request.urlopen(req, timeout=TIMEOUT) as r:
        return json.load(r)


# ---------------------------------------------------------------- adapters
# Each returns (bids, asks) as lists of [price, qty], bids descending, asks ascending.
# Any exception propagates and is counted as a failure for that venue only.

def fetch_coindcx(coin):
    d = _get(f"https://public.coindcx.com/market_data/orderbook?pair=I-{coin}_INR")
    bids = sorted(([float(p), float(q)] for p, q in d["bids"].items()),
                  key=lambda x: -x[0])
    asks = sorted(([float(p), float(q)] for p, q in d["asks"].items()),
                  key=lambda x: x[0])
    return bids, asks


def fetch_zebpay(coin):
    d = _get(f"https://www.zebapi.com/pro/v1/market/{coin}-INR/book")
    # 'amount' is integer-scaled at 1e8
    bids = sorted(([float(x["price"]), x["amount"] / 1e8] for x in d.get("bids", [])),
                  key=lambda x: -x[0])
    asks = sorted(([float(x["price"]), x["amount"] / 1e8] for x in d.get("asks", [])),
                  key=lambda x: x[0])
    return bids, asks


def fetch_wazirx(coin):
    d = _get(f"https://api.wazirx.com/sapi/v1/depth?symbol={coin.lower()}inr")
    bids = sorted(([float(p), float(q)] for p, q in d.get("bids", [])),
                  key=lambda x: -x[0])
    asks = sorted(([float(p), float(q)] for p, q in d.get("asks", [])),
                  key=lambda x: x[0])
    return bids, asks


VENUES = {
    "coindcx": fetch_coindcx,
    "zebpay":  fetch_zebpay,
    "wazirx":  fetch_wazirx,
}


# ---------------------------------------------------------------- trade tape
#
# Added after the books alone produced 281 phantom "opportunities" against a
# WazirX ETH ask that sat frozen at exactly Rs 2,05,000.00 for 45 minutes.
#
# A quote is an offer that may never be honoured; a trade is proof that someone
# executed. Recording the tape lets us ask the question that is immune to the
# dormant-quote problem entirely:
#
#     did anyone ACTUALLY trade at a price that was cross-venue profitable?
#
# No historical tape is purchasable for these venues either — CoinDCX caps at
# 500 trades (~21 min) with no time parameter — so like the books, it only
# accrues going forward.
#
# Each returns a list of dicts: {ts_ms, price, qty, side} with side in
# {"buy","sell","?"} from the taker's perspective where the venue reports it.

def trades_coindcx(coin):
    d = _get(f"https://public.coindcx.com/market_data/trade_history"
             f"?pair=I-{coin}_INR&limit=500")
    # {"p":price,"q":qty,"s":symbol,"T":ts_ms,"m":isBuyerMaker}
    return [{"ts_ms": int(t["T"]), "price": float(t["p"]), "qty": float(t["q"]),
             "side": "sell" if t.get("m") else "buy"} for t in d]


def trades_wazirx(coin):
    d = _get(f"https://api.wazirx.com/sapi/v1/trades"
             f"?symbol={coin.lower()}inr&limit=1000")
    return [{"ts_ms": int(t["time"]), "price": float(t["price"]),
             "qty": float(t["qty"]),
             "side": "sell" if t.get("isBuyerMaker") else "buy"} for t in d]


def trades_zebpay(coin):
    d = _get(f"https://www.zebapi.com/pro/v1/market/{coin}-INR/trades")
    out = []
    for t in d:
        if "fill_price" not in t:
            continue
        out.append({
            "ts_ms": int(t.get("lastModifiedDate", 0)),
            "price": float(t["fill_price"]),
            # fill_qty is integer-scaled at 1e8, matching the book convention
            "qty": float(t.get("fill_qty", 0)) / 1e8,
            "side": "?",
        })
    return out


TRADE_FEEDS = {
    "coindcx": trades_coindcx,
    "zebpay":  trades_zebpay,
    "wazirx":  trades_wazirx,
}


# ---------------------------------------------------------------- file handling

class DayWriter:
    """Append-only JSONL writer that rolls over at UTC midnight."""

    def __init__(self, root):
        self.root = root
        self.files = {}   # (venue, instr) -> (date_str, handle)
        os.makedirs(root, exist_ok=True)

    def write(self, venue, instr, obj):
        day = datetime.now(timezone.utc).strftime("%Y-%m-%d")
        key = (venue, instr)
        cur = self.files.get(key)
        if cur is None or cur[0] != day:
            if cur is not None:
                cur[1].close()
            path = os.path.join(self.root, f"{venue}_{instr}_{day}.jsonl")
            self.files[key] = (day, open(path, "a", encoding="utf-8", buffering=1))
        self.files[key][1].write(json.dumps(obj, separators=(",", ":")) + "\n")

    def write_trade(self, venue, instr, obj):
        self.write(f"{venue}_trades", instr, obj)

    def close(self):
        for _, h in self.files.values():
            try:
                h.close()
            except Exception:
                pass


# ---------------------------------------------------------------- main loop

def poll_trades(venue, coin, seen):
    """
    Fetch recent trades, returning only ones not already recorded.

    Dedup is by (ts_ms, price, qty) rather than by the venue's trade id,
    because the three venues disagree about whether they expose one. The `seen`
    set is bounded so a long run does not grow memory without limit.
    """
    instr = f"{coin}_INR"
    try:
        rows = TRADE_FEEDS[venue](coin)
    except Exception as e:
        return venue, instr, [], f"{type(e).__name__}"

    fresh = []
    for t in rows:
        key = (t["ts_ms"], t["price"], t["qty"])
        if key in seen:
            continue
        seen.add(key)
        t["venue"] = venue
        t["instr"] = instr
        fresh.append(t)

    if len(seen) > 200_000:
        seen.clear()   # bounded; a repeat after a clear costs one duplicate row
    return venue, instr, fresh, None


def poll_one(venue, fn, coin):
    """Returns (venue, instr, record_or_None, error_or_None)."""
    instr = f"{coin}_INR"
    t0 = time.time()
    try:
        bids, asks = fn(coin)
        lat = (time.time() - t0) * 1000.0
        if not bids or not asks:
            return venue, instr, None, "empty book"
        rec = {
            "ts_ms": int(t0 * 1000),
            "lat_ms": round(lat, 1),
            "venue": venue,
            "instr": instr,
            "bids": bids,
            "asks": asks,
        }
        return venue, instr, rec, None
    except urllib.error.HTTPError as e:
        return venue, instr, None, f"HTTP {e.code}"
    except Exception as e:
        return venue, instr, None, f"{type(e).__name__}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--interval", type=float, default=5.0,
                    help="seconds between polling rounds (default 5)")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                  "data", "raw"),
                    help="output directory")
    args = ap.parse_args()

    signal.signal(signal.SIGINT, _stop)
    signal.signal(signal.SIGTERM, _stop)

    writer = DayWriter(args.out)
    tasks = [(v, fn, c) for v, fn in VENUES.items() for c in INSTRUMENTS]
    trade_tasks = [(v, c) for v in TRADE_FEEDS for c in INSTRUMENTS]
    seen = {k: set() for k in trade_tasks}

    ok = {v: 0 for v in VENUES}
    bad = {v: 0 for v in VENUES}
    trade_errs = {}
    trades_written = 0
    rounds = 0
    started = time.time()

    print(f"recording {len(tasks)} books + {len(trade_tasks)} trade feeds "
          f"every {args.interval}s -> {args.out}")
    print("press Ctrl-C to stop\n", flush=True)

    with ThreadPoolExecutor(max_workers=len(tasks)) as pool:
        while _running:
            round_start = time.time()
            for venue, instr, rec, err in pool.map(lambda t: poll_one(*t), tasks):
                if rec is not None:
                    writer.write(venue, instr, rec)
                    ok[venue] += 1
                else:
                    bad[venue] += 1
                    if bad[venue] <= 3 or bad[venue] % 50 == 0:
                        print(f"  [warn] {venue} {instr}: {err}", flush=True)

            # Trade tape. A quote can be dormant; an execution cannot.
            #
            # Polled every TRADE_EVERY rounds rather than every round. Doubling
            # the request rate to fetch trades alongside books immediately drew
            # HTTP 429 from WazirX, and the books are the more important feed —
            # so the tape backs off rather than risking the books. Each fetch
            # returns the venue's whole recent window anyway, so at 500 trades
            # per call nothing is missed unless a venue exceeds 500 trades in
            # TRADE_EVERY * interval seconds. Observed rates are far below that.
            if rounds % TRADE_EVERY == 0:
                for key in trade_tasks:
                    v, c = key
                    venue, instr, fresh, terr = poll_trades(v, c, seen[key])
                    if terr:
                        trade_errs[v] = trade_errs.get(v, 0) + 1
                        continue
                    for t in fresh:
                        writer.write_trade(venue, instr, t)
                    trades_written += len(fresh)

            rounds += 1
            if rounds % 12 == 0:   # roughly every minute at 5s
                mins = (time.time() - started) / 60.0
                stat = "  ".join(f"{v}:{ok[v]}/{ok[v]+bad[v]}" for v in VENUES)
                print(f"[{datetime.now().strftime('%H:%M:%S')}] "
                      f"{rounds} rounds, {mins:.1f} min  |  {stat}"
                      f"  |  trades {trades_written}", flush=True)

            elapsed = time.time() - round_start
            slept = 0.0
            while _running and slept < max(0.0, args.interval - elapsed):
                time.sleep(0.2)
                slept += 0.2

    writer.close()
    total_ok = sum(ok.values())
    total_bad = sum(bad.values())
    print(f"\nstopped after {rounds} rounds — {total_ok} snapshots written, "
          f"{total_bad} failures")
    print(f"data in {args.out}")


if __name__ == "__main__":
    sys.exit(main())
