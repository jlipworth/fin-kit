"""Unit tests for the LSEG adapter; no LSEG session or Redis server needed.

Usage (from the repository root):
    uv run --no-project --with pandas --with redis \\
        python -m unittest discover -s adapters/lseg -p "test_*.py"
"""

import contextlib
import io
import math
import socket
import sys
import time
import types
import unittest
from unittest import mock

import pandas as pd
import redis

try:
    import lseg_toolkit.timeseries  # noqa: F401
except ImportError:  # submodule not initialized; only main() uses it
    stub = types.ModuleType("lseg_toolkit.timeseries")
    stub.LSEGDataClient = None
    sys.modules["lseg_toolkit"] = types.ModuleType("lseg_toolkit")
    sys.modules["lseg_toolkit.timeseries"] = stub

import ingest


class FakeRedis:
    """Records xadd calls, raising for the streams in `failing`."""

    def __init__(self, failing=(), reachable=True, error=redis.ConnectionError):
        self.failing = set(failing)
        self.reachable = reachable
        self.error = error
        self.attempts = 0
        self.added = {}

    def ping(self):
        if not self.reachable:
            raise redis.ConnectionError("down")
        return True

    def xadd(self, stream, fields, **_):
        self.attempts += 1
        if stream in self.failing:
            raise self.error("down")
        self.added[stream] = fields


def frame(**prices):
    """Build an LSEG response: TY=(last trade, settle)."""
    return pd.DataFrame(
        [
            {"Instrument": ingest.INSTRUMENTS[code], "TRDPRC_1": last, "SETTLE": settle}
            for code, (last, settle) in prices.items()
        ]
    ).astype(object)


