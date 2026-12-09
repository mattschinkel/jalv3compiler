#!/usr/bin/env python3
"""Pin: E1 INDIRECT/FRAME clearing (JALV2_ALIAS_DROPARG, after devirt).

The pass is default-off.  The pin asserts the clearing contract:

  * a procedure whose only address use was the dropped actual loses
    INDIRECT (the image shrinks) but keeps FRAME (E1 v1 does not clear it:
    the placement analyses predate the pass);
  * an address that is still taken (two-target device) is refused;
  * `pragma frame` and a reentrant procedure keep FRAME;
  * a program with no function values is untouched.

Usage: test_alias_e1.py [compiler]
Exit:  0 = every check passed, 1 = at least one failed.
"""
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_args = sys.argv[1:]
if len(_args) >= 2 and _args[0] == "--compiler":
    CC = _args[1]
elif len(_args) == 1:
    CC = _args[0]
else:
    CC = os.path.join(ROOT, "bin/beta/jalv3-x86-64")
INC = os.path.join(ROOT, "third_party/jallib/lib")

FIRED = """include 16f887

var volatile byte b

procedure dev_a'put(byte in x) is
   b = x
end procedure

procedure call_it(volatile byte out device) is
   device = 2
end procedure

dev_a = 7
call_it(dev_a)
"""

# Two possible device targets: the body still calls through the formal, so
# neither the formal nor either target's INDIRECT may be dropped.
REFUSED = """include 16f887

var volatile byte b

procedure dev_a'put(byte in x) is
   b = x
end procedure

procedure dev_b'put(byte in x) is
   b = x + 1
end procedure

procedure call_it(volatile byte out device) is
   device = 2
end procedure

call_it(dev_a)
call_it(dev_b)
"""

FRAME = FIRED.replace("   b = x\n", "   pragma frame\n   b = x\n")

REENTRANT = """include 16f887

var volatile byte b

procedure dev_a'put(byte in x) is
   b = x
end procedure

procedure call_it(volatile byte out device) is
   device = 2
end procedure

procedure _isr() is
   pragma interrupt
   dev_a = 3
end procedure

dev_a = 7
call_it(dev_a)
"""

PLAIN = """include 16f887

var volatile byte b

b = 1
forever loop
end loop
"""

fails = []


def ok(name):
    print("ok   " + name)


def fail(name, detail):
    print("FAIL " + name + ": " + detail)
    fails.append(name)


def compile_src(src, out, env_switch, extra=None, args=None):
    env = os.environ.copy()
    env.pop("JALV2_ALIAS_DEVIRT", None)
    env.pop("JALV2_ALIAS_DROPARG", None)
    env.pop("JALV2_ALIAS_DUMP", None)
    # the pins state both switches: unset now means ON
    env["JALV2_ALIAS_DEVIRT"] = "0"
    env["JALV2_ALIAS_DROPARG"] = "0" if env_switch is None else env_switch
    if extra:
        env.update(extra)
    jal = out + ".jal"
    with open(jal, "w") as f:
        f.write(src)
    r = subprocess.run(
        [CC, "-s", INC, "-asm", out + ".asm", "-hex", out + ".hex"]
        + (args or []) + [jal],
        capture_output=True, text=True, env=env, timeout=120,
    )
    log = r.stdout + r.stderr
    if r.returncode != 0 or "0 errors" not in log:
        return None, log
    with open(out + ".asm", errors="replace") as f:
        asm = f.read()
    with open(out + ".hex", errors="replace") as f:
        hexf = f.read()
    return (asm, hexf), log


def hex_bytes(text):
    n = 0
    for ln in text.splitlines():
        ln = ln.strip()
        if len(ln) >= 11 and ln[0] == ":" and ln[7:9] == "00":
            n += int(ln[1:3], 16)
    return n


def clear_names(log):
    return re.findall(r"# indirect clear: (\S+) \(frame kept\)", log)


