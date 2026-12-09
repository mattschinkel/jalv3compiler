#!/usr/bin/env python3
"""Pin: JALV2_ALIAS_DROPARG runs on the 32-bit back ends (gate lifted).

The pass was classic-only (2/3-byte pointers) while the ESP32 allocator
overlap was open.  That gate is lifted; this pin proves the pass now runs
on ESP32 by compiling a body sample with the switch on and asserting the
`# droparg: N param(s) dropped` dump reports N > 0.

Usage: witness_esp32_droparg.py --compiler PATH
Exit:  0 = pass runs on ESP32, 1 = gated off (or compile failed).
"""
import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SAMPLE = os.path.join(ROOT, "sims", "esp32", "esp32_body_serial_tx.jal")
INC = "demo_lib;third_party/jallib/lib;sims/shared"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    a = ap.parse_args()
    env = dict(os.environ, JALV2_ALIAS_DROPARG="1", JALV2_ALIAS_DUMP="1")
    r = subprocess.run(
        [a.compiler, "-s", INC, "-no-codfile",
         "-asm", os.devnull, "-hex", os.devnull, SAMPLE],
        capture_output=True, text=True, env=env, cwd=ROOT)
    m = re.search(r"# droparg: (\d+) param\(s\) dropped", r.stdout + r.stderr)
    n = int(m.group(1)) if m else 0
    if n > 0:
        print("droparg active on ESP32: %d params dropped" % n)
        return 0
    print("droparg gated off on ESP32 (0 dropped)")
    return 1


if __name__ == "__main__":
    sys.exit(main())
