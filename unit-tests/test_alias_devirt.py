#!/usr/bin/env python3
"""Pin: singleton function-value devirtualization (JALV2_ALIAS_DEVIRT).

The pass is default-off.  This pin asserts both sides of the contract:

  * the switch is reported by `-v`;
  * a singleton device call loses its indirect branch and gains a direct
    call (image changes);
  * a pointer re-bound to two devices is refused (image unchanged);
  * a program with no indirect calls is untouched;
  * `=0` behaves like unset.

Usage: test_alias_devirt.py [compiler]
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

var byte b

procedure dev_a'put(byte in x) is
   b = x
end procedure

procedure call_it(volatile byte out device) is
   device = 1
end procedure

call_it(dev_a)
"""

REFUSED = FIRED.replace(
    "call_it(dev_a)\n",
    """procedure dev_b'put(byte in x) is
   b = x + 1
end procedure

call_it(dev_a)
call_it(dev_b)
""",
)

PLAIN = """include 16f887

var byte b

b = 1
forever loop
end loop
"""

# A pseudo-variable getter: its synthesized accessor proc carries no
# LABEL_FLAG_DEFINED, so the pass must prove the body through PROC_ENTER
# before rewriting.  (The put case above takes the flag path.)
GETTER = """include 16f887

var byte b

function dev_g'get() return byte is
   return 7
end function

procedure read_it(volatile byte in device) is
   b = device
end procedure

read_it(dev_g)
"""

# A scalar call-only formal (E2): `x` is never read or written in the body,
# so the argument is dropped from the call; the formal's storage stays as a
# hole (see the 16f877_24lc256 layout pin below).
SCALAR_FIRED = """include 16f887

var volatile byte a = 3
var volatile byte b
var volatile byte z = 5

procedure sink(byte in x, byte in y) is
   b = z + y
end procedure

sink(a, 9)
"""

# Same shape, but the formal is read: removal must refuse.
SCALAR_REFUSED = SCALAR_FIRED.replace("b = z + y", "b = x + y")

# A nested procedure reads the enclosing procedure's formal (JAL closure):
# the use scan must count it, or the argument is dropped and `inner` reads
# an uninitialized slot.
NESTED_CAPTURE = """include 16f887

var volatile byte b

procedure outer(byte in n) is
   procedure inner(byte in x) is
      b = x + n
   end procedure
   inner(4)
end procedure

outer(10)
"""

# A tail transfer keeps the callee's actuals on a GOTO command
# (cmd_opt_tail_return), so a formal passed through one is still used.
TAIL_PASS = """include 16f887

var volatile byte r

function inc(byte in a) return byte is
   return a + 1
end function

function tail(byte in a) return byte is
   return inc(a)
end function

r = tail(7)
"""

# A call whose return slot is an out formal writes that formal.  The use
# scan must count branch parameter 0 (the return slot); otherwise the
# formal is dropped and the caller stops copying the value out.
OUT_RETURN = """include 16f887

var volatile byte target
var volatile byte seen

function getval() return byte is
   return 0x42
end function

procedure sink(byte out outv) is
   outv = getval()
end procedure

sink(target)
seen = target
"""

# An `at` slice of a formal (`var byte lo at w`) is an alias whose master
# is the formal; the accessor bodies split word parameters this way.
SLICE_ALIAS = """include 16f887

var volatile byte b

procedure p(word in w) is
   var byte lo at w
   b = lo
end procedure

p(0x1234)
"""

fails = []


def ok(name):
    print("ok   " + name)


def fail(name, detail):
    print("FAIL " + name + ": " + detail)
    fails.append(name)


