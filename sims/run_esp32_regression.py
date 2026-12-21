#!/usr/bin/env python3
"""
ESP32 QEMU smoke / regression driver (Phase 4).

Runs sims/jal_esp32_validate.sh on each .jal under
sims/esp32/ matched by the selected suite glob. Does NOT invoke
gpsim — keep the gpsim-first gate in run_regression_suite.py unchanged.

Usage (from repo root):
  python3 sims/run_esp32_regression.py --run
  python3 sims/run_esp32_regression.py --list-suites
  python3 sims/run_esp32_regression.py --suite esp32 --run
  python3 sims/run_esp32_regression.py --jobs 4 --quiet --run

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
VALIDATE = ROOT / "sims" / "jal_esp32_validate.sh"
DEFAULT_COMPILER = ROOT / "bin" / "beta" / "jalv3-x86-64"


@dataclass(frozen=True)
class Suite:
    id: str
    glob: str
    description: str


SUITES: list[Suite] = [
    Suite(
        "esp32",
        "sims/esp32/esp32_body_*.jal",
        "ESP32 (Xtensa LX6) @sim_validate suite (shared regression bodies)",
    ),
]


def list_suite_files(suite: Suite) -> list[Path]:
    return sorted(ROOT.glob(suite.glob))


def run_one(jal: Path, compiler: Path, quiet: bool,
    smp: int = 1) -> tuple[Path, int, str, float]:
    cmd = [
        str(VALIDATE),
        "--compiler",
        str(compiler),
        str(jal),
    ]
    if quiet:
        cmd.insert(1, "--quiet")
    if smp > 1:
        cmd[1:1] = ["--smp", str(smp)]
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
    ap.add_argument("--suite", default="esp32")
    ap.add_argument("--run", action="store_true")
    ap.add_argument("--jobs", type=int, default=int(os.environ.get("JALV2_ESP32_JOBS", "2")))
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--compiler", type=Path, default=DEFAULT_COMPILER)
    ap.add_argument("--fail-fast", action="store_true")
    ap.add_argument("--smp", "--cpu-count", dest="smp", type=int, default=1,
                    help="QEMU CPU count override (the second-core "
                         "witnesses need 2; the per-file `smp:` key is "
                         "the default when this is 1)")
    args = ap.parse_args()

    if args.list_suites:
        for s in SUITES:
            n = len(list_suite_files(s))
            print(f"{s.id:28s}  {n:3d} files  {s.description}")
        return 0

    if not args.run:
        ap.print_help()
        return 0

    suite = next((s for s in SUITES if s.id == args.suite), None)
    if suite is None:
        print(f"error: unknown suite {args.suite!r}", file=sys.stderr)
        return 2
    files = list_suite_files(suite)
    if not files:
        print(f"error: no files for suite {suite.id} ({suite.glob})", file=sys.stderr)
        return 2
    if not args.compiler.is_file():
        print(f"error: compiler not found: {args.compiler}", file=sys.stderr)
        return 2
    if not VALIDATE.is_file():
        print(f"error: missing {VALIDATE}", file=sys.stderr)
        return 2

    _lowprio.lower_own_priority()
    _runlock.acquire("esp32_suite")
    print(f"ESP32 suite {suite.id}: {len(files)} file(s), jobs={args.jobs}")
    failed: list[Path] = []
    suite_results: list[tuple[Path, int, float]] = []
    seen: set[Path] = set()
    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
        futs = {
            ex.submit(run_one, jal, args.compiler, args.quiet,
                      args.smp): jal for jal in files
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

    try:
        unit_tests = str(ROOT / "unit-tests")
        if unit_tests not in sys.path:
            sys.path.insert(0, unit_tests)
        from test_stats import record_results

        record_results(
            [(str(jal), rc == 0, duration) for jal, rc, duration in suite_results],
            kind="esp32",
            suite=suite.id,
        )
    except Exception as e:
        print(
            f"run_esp32_regression: warning: could not record test stats: {e}",
            file=sys.stderr,
        )

    n_ok = sum(1 for _, rc, _ in suite_results if rc == 0)
    print(f"=== RESULT: {n_ok}/{len(files)} PASS ===")
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