class IngestTest(unittest.TestCase):
    def setUp(self):
        self.stderr = io.StringIO()
        for redirect in (
            contextlib.redirect_stderr(self.stderr),
            contextlib.redirect_stdout(io.StringIO()),
        ):
            redirect.__enter__()
            self.addCleanup(redirect.__exit__, None, None, None)

    def test_extract_price_uses_first_finite_value(self):
        cases = [
            ((110.5, 109.0), 110.5),
            ((math.nan, 109.0), 109.0),
            ((None, 109.0), 109.0),
            ((pd.NA, 109.0), 109.0),
            ((math.inf, 109.0), 109.0),
            (("N/A", 109.0), 109.0),
            (("110.5", 109.0), 110.5),
            ((0.0, 109.0), 0.0),
            ((math.nan, -math.inf), None),
            ((None, None), None),
        ]
        for (last, settle), expected in cases:
            with self.subTest(last=last, settle=settle):
                row = pd.Series({"TRDPRC_1": last, "SETTLE": settle}, dtype=object)
                self.assertEqual(ingest.extract_price(row), expected)

    def test_bad_value_does_not_abort_remaining_instruments(self):
        r = FakeRedis()
        df = frame(TU=("bad", "worse"), FV=(107.5, None), US=(math.inf, math.nan))
        self.assertEqual(ingest.publish_snapshot(r, df, 5), 1)
        self.assertEqual(
            r.added, {"market:futures:FV": {"price": "107.5", "timestamp": "5"}}
        )

    def test_rejected_command_does_not_abort_remaining_instruments(self):
        # e.g. WRONGTYPE on one stream
        r = FakeRedis(failing={"market:futures:TU"}, error=redis.ResponseError)
        df = frame(TU=(103.0, None), FV=(107.5, None))
        self.assertEqual(ingest.publish_snapshot(r, df, 5), 1)
        self.assertIn("market:futures:FV", r.added)

    def test_unreachable_redis_is_tried_once_per_poll(self):
        # Each attempt may take a full timeout
        df = frame(TU=(103.0, None), FV=(107.5, None), TY=(110.5, None))
        for error in (redis.ConnectionError, redis.TimeoutError):
            r = FakeRedis(failing={"market:futures:TU"}, error=error)
            self.assertEqual(ingest.publish_snapshot(r, df, 5), 0)
            self.assertEqual(r.attempts, 1)
            self.assertIn("Redis unavailable", self.stderr.getvalue())

    def test_unusable_responses_publish_nothing(self):
        for df in (None, pd.DataFrame(), pd.DataFrame({"other": [1]})):
            self.assertEqual(ingest.publish_snapshot(FakeRedis(), df, 5), 0)

    def run_main(self, r, responses, args=()):
        """Run the main loop over the given get_data() results.

        Return the clients created and the arguments passed to redis.Redis().
        """
        get_data = mock.Mock(side_effect=responses)
        clients = []

        def new_client():
            clients.append(mock.Mock(get_data=get_data))
            return clients[-1]

        sleeps = [None] * (len(responses) - 1) + [KeyboardInterrupt]
        with (
            mock.patch.object(ingest.redis, "Redis", return_value=r) as redis_class,
            mock.patch.object(ingest, "LSEGDataClient", side_effect=new_client),
            mock.patch.object(ingest.time, "sleep", side_effect=sleeps),
            mock.patch.object(sys, "argv", ["ingest.py", *args]),
        ):
            ingest.main()
        self.assertEqual(get_data.call_count, len(responses))
        return clients, redis_class.call_args.kwargs

    def test_heartbeat_follows_a_published_price(self):
        r = FakeRedis()
        self.run_main(r, [frame(TY=(110.5, None))])
        self.assertIn("heartbeat:lseg-adapter", r.added)

    def test_no_heartbeat_without_a_published_price(self):
        for response in (pd.DataFrame(), frame(TY=(math.nan, math.nan)), OSError("x")):
            r = FakeRedis()
            self.run_main(r, [response])
            self.assertEqual(r.added, {})

    def test_loop_survives_redis_outage(self):
        streams = [f"market:futures:{code}" for code in ingest.INSTRUMENTS]
        everything = FakeRedis(failing=[*streams, "heartbeat:lseg-adapter"])
        self.run_main(everything, [frame(TY=(110.5, None))] * 3)

        heartbeat_only = FakeRedis(failing=["heartbeat:lseg-adapter"])
        self.run_main(heartbeat_only, [frame(TY=(110.5, None))] * 3)
        self.assertIn("heartbeat error", self.stderr.getvalue())

    def test_starts_while_redis_is_down(self):
        r = FakeRedis(reachable=False)
        self.run_main(r, [frame(TY=(110.5, None))])
        self.assertIn("Redis unavailable", self.stderr.getvalue())
        self.assertIn("market:futures:TY", r.added)

    def test_redis_calls_time_out(self):
        _, kwargs = self.run_main(FakeRedis(), [None])
        self.assertEqual(kwargs["socket_connect_timeout"], 5)
        self.assertEqual(kwargs["socket_timeout"], 5)

    def test_a_stalled_redis_costs_one_timeout_per_poll(self):
        # A server that accepts connections but never answers
        with socket.create_server(("127.0.0.1", 0)) as server:
            with mock.patch.object(ingest, "REDIS_TIMEOUT_S", 0.2):
                r = ingest.connect_redis(*server.getsockname())
                start = time.monotonic()
                published = ingest.publish_snapshot(
                    r, frame(TU=(103.0, None), FV=(107.5, None)), 5
                )
        self.assertEqual(published, 0)
        self.assertLess(time.monotonic() - start, 1)

    def test_interval_must_be_positive(self):
        for bad in ("0", "-1", "nan", "inf", "soon"):
            with self.subTest(interval=bad), self.assertRaises(SystemExit):
                self.run_main(FakeRedis(), [None], [f"--interval={bad}"])
        self.run_main(FakeRedis(), [None], ["--interval=0.5"])

    def test_replaces_client_after_consecutive_fetch_failures(self):
        r = FakeRedis()
        failures = [OSError("session closed")] * ingest.MAX_FETCH_FAILURES
        clients, _ = self.run_main(r, [*failures, frame(TY=(110.5, None))])
        self.assertEqual(len(clients), 2)
        clients[0]._session.close_session.assert_called_once_with()
        clients[1]._session.close_session.assert_not_called()
        self.assertIn("market:futures:TY", r.added)

    def test_keeps_client_when_failures_are_not_consecutive(self):
        failures = [OSError("x")] * (ingest.MAX_FETCH_FAILURES - 1)
        # An empty response is still a successful fetch
        clients, _ = self.run_main(
            FakeRedis(), [*failures, pd.DataFrame(), *failures, None]
        )
        self.assertEqual(len(clients), 1)

    def test_keeps_replacing_client_during_a_long_outage(self):
        failures = [OSError("x")] * (2 * ingest.MAX_FETCH_FAILURES + 1)
        clients, _ = self.run_main(FakeRedis(), failures)
        self.assertEqual(len(clients), 3)


if __name__ == "__main__":
    unittest.main()
