"""Regression checks for scheduled arrival measurements, without a live server."""
from __future__ import annotations

import json
import pathlib
import tempfile
import unittest
from unittest.mock import patch

from tests.bench import comparison_build as build
from tests.bench.bench_http_arrivals import Request, Result, run, summarize
from tests.bench.compare import evaluate, main, schedule
from tools.test import build_parser


class ComparisonTest(unittest.TestCase):
    def test_tails_and_failures_are_distinct(self):
        rows = [Result("read", "ok", i, 1, i - 1, 200, 12) for i in range(1, 1001)]
        rows += [Result("read", "timeout", 2000, 1, 1999, None, 0),
                 Result("write", "dropped", None, None, None, None, 0)]
        result = summarize(rows, 10, 11)
        self.assertEqual(result["total"]["latency_ms"], {
            "p50": 500, "p95": 950, "p99": 990, "p99.9": 999, "max": 1000,
        })
        self.assertEqual(result["total"]["all_attempts_ms"]["max"], 2000)
        self.assertIsNone(result["by_kind"]["write"]["latency_ms"]["max"])
        self.assertEqual(result["by_kind"]["write"]["dropped"], 1)
        self.assertEqual(result["total"]["timeout"], 1)

    def test_dispatch_counts_unexpected_responses_and_invalid_receipts(self):
        def exchange(index):
            if index == 4:
                raise ValueError("bad frame")
            return (200, 429, 503, 500)[index], 42

        workload = [Request("read", "/", action=exchange)]
        summary = run("http://127.0.0.1:1", workload, rps=500, seconds=0.01, workers=1)
        total = summary["total"]
        self.assertEqual((total["ok"], total["rejected"], total["http_error"], total["invalid"]), (1, 2, 1, 1))
        self.assertEqual(total["unexpected_statuses"], {"429": 1, "503": 1, "500": 1})
        with self.assertRaises(ValueError):
            run("http://192.0.2.1:1", workload, rps=1, seconds=1)

    def test_reject_non_commit_arguments(self):
        for invalid in ("main", "HEAD", "HEAD~1", "1" * 39, "0" * 40 + "^"):
            with self.assertRaises(ValueError):
                build.revision(invalid)

    def test_modified_cached_binary_rejected(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(build, "BUILD_DIR", pathlib.Path(tmp)):
            sha = "a" * 40
            cache = pathlib.Path(tmp) / "compare" / sha
            cache.mkdir(parents=True)
            names = ("fsusblog-server", "fsusblog-cli", "fsusblog-plugin-worker")
            for name in names:
                (cache / name).write_bytes(b"test")
            metadata = dict(sha=sha, target="resolved", flags="-O3",
                            sha256={name: build.digest(cache / name) for name in names})
            (cache / "manifest.json").write_text(json.dumps(metadata))
            with patch.object(build, "compiler_signature", return_value="resolved"), \
                    patch.object(build, "find_clang_and_std", return_value=("clang", "", "")):
                self.assertEqual(build.native_build(sha, 1)[1], metadata)
                (cache / names[0]).write_bytes(b"modified")
                with self.assertRaises(ValueError):
                    build.native_build(sha, 1)

    @patch("tests.bench.compare.revision", side_effect=lambda sha: sha)
    @patch("tests.bench.compare.native_build", return_value=(pathlib.Path("fixture"), {"sha": "a" * 40, "sha256": {}}))
    @patch("tests.bench.compare.measure")
    def test_noisy_same_build_result_fails_and_keeps_evidence(self, measure, native, _revision):
        with tempfile.TemporaryDirectory() as tmp, patch.dict("os.environ", {"FSUSBLOG_DB": "sensitive"}):
            path = pathlib.Path(tmp) / "runs.jsonl"
            args = build_parser().parse_args(["compare", "--baseline", "a" * 40, "--output", str(path)])
            measure.side_effect = [dict(database={}, total=dict(ok=100, scheduled=100, latency_ms={"p99": value}))
                                   for value in (10, 12)]
            self.assertEqual(main(args), 1)
            self.assertEqual(native.call_count, 1)
            self.assertNotIn("sensitive", path.read_text())
            rows = [json.loads(line) for line in path.read_text().splitlines()]
            self.assertEqual([row["event"] for row in rows], ["plan", "run", "run", "calibration"])
            self.assertFalse(rows[-1]["within_noise"])
            self.assertEqual(rows[1]["sha"], rows[2]["sha"])
            with self.assertRaises(FileExistsError):
                main(args)

    @patch("tests.bench.compare.revision", side_effect=lambda sha: sha)
    def test_order_and_default_soak_are_pinned_per_load_level(self, _revision):
        args = build_parser().parse_args(["compare", "--baseline", "a" * 40, "--candidate", "b" * 40,
                                         "--rate", "10", "--rate", "20", "--output", "unused"])
        plan = schedule(args)
        self.assertEqual([p["order"] for p in plan[:-1]], ["AA", "AB", "BA", "AB"] * 2)
        self.assertEqual(plan[-1], dict(phase="soak", order="AB", seconds=900, rate=10, pair=0))
        args.rate = [10_000]
        with self.assertRaises(SystemExit):
            schedule(args)

    @patch("tests.bench.compare.revision", side_effect=lambda sha: sha)
    @patch("tests.bench.compare.native_build")
    @patch("tests.bench.compare.measure")
    def test_pairing_uses_baseline_as_denominator_even_when_candidate_runs_first(self, measure, native, _revision):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "receipt"
            args = build_parser().parse_args(["compare", "--baseline", "a" * 40, "--candidate", "b" * 40,
                                             "--pairs", "2", "--output", str(path), "--soak-seconds", "0"])
            rows = [dict(database={}, total=dict(ok=100, scheduled=100, latency_ms={"p99": value}),
                         resources=dict(server_cpu_s=None, server_peak_rss_kib=100))
                    for value in (100, 102, 100, 80, 90, 100)]
            measure.side_effect = rows
            native.side_effect = [(pathlib.Path(label), dict(sha=label * 40, sha256={}, compiler="c", flags="f", target="t"))
                                  for label in "ab"]
            self.assertEqual(main(args), 0)
            self.assertEqual([str(call.args[0]) for call in measure.call_args_list], list("aaabba"))
            summary = json.loads(path.read_text().splitlines()[-1])
            self.assertEqual(summary["pair_deltas_pct"]["p99"], [-20, -10])
            self.assertIsNone(summary["median_delta_pct"]["server_cpu_s"])
            self.assertTrue(summary["consistent_p99_gain"])
            ordered = rows[:4] + rows[4:][::-1]
            ordered[3]["total"]["ok"] = 99
            self.assertFalse(evaluate(ordered, args)["consistent_p99_gain"])
            ordered[3]["total"]["ok"] = 100
            ordered[3]["total"]["latency_ms"]["p99"] = 130
            self.assertFalse(evaluate(ordered, args)["within_regression"])

    def test_enforced_environment_restores_settings_after_failure(self):
        import os
        from tests.bench.compare import isolated_environment
        with patch.dict(os.environ, {"PGHOSTADDR": "192.0.2.1", "FSUSBLOG_DB": "private", "PG_BIN": "tools"}):
            with self.assertRaises(InterruptedError):
                with isolated_environment():
                    self.assertNotIn("PGHOSTADDR", os.environ)
                    self.assertNotIn("FSUSBLOG_DB", os.environ)
                    self.assertEqual(os.environ["PG_BIN"], "tools")
                    raise InterruptedError
            self.assertEqual(os.environ["FSUSBLOG_DB"], "private")
            self.assertEqual(os.environ["PGHOSTADDR"], "192.0.2.1")

    @patch("tests.bench.compare.revision", side_effect=lambda sha: sha)
    @patch("tests.bench.compare.native_build", return_value=(pathlib.Path("fixture"), {"sha": "a" * 40}))
    @patch("tests.bench.browser_workload.web_build", side_effect=FileNotFoundError("private tool path"))
    def test_blocked_browser_receipt_excludes_environment(self, _web, _native, _revision):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "receipt"
            args = build_parser().parse_args(["compare", "--baseline", "a" * 40, "--profile", "browser",
                                             "--workers", "1", "--output", str(path)])
            self.assertEqual(main(args), 2)
            self.assertEqual(json.loads(path.read_text())["event"], "blocked")
            self.assertNotIn("private tool path", path.read_text())

    def test_udp_relay_discards_exactly_the_initial_client_datagram(self):
        import socket
        from tests.bench.tls_workload import drop_initial
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client, \
                socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
            server.bind(("127.0.0.1", 0))
            client.settimeout(2)
            server.settimeout(2)
            with drop_initial(server.getsockname()[1]) as (port, counts):
                client.sendto(b"first", ("127.0.0.1", port))
                client.sendto(b"second", ("127.0.0.1", port))
                data, sender = server.recvfrom(32)
                self.assertEqual(data, b"second")
                server.sendto(b"reply", sender)
                self.assertEqual(client.recv(32), b"reply")
            self.assertEqual(dict(counts), {"discarded_client_datagrams": 1,
                                            "forwarded_client_datagrams": 1, "server_datagrams": 1})
