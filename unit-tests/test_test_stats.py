#!/usr/bin/env python3
"""Self-test for the persistent regression-test statistics tool.

Uses a temporary stats file; never touches the real
unit-tests/reports/test_stats.json.
"""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
TOOL = HERE / "test_stats.py"
sys.path.insert(0, str(HERE))
import test_stats  # noqa: E402


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="test_stats_") as td:
        stats = Path(td) / "stats.json"

        test_stats.record_results(
            [("sims/a.jal", True, 1.0), ("sims/b.jal", False, 2.0)],
            kind="gpsim",
            suite="suite-a",
            stats_path=stats,
        )
        test_stats.record_results(
            [("sims/a.jal", False, 3.0), ("sims/b.jal", True, 4.0)],
            kind="gpsim",
            suite="suite-a",
            stats_path=stats,
        )
        test_stats.record_results(
            [("sims/c.jal", False, 0.5)],
            kind="gpsim",
            suite="suite-a",
            stats_path=stats,
        )

        data = test_stats.load_stats(stats)
        a = data["tests"]["sims/a.jal"]
        b = data["tests"]["sims/b.jal"]
        c = data["tests"]["sims/c.jal"]
        assert (a["runs"], a["passes"], a["fails"]) == (2, 1, 1), a
        assert (b["runs"], b["passes"], b["fails"]) == (2, 1, 1), b
        assert (c["runs"], c["passes"], c["fails"]) == (1, 0, 1), c
        assert a["last_result"] == "fail", a
        assert a["last_fail"], a
        assert (a["timed_runs"], a["total_duration_s"]) == (2, 4.0), a
        assert (b["timed_runs"], b["total_duration_s"]) == (2, 6.0), b

        entries = test_stats.report_entries(data, all_tests=False)
        assert [e["test"] for e in entries] == [
            "sims/c.jal",
            "sims/a.jal",
            "sims/b.jal",
        ], entries
        assert entries[0]["fail_pct"] == 100.0, entries[0]
        assert entries[1]["fail_pct"] == 50.0, entries[1]

        fail_order = test_stats.report_entries(data, sort_by="fails")
        assert fail_order[0]["fails"] == 1
        run_order = test_stats.report_entries(data, sort_by="runs")
        assert run_order[0]["runs"] == 2, run_order
        duration_order = test_stats.report_entries(data, sort_by="duration")
        assert duration_order[0]["test"] == "sims/b.jal", duration_order
        assert duration_order[0]["avg_duration_s"] == 3.0, duration_order
        total_order = test_stats.report_entries(data, sort_by="total")
        assert total_order[0]["test"] == "sims/b.jal", total_order
        assert total_order[0]["total_duration_s"] == 6.0, total_order

        clean = test_stats.report_entries(data, all_tests=True)
        assert len(clean) == 3
        limited = test_stats.report_entries(data, all_tests=True, top=1)
        assert len(limited) == 1
        filtered = test_stats.report_entries(data, kind="gpsim", suite="suite-a")
        assert len(filtered) == 3
        assert test_stats.report_entries(data, kind="other") == []

        tsv = Path(td) / "results.tsv"
        tsv.write_text("alpha\tpass\t0.25\nbeta\tfail\n", encoding="utf-8")
        count = test_stats.record_tsv(
            tsv,
            kind="compile-pin",
            suite="compile-pin",
            prefix="compile-pin/",
            stats_path=stats,
        )
        assert count == 2, count
        data = test_stats.load_stats(stats)
        assert data["tests"]["compile-pin/alpha"]["passes"] == 1
        assert data["tests"]["compile-pin/alpha"]["last_duration_s"] == 0.25
        assert data["tests"]["compile-pin/beta"]["fails"] == 1
        assert "timed_runs" not in data["tests"]["compile-pin/beta"]

        # The CLI record and JSON report paths.
        r = subprocess.run(
            [
                sys.executable,
                str(TOOL),
                "--stats-file",
                str(stats),
                "--record",
                "cli/x",
                "--kind",
                "gpsim",
                "--suite",
                "suite-a",
                "--result",
                "fail",
                "--duration",
                "0.75",
            ],
            capture_output=True,
            text=True,
        )
        assert r.returncode == 0, r.stderr
        r = subprocess.run(
            [
                sys.executable,
                str(TOOL),
                "--stats-file",
                str(stats),
                "--json",
                "--all",
            ],
            capture_output=True,
            text=True,
        )
        assert r.returncode == 0, r.stderr
        report = json.loads(r.stdout)
        assert report["recorded_tests"] == 6, report
        assert any(
            e["test"] == "cli/x"
            and e["fails"] == 1
            and e["last_duration_s"] == 0.75
            for e in report["entries"]
        )

        # A corrupt stats file must not be silently overwritten.
        bad = Path(td) / "bad.json"
        bad.write_text("{not json", encoding="utf-8")
        try:
            test_stats.record_result(
                "x", True, kind="gpsim", suite="s", stats_path=bad
            )
            raise AssertionError("corrupt stats file was overwritten")
        except ValueError:
            pass
        assert bad.read_text(encoding="utf-8") == "{not json"

    print("PASS: test_stats self-test")
    return 0


if __name__ == "__main__":
    sys.exit(main())
