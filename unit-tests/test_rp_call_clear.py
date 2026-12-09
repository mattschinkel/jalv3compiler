#!/usr/bin/env python3
"""Classic 14-bit RP exit-clear convention (`JALV2_RP_CALL_CLEAR`) pin.

Pins the shapes protected by docs/fixes/2026/fix_classic_rp_call_clear_20261127.md:

  1. with the switch on the image changes (the feature is live, not dead code);
  2. the float-divide normalization blocks survive.  The reachability walk
     treats `btfsc/btfss; return` as a conditional return and must look
     through the exit clears; when it did not, DCE dropped 895 instructions
     of `16f887_float_math` (the `addlw 233` denormal arms) and the image
     silently shrank 22%;
  3. the switch removes selects on a call-heavy program instead of adding any.

The witness is `demo_sample/16f887_float_math.jal`
(classic 14-bit, float divide + print).  At the fix: 2,378 -> 1,571 selects
corpus-wide; this sample 207 -> 139 with both `addlw 233` still present.

Usage: python3 unit-tests/test_rp_call_clear.py [--compiler PATH]
Exit 0 = all checks pass.

Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB = os.path.join(ROOT, "third_party", "jallib", "lib")
SAMPLE = os.path.join(ROOT, "demo_sample", "16f887_float_math.jal")

SELECT_RE = re.compile(r"^\s+data(lo|hi)_(set|clr)\b")
# one instruction of each float-divide denormal arm (see pic_opfn.c)
MARKERS = ("addlw    233", "addlw    23")


def compile_one(cc, out_dir, tag, env_extra):
    asm = os.path.join(out_dir, tag + ".asm")
    hexf = os.path.join(out_dir, tag + ".hex")
    log = os.path.join(out_dir, tag + ".log")
    env = dict(os.environ)
    env.pop("JALV2_RP_CALL_CLEAR", None)
    env.update(env_extra)
    cmd = [cc, "-s", LIB, "-asm", asm, "-hex", hexf, SAMPLE]
    with open(log, "w") as fh:
        rc = subprocess.call(cmd, stdout=fh, stderr=subprocess.STDOUT, env=env)
    text = open(log, errors="ignore").read()
    return rc, asm, hexf, text


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler",
                    default=os.path.join(ROOT, "bin", "beta", "jalv3-x86-64"))
    args = ap.parse_args()
    cc = os.path.abspath(args.compiler)
    fails = []

    if not os.path.isfile(SAMPLE):
        print("FAIL rp_call_clear: missing %s" % SAMPLE)
        return 1

    tmp = tempfile.mkdtemp(prefix="rp_call_clear_")
    # the switch is default-on; =0 is the opt-out the pin compares against
    rc_off, asm_off, hex_off, log_off = compile_one(
        cc, tmp, "off", {"JALV2_RP_CALL_CLEAR": "0"})
    rc_on, asm_on, hex_on, log_on = compile_one(cc, tmp, "on", {})

    for tag, rc, log in (("off", rc_off, log_off), ("on", rc_on, log_on)):
        if rc != 0 or "0 errors" not in log:
            fails.append("%s: compile failed (rc=%s)" % (tag, rc))

    if not fails:
        if open(hex_off, "rb").read() == open(hex_on, "rb").read():
            fails.append("image identical with the switch on: feature is dead")

        off_lines = open(asm_off, errors="ignore").read().splitlines()
        on_lines = open(asm_on, errors="ignore").read().splitlines()

        for tag, lines in (("off", off_lines), ("on", on_lines)):
            for marker in MARKERS:
                if not any(marker in ln for ln in lines):
                    fails.append(
                        "%s: float-divide block %r missing "
                        "(reachability walk dropped the body)" % (tag, marker))

        sel_off = sum(1 for ln in off_lines if SELECT_RE.match(ln))
        sel_on = sum(1 for ln in on_lines if SELECT_RE.match(ln))
        if sel_on >= sel_off:
            fails.append("select count did not drop with the switch on: "
                         "%d -> %d" % (sel_off, sel_on))
        print("witness: %d/%d select macros (off/on)"
              % (sel_off, sel_on))

    if fails:
        for f in fails:
            print("FAIL " + f)
        print("FAIL rp_call_clear (%d checks)" % len(fails))
        return 1
    print("PASS rp_call_clear (6 checks)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