def compile_src(src, out, env_switch, extra=None, no_env=False):
    env = os.environ.copy()
    env.pop("JALV2_ALIAS_DEVIRT", None)
    env.pop("JALV2_ALIAS_DROPARG", None)
    env.pop("JALV2_ALIAS_DUMP", None)
    if not no_env:
        # the pins always state both switches: unset now means ON
        env["JALV2_ALIAS_DEVIRT"] = "0" if env_switch is None else env_switch
        env["JALV2_ALIAS_DROPARG"] = "0"
    if extra:
        env.update(extra)
    r = subprocess.run(
        [CC, "-s", INC, "-asm", out + ".asm", "-hex", out + ".hex", src],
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


def indirect_ct(asm):
    return len(re.findall(r"(?:call|goto)\s+l__pic_indirect", asm))


def hex_bytes(text):
    n = 0
    for ln in text.splitlines():
        ln = ln.strip()
        if len(ln) >= 11 and ln[0] == ":" and ln[7:9] == "00":
            n += int(ln[1:3], 16)
    return n


def main():
    if not os.path.isfile(CC):
        fail("compiler", CC + " not found")
        return finish()

    tmp = tempfile.mkdtemp(prefix="jalv2_devirt-")
    try:
        feat = subprocess.run([CC, "-v"], capture_output=True, text=True,
                              timeout=60)
        ftext = feat.stdout + feat.stderr
        # the env switches are internal test/diagnostic knobs: they are
        # not advertised as user options
        for sw in ("JALV2_ALIAS_DEVIRT", "JALV2_ALIAS_DROPARG"):
            if sw in ftext:
                fail("-v switch privacy", sw + " is advertised in -v")
            else:
                ok("-v keeps " + sw + " private")

        for name, src, expect_change in (
            ("fired", FIRED, True),
            ("refused", REFUSED, False),
            ("plain", PLAIN, False),
        ):
            jal = os.path.join(tmp, name + ".jal")
            with open(jal, "w") as f:
                f.write(src)
            off, log = compile_src(jal, os.path.join(tmp, name + "_off"), None)
            if off is None:
                fail(name + " (off compile)", log.splitlines()[-1:])
                continue
            on, log = compile_src(jal, os.path.join(tmp, name + "_on"), "1")
            if on is None:
                fail(name + " (on compile)", log.splitlines()[-1:])
                continue

            if expect_change:
                if indirect_ct(off[0]) < 1:
                    fail(name + " off", "no indirect branch in the off image")
                elif indirect_ct(on[0]) != 0:
                    fail(name + " on", "indirect branch survived devirtualization")
                elif not re.search(r"(?:call|goto)\s+l__dev_a_put", on[0]):
                    fail(name + " on", "no direct call to the singleton target")
                elif on[1] == off[1]:
                    fail(name + " on", "image did not change")
                else:
                    ok(name + " devirtualizes (indirect %d -> 0, image changed)"
                       % indirect_ct(off[0]))
            else:
                if on[1] != off[1]:
                    fail(name, "image changed but must not")
                elif indirect_ct(on[0]) != indirect_ct(off[0]):
                    fail(name, "indirect branch count changed but must not")
                else:
                    ok(name + " untouched (indirect %d)" % indirect_ct(off[0]))

        # getter pseudo-var (undefined-label path)
        jal = os.path.join(tmp, "getter.jal")
        with open(jal, "w") as f:
            f.write(GETTER)
        off, log = compile_src(jal, os.path.join(tmp, "getter_off"), None)
        if off is None:
            fail("getter (off compile)", log.splitlines()[-1:])
        else:
            on, log = compile_src(jal, os.path.join(tmp, "getter_on"), "1")
            if on is None:
                fail("getter (on compile)", log.splitlines()[-1:])
            elif indirect_ct(off[0]) < 1:
                fail("getter off", "no indirect branch in the off image")
            elif indirect_ct(on[0]) != 0:
                fail("getter on", "accessor call survived devirtualization")
            elif on[1] == off[1]:
                fail("getter on", "image did not change")
            else:
                ok("getter devirtualizes (undefined-label path)")

        # drop-argument: the devirtualized parameter disappears entirely
        jal = os.path.join(tmp, "fired.jal")
        on, log = compile_src(jal, os.path.join(tmp, "fired_on"), "1")
        arg, log = compile_src(jal, os.path.join(tmp, "fired_arg"), None,
                               {"JALV2_ALIAS_DROPARG": "1"})
        if on is None or arg is None:
            fail("droparg", "compile failed")
        elif indirect_ct(arg[0]) != 0:
            fail("droparg", "indirect branch survived")
        elif re.search(r"_device_put\b", arg[0]):
            fail("droparg", "the dropped argument still appears in the image")
        elif hex_bytes(arg[1]) >= hex_bytes(on[1]):
            fail("droparg", "image did not shrink over devirtualization")
        else:
            ok("droparg drops the argument (%d -> %d bytes)"
               % (hex_bytes(on[1]), hex_bytes(arg[1])))

        # E2: a scalar call-only formal is dropped, but its storage is kept
        # as a hole so the layout of every other variable is unchanged
        jal = os.path.join(tmp, "scalar.jal")
        with open(jal, "w") as f:
            f.write(SCALAR_FIRED)
        off, log = compile_src(jal, os.path.join(tmp, "scalar_off"), None)
        on, log = compile_src(jal, os.path.join(tmp, "scalar_on"), None,
                              {"JALV2_ALIAS_DROPARG": "1",
                               "JALV2_ALIAS_DUMP": "1"})
        if off is None or on is None:
            fail("scalar droparg", "compile failed")
        elif not re.search(r"# droparg remove: sink\[1\] x\b", log):
            fail("scalar droparg", "call-only formal was not dropped")
        elif hex_bytes(on[1]) > hex_bytes(off[1]):
            fail("scalar droparg", "image grew after the drop")
        else:
            ok("droparg drops a scalar call-only formal")

        jal = os.path.join(tmp, "scalar_refused.jal")
        with open(jal, "w") as f:
            f.write(SCALAR_REFUSED)
        off, log = compile_src(jal, os.path.join(tmp, "scalar_ref_off"), None)
        on, log = compile_src(jal, os.path.join(tmp, "scalar_ref_on"), None,
                              {"JALV2_ALIAS_DROPARG": "1",
                               "JALV2_ALIAS_DUMP": "1"})
        if off is None or on is None:
            fail("scalar refused", "compile failed")
        elif re.search(r"# droparg remove: sink\[1\]", log):
            fail("scalar refused", "a read formal was dropped")
        elif on[1] != off[1]:
            fail("scalar refused", "image changed")
        else:
            ok("droparg refuses a scalar formal that is read")

        # a nested proc reads the enclosing formal: the argument and its
        # staging must survive (pre-fix the formal was dropped as dead)
        jal = os.path.join(tmp, "nested.jal")
        with open(jal, "w") as f:
            f.write(NESTED_CAPTURE)
        on, log = compile_src(jal, os.path.join(tmp, "nested_on"), None,
                              {"JALV2_ALIAS_DROPARG": "1",
                               "JALV2_ALIAS_DUMP": "1"})
        if on is None:
            fail("nested capture", "compile failed")
        elif re.search(r"# droparg remove: outer\[1\]", log):
            fail("nested capture", "a formal read by a nested proc was dropped")
        elif not re.search(r"movwf\s+v___n_\d+", on[0]):
            fail("nested capture", "the enclosing formal is not staged")
        else:
            ok("droparg keeps a formal captured by a nested procedure")

        # a tail transfer is a GOTO that still passes the actuals; the
        # formal it feeds must not be treated as dead
        jal = os.path.join(tmp, "tail.jal")
        with open(jal, "w") as f:
            f.write(TAIL_PASS)
        on, log = compile_src(jal, os.path.join(tmp, "tail_on"), None,
                              {"JALV2_ALIAS_DROPARG": "1",
                               "JALV2_ALIAS_DUMP": "1"})
        if on is None:
            fail("tail pass-on", "compile failed")
        elif re.search(r"# droparg remove: tail\[1\]", log):
            fail("tail pass-on", "the tail-transferred formal was dropped")
        elif len(re.findall(r"movwf\s+v___a_\d+", on[0])) < 2:
            fail("tail pass-on", "a tail-transferred argument is not staged")
        else:
            ok("droparg keeps a formal passed through a tail transfer")

        # a call's return slot is parameter 0; when it writes an out formal,
        # the formal is live and the caller must still copy the value out
        jal = os.path.join(tmp, "out_return.jal")
        with open(jal, "w") as f:
            f.write(OUT_RETURN)
        on, log = compile_src(jal, os.path.join(tmp, "out_return_on"), None,
                              {"JALV2_ALIAS_DUMP": "1"}, no_env=True)
        if on is None:
            fail("out return slot", "compile failed")
        elif re.search(r"# droparg remove: sink\[1\]", log):
            fail("out return slot", "the out formal was dropped")
        elif not re.search(r"call\s+l_sink\s*\n\s*movwf\s+v_target", on[0]):
            fail("out return slot", "the caller no longer copies the out value")
        else:
            ok("droparg keeps an out formal written by a call return slot")

        # a use through an alias/slice of the formal is still a use
        jal = os.path.join(tmp, "slice.jal")
        with open(jal, "w") as f:
            f.write(SLICE_ALIAS)
        on, log = compile_src(jal, os.path.join(tmp, "slice_on"), None,
                              {"JALV2_ALIAS_DROPARG": "1",
                               "JALV2_ALIAS_DUMP": "1"})
        if on is None:
            fail("slice alias", "compile failed")
        elif re.search(r"# droparg remove: p\[1\]", log):
            fail("slice alias", "a formal read through an alias was dropped")
        elif not re.search(r"movwf\s+v___w_\d+", on[0]):
            fail("slice alias", "the aliased formal is not staged")
        else:
            ok("droparg keeps a formal read through an alias")

        # layout guard: dropping parameters must not move the surviving
        # variables (they keep their bank); the fixture still drops a formal
        jal = os.path.join(tmp, "layout.jal")
        with open(jal, "w") as f:
            f.write(SCALAR_FIRED)
        off, log = compile_src(jal, os.path.join(tmp, "layout_off"), None)
        on, log = compile_src(jal, os.path.join(tmp, "layout_on"), None,
                              {"JALV2_ALIAS_DROPARG": "1",
                               "JALV2_ALIAS_DUMP": "1"})
        if off is None or on is None:
            fail("layout guard", "compile failed")
        else:
            def equ_map(asm):
                return sorted(re.findall(r"^(\S+\s+EQU\s+\S+)", asm, re.M))

            if equ_map(off[0]) != equ_map(on[0]):
                fail("layout guard", "the dropped parameters moved variables")
            elif not re.search(r"# droparg remove:", log):
                fail("layout guard", "the sample dropped nothing")
            else:
                ok("droparg keeps the surviving variable layout")


        # the shipped default (no env at all) is the drop-arg bundle:
        # it must equal an explicit DROPARG=1 build and be smaller than the
        # both-off build, with the dump reporting removals
        jal = os.path.join(tmp, "fired.jal")
        dflt, log = compile_src(jal, os.path.join(tmp, "fired_default"), None,
                                {"JALV2_ALIAS_DUMP": "1"}, no_env=True)
        bundle, _ = compile_src(jal, os.path.join(tmp, "fired_bundle"), None,
                                {"JALV2_ALIAS_DROPARG": "1"})
        off, _ = compile_src(jal, os.path.join(tmp, "fired_off3"), None)
        if dflt is None or bundle is None or off is None:
            fail("default", "compile failed")
        elif dflt[1] != bundle[1]:
            fail("default", "no-env build differs from DROPARG=1")
        elif hex_bytes(dflt[1]) >= hex_bytes(off[1]):
            fail("default", "the default did not shrink the image")
        elif not re.search(r"# droparg remove:", log):
            fail("default", "the default build dropped nothing")
        else:
            ok("the default is the drop-arg bundle")

        # both =0 opts out to the old output
        zero, log = compile_src(jal, os.path.join(tmp, "fired_zero"), "0",
                                {"JALV2_ALIAS_DUMP": "1"})
        if zero is None:
            fail("=0 opt-out", "compile failed")
        elif re.search(r"# droparg remove:", log):
            fail("=0 opt-out", "the pass still runs with both =0")
        elif zero[1] != off[1]:
            fail("=0 opt-out", "image differs from the both-off build")
        else:
            ok("both =0 opt out to the old output")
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
