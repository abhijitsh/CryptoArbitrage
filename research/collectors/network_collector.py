#!/usr/bin/env python3
"""
Network-state collector for W(t) — Bitcoin and Ethereum.

Python rather than C++ on purpose, and it is the one place in this project
where the outside world is touched from Python. Justification: fee rates and
confirmation times change on the order of minutes, so there is no latency
budget to protect, and mempool.space and the gas oracles are exactly the
third-party APIs most likely to change response shape mid-project. When one
does, this is six lines of Python rather than a rebuild of the trading binary.

Writes append-only CSV that src/network/w_engine.hpp reads:

    ts_ms,confirm_secs,fee_native

  confirm_secs  estimated seconds to a first confirmation
  fee_native    sat/vB for Bitcoin, gwei for Ethereum

Both endpoints are public and need no key.

Usage:
    python network_collector.py                 # 60s interval, until Ctrl-C
    python network_collector.py --interval 300
"""
import argparse
import json
import os
import signal
import sys
import time
import urllib.request

UA = {"User-Agent": "india-arb-network/0.1"}
TIMEOUT = 20

_running = True


def _stop(signum, frame):
    global _running
    _running = False
    print("\n[stopping]", flush=True)


def get(url):
    return json.load(urllib.request.urlopen(
        urllib.request.Request(url, headers=UA), timeout=TIMEOUT))


def btc_sample():
    """
    mempool.space gives recommended fee rates in sat/vB and a projection of
    how many blocks deep the mempool is. Bitcoin targets ten minutes a block,
    so the depth of the backlog converts directly to an expected wait.
    """
    fees = get("https://mempool.space/api/v1/fees/recommended")
    fee = float(fees.get("fastestFee", fees.get("halfHourFee", 1)))

    # Blocks of pending transactions ahead of a fee-competitive transaction.
    try:
        blocks = get("https://mempool.space/api/v1/fees/mempool-blocks")
        depth = max(1, len(blocks))
    except Exception:
        depth = 1
    confirm_secs = depth * 600.0          # 10 min per block
    return confirm_secs, fee


# Public JSON-RPC nodes that answer eth_gasPrice without a key. Several are
# tried in order because free endpoints come and go: llamarpc returned 521,
# cloudflare-eth refused the method, and ankr and public-rpc now demand keys.
# Verified working 2026-08-20: publicnode.
ETH_RPCS = [
    "https://ethereum-rpc.publicnode.com",
    "https://eth.llamarpc.com",
    "https://1rpc.io/eth",
]


def eth_sample():
    """
    Ethereum blocks are ~12 s, and a transaction at the prevailing gas price
    generally lands within a block or two.
    """
    last = None
    for url in ETH_RPCS:
        try:
            req = urllib.request.Request(
                url,
                data=json.dumps({"jsonrpc": "2.0", "id": 1,
                                 "method": "eth_gasPrice", "params": []}).encode(),
                headers={**UA, "Content-Type": "application/json"})
            r = json.load(urllib.request.urlopen(req, timeout=TIMEOUT))
            if "result" not in r:
                last = RuntimeError(r.get("error", {}).get("message", "no result"))
                continue
            gwei = int(r["result"], 16) / 1e9
            return 24.0, gwei             # ~2 blocks
        except Exception as e:
            last = e
            continue
    raise last if last else RuntimeError("no ETH RPC reachable")


def append(path, ts_ms, confirm_secs, fee):
    new = not os.path.exists(path)
    with open(path, "a", encoding="utf-8") as f:
        if new:
            f.write("ts_ms,confirm_secs,fee_native\n")
        f.write(f"{ts_ms},{confirm_secs:.1f},{fee:.4f}\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--interval", type=float, default=60.0)
    ap.add_argument("--out", default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "..", "data"))
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    btc_path = os.path.join(args.out, "network_btc.csv")
    eth_path = os.path.join(args.out, "network_eth.csv")

    signal.signal(signal.SIGINT, _stop)
    signal.signal(signal.SIGTERM, _stop)

    print(f"collecting network state every {args.interval}s")
    print(f"  BTC -> {btc_path}")
    print(f"  ETH -> {eth_path}\n", flush=True)

    n = 0
    fails = {"btc": 0, "eth": 0}
    while _running:
        ts = int(time.time() * 1000)
        for chain, fn, path in (("btc", btc_sample, btc_path),
                                ("eth", eth_sample, eth_path)):
            try:
                confirm, fee = fn()
                append(path, ts, confirm, fee)
                if n % 10 == 0:
                    print(f"  {chain}  confirm {confirm:7.0f}s  fee {fee:10.4f}",
                          flush=True)
            except Exception as e:
                fails[chain] += 1
                if fails[chain] <= 3:
                    print(f"  [warn] {chain}: {type(e).__name__} {e}", flush=True)
        n += 1

        slept = 0.0
        while _running and slept < args.interval:
            time.sleep(0.5)
            slept += 0.5

    print(f"\nstopped after {n} rounds; failures {fails}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
