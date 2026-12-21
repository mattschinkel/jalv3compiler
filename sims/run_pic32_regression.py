#!/usr/bin/env python3
"""
PIC32 QEMU smoke / regression driver (Phase 4).

Runs sims/jal_sim_validate.sh on each .jal under sims/pic32/
matched by the selected suite glob. Does NOT invoke gpsim — keep the
gpsim-first gate in run_regression_suite.py unchanged.

Usage (from repo root):
  python3 sims/run_pic32_regression.py --run
  python3 sims/run_pic32_regression.py --list-suites
  python3 sims/run_pic32_regression.py --suite 32mz1024efh064 --run
  python3 sims/run_pic32_regression.py --jobs 4 --quiet --run

Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed

import _lowprio
import _runlock
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VALIDATE = ROOT / "sims" / "jal_sim_validate.sh"
DEFAULT_COMPILER = ROOT / "bin" / "beta" / "jalv3-x86-64"


@dataclass(frozen=True)
class Suite:
    id: str
    glob: str
    description: str


SUITES: list[Suite] = [
    Suite(
        "32mz1024efh064",
        "sims/pic32/32mz1024efh064_*.jal",
        "PIC32MZ1024EFH @sim_validate suite (smoke + type + body ports)",
    ),
    Suite(
        "32mx270f256b",
        "sims/pic32/32mx270f256b_*.jal",
        "PIC32MX270F256B (MX1/2, M4K) @sim_validate suite",
    ),
]


def list_suite_files(suite: Suite) -> list[Path]:
    return sorted(ROOT.glob(suite.glob))


def run_one(jal: Path, compiler: Path, quiet: bool) -> tuple[Path, int, str, float]:
    cmd = [
        str(VALIDATE),
        "--compiler",
        str(compiler),
        str(jal),
    ]
    if quiet:
        cmd.insert(1, "--quiet")
    env = os.environ.copy()
    env.setdefault("JALV2_NO_REPORT_ARCHIVE", "1")
    env.setdefault("JALV2_NO_CHANGELOG_ENTRY", "1")
    t0 = time.monotonic()
    p = subprocess.run(
        cmd,
        cwd=str(ROOT),
        env=env,
        capture_output=True,
        text=True,
    )
    duration = time.monotonic() - t0
    out = (p.stdout or "") + (p.stderr or "")
    return jal, p.returncode, out, duration


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--list-suites", action="store_true")
    ap.add_argument("--suite", default="all",
                    help="suite id, or 'all' (default) for every suite")
    ap.add_argument("--run", action="store_true")
    ap.add_argument("--jobs", type=int, default=int(os.environ.get("JALV2_TEST_JOBS", "16")))
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--compiler", type=Path, default=DEFAULT_COMPILER)
    ap.add_argument("--fail-fast", action="store_true")
    args = ap.parse_args()

    if args.list_suites:
        for s in SUITES:
            n = len(list_suite_files(s))
            print(f"{s.id:28s}  {n:3d} files  {s.description}")
        return 0

    if not args.run:
        ap.print_help()
        return 0

    if args.suite == "all":
        suites = SUITES
    else:
        suite = next((s for s in SUITES if s.id == args.suite), None)
        if suite is None:
            print(f"error: unknown suite {args.suite!r}", file=sys.stderr)
            return 2
        suites = [suite]
    for suite in suites:
        if not list_suite_files(suite):
            print(f"error: no files for suite {suite.id} ({suite.glob})",
                  file=sys.stderr)
            return 2
    if not args.compiler.is_file():
        print(f"error: compiler not found: {args.compiler}", file=sys.stderr)
        return 2
    if not VALIDATE.is_file():
        print(f"error: missing {VALIDATE}", file=sys.stderr)
        return 2

    _lowprio.lower_own_priority()
    _runlock.acquire("pic32_suite")
    total_ok = 0
    total = 0
    any_failed = False
    for suite in suites:
        files = list_suite_files(suite)
        print(f"PIC32 suite {suite.id}: {len(files)} file(s), jobs={args.jobs}")
        failed: list[Path] = []
        suite_results: list[tuple[Path, int, float]] = []
        seen: set[Path] = set()
        with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
            futs = {
                ex.submit(run_one, jal, args.compiler, args.quiet): jal
                for jal in files
            }
            for fut in as_completed(futs):
                jal, rc, out, duration = fut.result()
                suite_results.append((jal, rc, duration))
                seen.add(jal)
                status = "PASS" if rc == 0 else "FAIL"
                print(f"  [{status}] {jal.relative_to(ROOT)}")
                if rc != 0 or not args.quiet:
                    if out.strip():
                        for line in out.strip().splitlines()[-40:]:
                            print(f"    {line}")
                if rc != 0:
                    failed.append(jal)
                    if args.fail_fast:
                        break
            if args.fail_fast:
                # Fail-fast left some futures unread, but they were submitted
                # and completed; include their real results in the history.
                for fut, jal in futs.items():
                    if jal in seen:
                        continue
                    try:
                        jal2, rc, _, duration = fut.result()
                    except Exception:
                        jal2, rc, duration = jal, 1, 0.0
                    suite_results.append((jal2, rc, duration))
                    seen.add(jal2)
                    if rc != 0:
                        failed.append(jal2)

        try:
            unit_tests = str(ROOT / "unit-tests")
            if unit_tests not in sys.path:
                sys.path.insert(0, unit_tests)
            from test_stats import record_results

            record_results(
                [(str(jal), rc == 0, duration) for jal, rc, duration in suite_results],
                kind="pic32",
                suite=suite.id,
            )
        except Exception as e:
            print(
                f"run_pic32_regression: warning: could not record test stats: {e}",
                file=sys.stderr,
            )

        n_ok = sum(1 for _, rc, _ in suite_results if rc == 0)
        total_ok += n_ok
        total += len(files)
        any_failed = any_failed or bool(failed)
        print(f"=== {suite.id}: RESULT: {n_ok}/{len(files)} PASS ===")
        if failed and args.fail_fast:
            break
    print(f"=== RESULT: {total_ok}/{total} PASS ===")
    return 0 if not any_failed else 1


if __name__ == "__main__":
    sys.exit(main())
