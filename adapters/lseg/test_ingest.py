"""Unit tests for the LSEG adapter; no LSEG session or Redis server needed.

Usage:
    cd adapters/lseg
    uv run python -m unittest test_ingest
"""

import contextlib
import io
import math
import sys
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

    def __init__(self, failing=()):
        self.failing = set(failing)
        self.added = {}

    def ping(self):
        return True

    def xadd(self, stream, fields, **_):
        if stream in self.failing:
            raise redis.ConnectionError("down")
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

    def test_redis_error_does_not_abort_remaining_instruments(self):
        r = FakeRedis(failing={"market:futures:TU"})
        df = frame(TU=(103.0, None), FV=(107.5, None))
        self.assertEqual(ingest.publish_snapshot(r, df, 5), 1)
        self.assertIn("market:futures:FV", r.added)

    def test_unusable_responses_publish_nothing(self):
        for df in (None, pd.DataFrame(), pd.DataFrame({"other": [1]})):
            self.assertEqual(ingest.publish_snapshot(FakeRedis(), df, 5), 0)

    def run_main(self, r, responses):
        """Run the main loop over the given get_data() results."""
        client = mock.Mock()
        client.get_data.side_effect = responses
        sleeps = [None] * (len(responses) - 1) + [KeyboardInterrupt]
        with (
            mock.patch.object(ingest.redis, "Redis", return_value=r),
            mock.patch.object(ingest, "LSEGDataClient", return_value=client),
            mock.patch.object(ingest.time, "sleep", side_effect=sleeps),
            mock.patch.object(sys, "argv", ["ingest.py"]),
        ):
            ingest.main()
        self.assertEqual(client.get_data.call_count, len(responses))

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


if __name__ == "__main__":
    unittest.main()
