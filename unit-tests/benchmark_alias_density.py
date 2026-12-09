#!/usr/bin/env python3
"""E3: pointer-dense density benchmark for the Phase 3 (data-alias) gate.

Compiles a pointer-dense sample set with JALV2_ALIAS_DUMP=1 and sums the
four counts the points-to probe reports, so the Phase 3 build decision is
one measurement from one harness:

  density = (dead-store candidates + load-after-store candidates)
          / (pointer stores + pointer loads)

Phase 3 is built only when density >= 10% (the umbrella's gate C bar);
below that the item closes with the number and this benchmark stays as the
pointer-codegen regression anchor.

Usage: benchmark_alias_density.py --compiler PATH [--glob GLOB ...]
Exit:  0 = counted (prints the density); the gate decision is advisory.
"""
import argparse
import glob
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INC = "demo_lib;third_party/jallib/lib;sims/shared"
DEFAULT_GLOBS = [
    "sims/gpsim/*ptr*.jal",
    "sims/gpsim/*pointer*.jal",
    "sims/picsim/*ptr*.jal",
    "sims/picsim/*pointer*.jal",
    "demo_sample/*ptr*.jal",
    "demo_sample/*pointer*.jal",
]

DEREF = re.compile(
    r"# deref sites: (\d+) store\(s\) .*?, (\d+) load\(s\)")
CAND = re.compile(
    r"# candidates: (\d+) dead store\(s\), (\d+) load\(s\) after store")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--glob", action="append", default=[])
    a = ap.parse_args()

    globs = a.glob or DEFAULT_GLOBS
    samples = []
    for g in globs:
        samples.extend(sorted(glob.glob(os.path.join(ROOT, g))))
    samples = sorted(set(samples))
    if not samples:
        print("no pointer-dense samples matched")
        return 1

    stores = loads = dead = las = 0
    counted = 0
    for s in samples:
        # measure the source-level pointer surface: the pass defaults on
        # now, and rewriting/removing before the dump would change the
        # denominator the Phase 3 gate was set against
        env = dict(os.environ, JALV2_ALIAS_DUMP="1",
                   JALV2_ALIAS_DEVIRT="0", JALV2_ALIAS_DROPARG="0")
        r = subprocess.run(
            [a.compiler, "-s", INC, "-no-codfile",
             "-asm", os.devnull, "-hex", os.devnull, s],
            capture_output=True, text=True, env=env, cwd=ROOT)
        out = r.stdout + r.stderr
        m1 = DEREF.search(out)
        m2 = CAND.search(out)
        if not m1 or not m2:
            continue
        stores += int(m1.group(1))
        loads += int(m1.group(2))
        dead += int(m2.group(1))
        las += int(m2.group(2))
        counted += 1

    total = stores + loads
    cand = dead + las
    density = (100.0 * cand / total) if total else 0.0
    print("pointer-dense samples counted: %d" % counted)
    print("pointer stores: %d, pointer loads: %d (accesses %d)"
          % (stores, loads, total))
    print("candidates: %d dead-store, %d load-after-store (total %d)"
          % (dead, las, cand))
    print("density: %.1f%%  (Phase 3 gate: >= 10%% builds)" % density)
    print("Phase 3: %s"
          % ("BUILD" if density >= 10.0 else "CLOSED (below 10%)"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
