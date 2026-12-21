#!/usr/bin/env python3
"""Persistent per-test pass/fail statistics for the regression suites.

Each simulator runner (gpsim, picsim, PIC32 QEMU, ESP32 QEMU), each
compile-pin group, and each gate in ``run_gates.sh`` records one outcome per
invocation.  Stats are accumulated in the local, gitignored file
``unit-tests/reports/test_stats.json`` so the same test's runs add up across
suite invocations and gate levels.  Runners also record wall-clock duration
when available (per-test, per-pin-group, and per-gate), which the report
exposes as average and total seconds.

The report sorts by failure percentage (failures / runs), which is the "which
tests fail most often" view; ``--sort duration`` or ``--sort total`` is the
"which tests take longest" view.  ``--json`` exposes the same rows for later
tooling.

Usage:
  python3 unit-tests/test_stats.py                 # failure report
  python3 unit-tests/test_stats.py --all --sort duration
  python3 unit-tests/test_stats.py --kind gpsim --top 20
  python3 unit-tests/test_stats.py --json --min-runs 5
  python3 unit-tests/test_stats.py --record TEST --kind gpsim --suite SUITE --result pass --duration 1.2
  python3 unit-tests/test_stats.py --record-tsv FILE --kind compile-pin --suite compile-pin

The record modes are the hooks used by the runners.  The report does not use
a fixed top-N by default: all failing tests (or all tests with --all) are
shown, sorted by failure rate.

The file is advisory history, not a gate input.  A corrupt stats file is an
error for the report; recording refuses to overwrite it, so history is not
silently lost.  Callers treat recording errors as warnings.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from datetime import datetime
from pathlib import Path

try:
    import fcntl
except ImportError:  # pragma: no cover - the gate box is Linux
    fcntl = None

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_STATS = REPO_ROOT / "unit-tests" / "reports" / "test_stats.json"
VERSION = 1


def _now() -> str:
    return datetime.now().astimezone().isoformat(timespec="seconds")


def _empty() -> dict:
    return {"version": VERSION, "updated": None, "tests": {}}


def load_stats(path: str | Path | None = None) -> dict:
    """Load the stats file, returning an empty structure when absent."""
    p = Path(path) if path is not None else DEFAULT_STATS
    if not p.is_file():
        return _empty()
    raw = p.read_text(encoding="utf-8")
    try:
        data = json.loads(raw)
    except json.JSONDecodeError as e:
        raise ValueError(f"invalid stats file {p}: {e}") from e
    if not isinstance(data, dict) or not isinstance(data.get("tests"), dict):
        raise ValueError(f"invalid stats file {p}: missing tests object")
    data.setdefault("version", VERSION)
    data.setdefault("updated", None)
    return data


def _normalize_id(test_id: object) -> str:
    s = str(test_id)
    p = Path(s)
    if p.is_absolute():
        try:
            return p.resolve().relative_to(REPO_ROOT).as_posix()
        except ValueError:
            return s
    return s


def _update(
    path: str | Path,
    updates: list[tuple[str, bool, str, str, float | None]],
) -> None:
    p = Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    lock_path = p.with_name(p.name + ".lock")
    with open(lock_path, "a+", encoding="utf-8") as lock:
        if fcntl is not None:
            fcntl.flock(lock.fileno(), fcntl.LOCK_EX)
        try:
            data = load_stats(p)
            now = _now()
            for test_id, passed, kind, suite, duration_s in updates:
                rec = data["tests"].get(test_id)
                if not isinstance(rec, dict):
                    rec = {}
                rec["kind"] = kind or rec.get("kind", "")
                rec["suite"] = suite or rec.get("suite", "")
                rec["runs"] = int(rec.get("runs", 0)) + 1
                rec["passes"] = int(rec.get("passes", 0)) + (1 if passed else 0)
                rec["fails"] = int(rec.get("fails", 0)) + (0 if passed else 1)
                rec["first_run"] = rec.get("first_run") or now
                rec["last_run"] = now
                if duration_s is not None:
                    dur = float(duration_s)
                    if dur < 0:
                        raise ValueError(f"bad duration {duration_s!r} for {test_id}")
                    rec["last_duration_s"] = dur
                    rec["timed_runs"] = int(rec.get("timed_runs", 0)) + 1
                    rec["total_duration_s"] = (
                        float(rec.get("total_duration_s", 0.0)) + dur
                    )
                    rec["max_duration_s"] = max(
                        float(rec.get("max_duration_s", 0.0)), dur
                    )
                if passed:
                    rec["last_result"] = "pass"
                else:
                    rec["last_result"] = "fail"
                    rec["last_fail"] = now
                data["tests"][test_id] = rec
            data["version"] = VERSION
            data["updated"] = now
            tmp = p.with_name(f"{p.name}.tmp.{os.getpid()}")
            tmp.write_text(
                json.dumps(data, indent=2, sort_keys=True) + "\n",
                encoding="utf-8",
            )
            os.replace(tmp, p)
        finally:
            if fcntl is not None:
                fcntl.flock(lock.fileno(), fcntl.LOCK_UN)


def record_result(
    test_id: object,
    passed: bool,
    *,
    kind: str,
    suite: str,
    duration_s: float | None = None,
    stats_path: str | Path | None = None,
) -> None:
    """Record one test outcome (optional wall-clock duration in seconds)."""
    _update(
        stats_path if stats_path is not None else DEFAULT_STATS,
        [(_normalize_id(test_id), bool(passed), kind, suite, duration_s)],
    )


def record_results(
    results: list[tuple],
    *,
    kind: str,
    suite: str,
    stats_path: str | Path | None = None,
) -> None:
    """Record a batch of (test_id, passed[, duration_s]) outcomes."""
    updates: list[tuple[str, bool, str, str, float | None]] = []
    for item in results:
        if len(item) == 2:
            test_id, passed = item
            duration_s = None
        elif len(item) == 3:
            test_id, passed, duration_s = item
        else:
            raise ValueError(f"bad stats result tuple: {item!r}")
        updates.append(
            (_normalize_id(test_id), bool(passed), kind, suite, duration_s)
        )
    if updates:
        _update(stats_path if stats_path is not None else DEFAULT_STATS, updates)


def record_tsv(
    tsv_path: str | Path,
    *,
    kind: str,
    suite: str,
    prefix: str = "",
    stats_path: str | Path | None = None,
) -> int:
    """Record ``name<TAB>pass|fail[<TAB>seconds]`` results; returns row count."""
    updates: list[tuple[str, bool, str, str, float | None]] = []
    for raw in Path(tsv_path).read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split("\t")
        if len(parts) < 2:
            raise ValueError(f"bad stats TSV line: {raw!r}")
        name, result = parts[0], parts[1].strip().lower()
        if result not in ("pass", "fail"):
            raise ValueError(f"bad stats TSV result {result!r} in {raw!r}")
        duration_s: float | None = None
        if len(parts) >= 3 and parts[2].strip():
            try:
                duration_s = float(parts[2])
            except ValueError as e:
                raise ValueError(f"bad stats TSV duration in {raw!r}") from e
        test_id = f"{prefix}{name}" if prefix else name
        updates.append(
            (_normalize_id(test_id), result == "pass", kind, suite, duration_s)
        )
    if updates:
        _update(stats_path if stats_path is not None else DEFAULT_STATS, updates)
    return len(updates)


def report_entries(
    stats: dict,
    *,
    all_tests: bool = False,
    kind: str | None = None,
    suite: str | None = None,
    min_runs: int = 1,
    sort_by: str = "rate",
    top: int = 0,
) -> list[dict]:
    """Return report rows sorted according to the requested metric."""
    entries: list[dict] = []
    for test_id, rec in stats.get("tests", {}).items():
        if not isinstance(rec, dict):
            continue
        runs = int(rec.get("runs", 0))
        fails = int(rec.get("fails", 0))
        passes = int(rec.get("passes", 0))
        if runs < max(min_runs, 1):
            continue
        if kind and rec.get("kind") != kind:
            continue
        if suite and rec.get("suite") != suite:
            continue
        if not all_tests and fails == 0:
            continue
        rate = (fails * 100.0 / runs) if runs else 0.0
        timed_runs = int(rec.get("timed_runs", 0))
        total_duration = float(rec.get("total_duration_s", 0.0))
        last_duration = rec.get("last_duration_s")
        max_duration = rec.get("max_duration_s")
        avg_duration = (
            (total_duration / timed_runs) if timed_runs > 0 else None
        )
        entries.append(
            {
                "test": test_id,
                "kind": rec.get("kind", ""),
                "suite": rec.get("suite", ""),
                "runs": runs,
                "passes": passes,
                "fails": fails,
                "fail_pct": round(rate, 4),
                "timed_runs": timed_runs,
                "avg_duration_s": (
                    round(avg_duration, 4) if avg_duration is not None else None
                ),
                "last_duration_s": last_duration,
                "total_duration_s": round(total_duration, 4),
                "max_duration_s": max_duration,
                "last_result": rec.get("last_result"),
                "last_run": rec.get("last_run"),
                "last_fail": rec.get("last_fail"),
            }
        )
    if sort_by == "fails":
        entries.sort(
            key=lambda e: (-e["fails"], -e["fail_pct"], -e["runs"], e["test"])
        )
    elif sort_by == "runs":
        entries.sort(
            key=lambda e: (-e["runs"], -e["fails"], -e["fail_pct"], e["test"])
        )
    elif sort_by == "duration":
        entries.sort(
            key=lambda e: (
                -(e["avg_duration_s"] if e["avg_duration_s"] is not None else -1.0),
                -e["total_duration_s"],
                e["test"],
            )
        )
    elif sort_by == "total":
        entries.sort(
            key=lambda e: (
                -e["total_duration_s"],
                -(e["avg_duration_s"] if e["avg_duration_s"] is not None else -1.0),
                e["test"],
            )
        )
    elif sort_by == "rate":
        entries.sort(
            key=lambda e: (-e["fail_pct"], -e["fails"], -e["runs"], e["test"])
        )
    else:
        raise ValueError(f"unknown sort key {sort_by!r}")
    if top and top > 0:
        entries = entries[:top]
    return entries


def _print_report(
    stats: dict,
    *,
    stats_path: Path,
    all_tests: bool,
    kind: str | None,
    suite: str | None,
    min_runs: int,
    sort_by: str,
    top: int,
) -> None:
    total_tests = len(stats.get("tests", {}))
    total_runs = sum(
        int(rec.get("runs", 0))
        for rec in stats.get("tests", {}).values()
        if isinstance(rec, dict)
    )
    total_timed = sum(
        int(rec.get("timed_runs", 0))
        for rec in stats.get("tests", {}).values()
        if isinstance(rec, dict)
    )
    print(f"Regression test stats: {stats_path}")
    print(f"Updated: {stats.get('updated') or 'never'}")
    print(f"Recorded: {total_tests} test(s), {total_runs} run(s), {total_timed} timed")
    if kind:
        print(f"Filter kind: {kind}")
    if suite:
        print(f"Filter suite: {suite}")
    print()

    entries = report_entries(
        stats,
        all_tests=all_tests,
        kind=kind,
        suite=suite,
        min_runs=min_runs,
        sort_by=sort_by,
        top=top,
    )
    if not entries:
        if all_tests:
            print("No recorded tests match.")
        else:
            print("No failing tests recorded yet. Use --all to include clean tests.")
        return

    print(
        f"{'Fail%':>7} {'Fails':>6} {'Runs':>6} {'Avg s':>7} {'Total s':>8}  "
        f"{'Kind':<12} {'Suite':<16} Test"
    )
    print(
        f"{'-' * 7} {'-' * 6} {'-' * 6} {'-' * 7} {'-' * 8}  "
        f"{'-' * 12} {'-' * 16} {'-' * 30}"
    )
    for e in entries:
        avg = (
            f"{e['avg_duration_s']:7.2f}"
            if e["avg_duration_s"] is not None
            else f"{'-':>7}"
        )
        total = (
            f"{e['total_duration_s']:8.2f}"
            if e["timed_runs"] > 0
            else f"{'-':>8}"
        )
        print(
            f"{e['fail_pct']:6.1f}% {e['fails']:6d} {e['runs']:6d} {avg} {total}  "
            f"{e['kind']:<12} {e['suite']:<16} {e['test']}"
        )


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Persistent per-test pass/fail statistics for the regression suites",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    ap.add_argument("--stats-file", type=Path, default=DEFAULT_STATS)
    ap.add_argument(
        "--record",
        metavar="TEST",
        help="record one test result (requires --result)",
    )
    ap.add_argument(
        "--record-tsv",
        type=Path,
        metavar="FILE",
        help="record a name<TAB>pass|fail[<TAB>seconds] results file",
    )
    ap.add_argument("--result", choices=("pass", "fail"))
    ap.add_argument("--duration", type=float, help="wall-clock seconds for --record")
    ap.add_argument("--kind", default="")
    ap.add_argument("--suite", default="")
    ap.add_argument("--prefix", default="")
    ap.add_argument(
        "--all",
        dest="show_all",
        action="store_true",
        help="include tests with no failures",
    )
    ap.add_argument("--min-runs", type=int, default=1)
    ap.add_argument("--top", type=int, default=0, help="limit rows (0 = all)")
    ap.add_argument(
        "--sort",
        choices=("rate", "fails", "runs", "duration", "total"),
        default="rate",
        help="sort key (default: failure percentage; duration = average per run)",
    )
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)

    if args.record and args.record_tsv:
        ap.error("--record and --record-tsv are mutually exclusive")

    if args.record:
        if args.result is None:
            ap.error("--record requires --result")
        record_result(
            args.record,
            args.result == "pass",
            kind=args.kind or "unknown",
            suite=args.suite,
            duration_s=args.duration,
            stats_path=args.stats_file,
        )
        print(f"recorded {args.record}: {args.result}")
        return 0

    if args.record_tsv:
        count = record_tsv(
            args.record_tsv,
            kind=args.kind or "unknown",
            suite=args.suite,
            prefix=args.prefix,
            stats_path=args.stats_file,
        )
        print(f"recorded {count} result(s) from {args.record_tsv}")
        return 0

    try:
        stats = load_stats(args.stats_file)
    except ValueError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1

    if args.json:
        entries = report_entries(
            stats,
            all_tests=args.show_all,
            kind=args.kind or None,
            suite=args.suite or None,
            min_runs=args.min_runs,
            sort_by=args.sort,
            top=args.top,
        )
        total_tests = len(stats.get("tests", {}))
        total_runs = sum(
            int(rec.get("runs", 0))
            for rec in stats.get("tests", {}).values()
            if isinstance(rec, dict)
        )
        print(
            json.dumps(
                {
                    "stats_file": str(args.stats_file),
                    "updated": stats.get("updated"),
                    "recorded_tests": total_tests,
                    "recorded_runs": total_runs,
                    "entries": entries,
                },
                indent=2,
                sort_keys=True,
            )
        )
        return 0

    _print_report(
        stats,
        stats_path=args.stats_file,
        all_tests=args.show_all,
        kind=args.kind or None,
        suite=args.suite or None,
        min_runs=args.min_runs,
        sort_by=args.sort,
        top=args.top,
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
