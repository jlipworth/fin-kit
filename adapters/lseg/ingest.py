#!/usr/bin/env python3
"""LSEG -> Redis Streams adapter for US Treasury futures.

Polls LSEG via jl-lseg-toolkit for the latest treasury futures prices
and publishes to Redis Streams for consumption by fin-kit and the dashboard.

Requirements:
    - LSEG Workspace running on localhost:9000 with valid app key
    - jl-lseg-toolkit submodule initialized
    - Redis running

Usage:
    cd adapters/lseg
    uv sync
    uv run ingest.py [--interval 5] [--redis-host localhost] [--redis-port 6379]
"""

import argparse
import math
import os
import sys
import time

import redis
from redis.backoff import NoBackoff
from redis.retry import Retry
from lseg_toolkit.timeseries import LSEGDataClient

MAXLEN = 10_000

# Without timeouts an unreachable Redis host would hang the poll loop
REDIS_TIMEOUT_S = 5

# Replace the LSEG client after this many failed fetches in a row
MAX_FETCH_FAILURES = 3

# CME product code -> LSEG RIC mapping (continuous front-month contracts)
INSTRUMENTS = {
    "TU": "TUc1",  # 2Y T-Note
    "FV": "FVc1",  # 5Y T-Note
    "TY": "TYc1",  # 10Y T-Note
    "US": "USc1",  # 30Y T-Bond
}


def extract_price(row):
    """Return the first finite of last trade / settle, or None.

    NaN is the normal LSEG value when there's no last trade, and 0.0 must not
    be treated as missing.
    """
    for field in ("TRDPRC_1", "SETTLE"):
        try:
            price = float(row.get(field))
        except (TypeError, ValueError):
            continue  # missing (None/NA) or non-numeric
        if math.isfinite(price):
            return price
    return None


def publish_snapshot(r, df, ts):
    """Publish each instrument's price; return how many were published.

    A bad value or rejected command for one instrument does not affect the
    others. If Redis is unreachable the rest are skipped, because each would
    wait for the timeout too; the next poll tries again.
    """
    if df is None or df.empty or "Instrument" not in df.columns:
        return 0

    published = 0
    for code, ric in INSTRUMENTS.items():
        try:
            # RICs live in the "Instrument" column, not the index
            rows = df[df["Instrument"] == ric]
            if rows.empty:
                continue
            price = extract_price(rows.iloc[-1])
            if price is None:
                continue
            r.xadd(
                f"market:futures:{code}",
                {"price": str(price), "timestamp": str(ts)},
                maxlen=MAXLEN,
                approximate=True,
            )
            published += 1
        except (redis.ConnectionError, redis.TimeoutError) as e:
            print(f"[lseg-adapter] Redis unavailable: {e}", file=sys.stderr)
            break
        except Exception as e:
            print(f"[lseg-adapter] {code} publish error: {e}", file=sys.stderr)
    return published


def publish_heartbeat(r, ts):
    """Publish a heartbeat, tolerating Redis errors."""
    try:
        r.xadd(
            "heartbeat:lseg-adapter",
            {"status": "ok", "timestamp": str(ts)},
            maxlen=1000,
            approximate=True,
        )
    except redis.RedisError as e:
        print(f"[lseg-adapter] heartbeat error: {e}", file=sys.stderr)


def connect_redis(host, port):
    """Return a client that fails after REDIS_TIMEOUT_S instead of retrying.

    By default redis-py repeats a timed-out command several times.
    """
    return redis.Redis(
        host=host,
        port=port,
        decode_responses=True,
        socket_connect_timeout=REDIS_TIMEOUT_S,
        socket_timeout=REDIS_TIMEOUT_S,
        retry=Retry(NoBackoff(), 0),
    )


def positive_seconds(text):
    """argparse type for a finite number of seconds above zero."""
    value = float(text)  # argparse reports the ValueError
    if not (math.isfinite(value) and value > 0):
        raise argparse.ArgumentTypeError(f"must be greater than 0: {text}")
    return value


def replace_client(client):
    """Close the client's LSEG session and return a new client.

    A client never reopens its session, so one that has died (e.g. Workspace
    was restarted) needs a new client. The session is global to the process:
    close it now, because the old client would otherwise do so whenever it is
    garbage collected, by which time the new one may be using it.
    """
    session = getattr(client, "_session", None)
    if session is not None:
        session.close_session()
    return LSEGDataClient()


def main():
    parser = argparse.ArgumentParser(description="LSEG treasury adapter")
    parser.add_argument(
        "--interval",
        type=positive_seconds,
        default=5.0,
        help="Seconds between polls (default: 5)",
    )
    parser.add_argument(
        "--redis-host", default=os.getenv("REDIS_HOST", "localhost")
    )
    parser.add_argument(
        "--redis-port",
        type=int,
        default=int(os.getenv("REDIS_PORT", "6379")),
    )
    args = parser.parse_args()

    r = connect_redis(args.redis_host, args.redis_port)
    address = f"{args.redis_host}:{args.redis_port}"
    try:
        r.ping()
        print(f"[lseg-adapter] Redis connected at {address}")
    except redis.RedisError as e:
        # The client reconnects on each command, so keep polling
        print(
            f"[lseg-adapter] Redis unavailable at {address}, will retry: {e}",
            file=sys.stderr,
        )

    client = LSEGDataClient()
    rics = list(INSTRUMENTS.values())
    print(f"[lseg-adapter] polling {len(rics)} RICs every {args.interval}s: {rics}")

    seq = 0
    fetch_failures = 0
    try:
        while True:
            ts = int(time.time() * 1000)

            published = False
            try:
                if fetch_failures >= MAX_FETCH_FAILURES:
                    print("[lseg-adapter] replacing LSEG client", file=sys.stderr)
                    fetch_failures = 0
                    client = replace_client(client)

                # Fetch latest snapshot — use get_data for real-time fields
                df = client.get_data(
                    rics=rics,
                    fields=["TRDPRC_1", "SETTLE", "HIGH_1", "LOW_1"],
                )
                fetch_failures = 0

                if publish_snapshot(r, df, ts) > 0:
                    published = True
                    seq += 1
                    if seq % 5 == 0:
                        print(f"[lseg-adapter] published {seq} snapshots")

            except Exception as e:
                fetch_failures += 1
                print(f"[lseg-adapter] fetch error: {e}", file=sys.stderr)

            # Heartbeat only when prices are actually flowing — a green dot on
            # the dashboard must not mask a dead LSEG session.
            if published:
                publish_heartbeat(r, ts)

            time.sleep(args.interval)
    except KeyboardInterrupt:
        print("\n[lseg-adapter] stopped.")


if __name__ == "__main__":
    main()
