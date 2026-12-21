#!/usr/bin/env python3
"""Run every sims/picsim/*.jal test through sims/picsim_validate_engine.py.

Requires a built picsim tree (the fork carrying the 16F18857 model):
  PICSIM_DIR=/path/to/picsim python3 sims/run_picsim_regression.py
"""
import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--picsim", default=os.environ.get("PICSIM_DIR"))
    ap.add_argument("--compiler", default=str(ROOT / "bin" / "beta" / "jalv3-x86-64"))
    ap.add_argument("--fail-fast", action="store_true")
    ap.add_argument("tests", nargs="*")
    args = ap.parse_args()
    if not args.picsim:
        raise SystemExit("set --picsim DIR or PICSIM_DIR")
    tests = args.tests or sorted(str(p) for p in (ROOT / "sims" / "picsim").glob("*.jal"))
    if not tests:
        raise SystemExit("no tests found")
    failed = 0
    ran = 0
    results = []
    for t in tests:
        t0 = time.monotonic()
        r = subprocess.run([sys.executable, str(ROOT / "sims" / "picsim_validate_engine.py"),
                            t, "--picsim", args.picsim, "--compiler", args.compiler])
        duration = time.monotonic() - t0
        ran += 1
        failed += r.returncode != 0
        results.append((t, r.returncode == 0, duration))
        if r.returncode != 0 and args.fail_fast:
            print(f"fail-fast: stopping after {t}", file=sys.stderr)
            break
    try:
        unit_tests = str(ROOT / "unit-tests")
        if unit_tests not in sys.path:
            sys.path.insert(0, unit_tests)
        from test_stats import record_results

        record_results(results, kind="picsim", suite="16f18857")
    except Exception as e:
        print(
            f"run_picsim_regression: warning: could not record test stats: {e}",
            file=sys.stderr,
        )
    if ran == len(tests):
        print(f"{ran - failed}/{ran} passed")
    else:
        print(f"{ran - failed}/{ran} passed (fail-fast; {len(tests) - ran} not run)")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