def proc_has_frame(asm, name):
    return re.search(r"^;\s+" + re.escape(name) + r"\s+\S{5}\s+F", asm,
                     re.M) is not None


def main():
    if not os.path.isfile(CC):
        fail("compiler", CC + " not found")
        return finish()
    tmp = tempfile.mkdtemp(prefix="jalv2_e1-")
    try:
        # fired: _dev_a_put loses INDIRECT and the auto-set FRAME
        on, log = compile_src(FIRED, os.path.join(tmp, "fired_on"), "1",
                              {"JALV2_ALIAS_DUMP": "1"})
        off, logoff = compile_src(FIRED, os.path.join(tmp, "fired_off"), None)
        if on is None or off is None:
            fail("fired", "compile failed")
        else:
            names = clear_names(log)
            if not re.search(r"# indirect clear: 1 proc", log):
                fail("fired", "no procedure cleared")
            elif not any("dev_a_put" in n for n in names):
                fail("fired", "the single-target accessor was not cleared")
            elif hex_bytes(on[1]) >= hex_bytes(off[1]):
                fail("fired", "image did not shrink")
            else:
                ok("single-target actual: INDIRECT cleared")

        # refused: two targets keep the formal and the flags
        on, log = compile_src(REFUSED, os.path.join(tmp, "refused_on"), "1",
                              {"JALV2_ALIAS_DUMP": "1"})
        off, logoff = compile_src(REFUSED, os.path.join(tmp, "refused_off"),
                                  None)
        if on is None or off is None:
            fail("refused", "compile failed")
        elif not re.search(r"# indirect clear: 0 proc", log):
            fail("refused", "a still-taken address was cleared")
        elif on[1] != off[1]:
            fail("refused", "image changed")
        else:
            ok("two-target device: address still taken, flags kept")

        # pragma frame: INDIRECT clears, FRAME survives
        on, log = compile_src(FRAME, os.path.join(tmp, "frame_on"), "1",
                              {"JALV2_ALIAS_DUMP": "1"},
                              ["-debug=compiler"])
        if on is None:
            fail("pragma frame", "compile failed")
        elif not any("dev_a_put" in n for n in clear_names(log)):
            fail("pragma frame", "INDIRECT was not cleared")
        elif not proc_has_frame(on[0], "_dev_a_put"):
            fail("pragma frame", "FRAME was cleared")
        else:
            ok("pragma frame survives the INDIRECT clear")

        # reentrant: INDIRECT clears, FRAME survives
        on, log = compile_src(REENTRANT, os.path.join(tmp, "reent_on"), "1",
                              {"JALV2_ALIAS_DUMP": "1"},
                              ["-debug=compiler"])
        if on is None:
            fail("reentrant", "compile failed")
        elif not any("dev_a_put" in n for n in clear_names(log)):
            fail("reentrant", "INDIRECT was not cleared")
        elif not proc_has_frame(on[0], "_dev_a_put"):
            fail("reentrant", "reentrant FRAME was cleared")
        else:
            ok("reentrant FRAME survives the INDIRECT clear")

        # no function values: nothing to clear, image identical
        on, log = compile_src(PLAIN, os.path.join(tmp, "plain_on"), "1",
                              {"JALV2_ALIAS_DUMP": "1"})
        off, logoff = compile_src(PLAIN, os.path.join(tmp, "plain_off"), None)
        if on is None or off is None:
            fail("plain", "compile failed")
        elif not re.search(r"# indirect clear: 0 proc", log):
            fail("plain", "cleared a procedure with no address use")
        elif on[1] != off[1]:
            fail("plain", "image changed with no address use")
        else:
            ok("no address use: untouched")
    finally:
        for n in os.listdir(tmp):
            try:
                os.remove(os.path.join(tmp, n))
            except OSError:
                pass
        os.rmdir(tmp)
    return finish()


def finish():
    if fails:
        print("RESULT: FAIL (%d)" % len(fails))
        return 1
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
