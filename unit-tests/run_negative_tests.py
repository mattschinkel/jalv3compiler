#!/usr/bin/env python3
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
"""Unified negative-test table: compile-error assertions (SDCC survey item 8).

Each entry pins a .jal file under unit-tests/negative/ that MUST fail to
compile, with a required substring of the diagnostic.  This
institutionalizes what the per-fix scripts asserted one at a time
(SDCC survey: "diagnostics are recorded, never asserted").

Run:
  python3 unit-tests/run_negative_tests.py [--compiler ./bin/beta/jalv3-x86-64] [--jobs 8]

Exit 0 iff every entry fails to compile with its expected diagnostic.
Compile-only -- no simulator, safe at any gate level.
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
DEFAULT_COMPILER = os.path.join(ROOT, "bin", "beta", "jalv3-x86-64")
_REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIBS = f"{_REPO}/demo_lib;{_REPO}/third_party/jallib/lib"

# (file, required diagnostic substring).  Substrings match the first
# diagnostic line's message text; keep them tight enough to pin the
# semantic error, loose enough to survive line-number drift.
TABLE = [
    ("hex_bin_call_reserved.jal",
     ["'hex' is reserved for the text cast (a called name is always the cast)"]),
    ("task_var_classic.jal",
     ["variables cannot be declared inside a task body on this target"]),
    ("task_var_out_of_order.jal",
     ["optional parameters must come after all required parameters"]),
    ("task_default_not_const.jal",
     ["default must be a constant expression"]),
    ("task_default_on_out.jal",
     ["(got 'default')"]),
    ("mb_over_ceiling.jal",
     ["exceeds total available memory space",
      "Array of 'big' (4094 bytes)"]),
    ("fixed_str_overflow.jal",
     ["string literal is 17 characters but the fixed-string parameter's capacity is 16"]),
    ("ptr_subscript_scalar.jal",
     ["subscript on data pointer requires pointer-to-array"]),
    ("proc_ptr_needs_call.jal",
     ["Procedure pointer requires call syntax"]),
    ("cast_byte_of_string.jal",
     ["cannot cast a string to a numeric type"]),
    ("const_to_out.jal",
     ["type mismatch"]),
    ("whereis_runtime_subscript.jal",
     ["WHEREIS() of a runtime subscript is not supported"]),
    ("pragma_string_heap_removed.jal",
     ["pragma string heap was removed",
      "dynamic string storage requires `pragma target string_heap_size"]),
    ("string_heap_missing.jal",
     ["dynamic string storage requires `pragma target string_heap_size"]),
    # pointer-signature enforcement (recovered from the retired
    # scripts/run_pointer_negative_tests.py; its compilertest case
    # directory was never committed and was lost)
    ("ptr_sig_out_bound_to_in.jal",
     ["type mismatch"]),
    ("ptr_sig_inout_bound_to_in.jal",
     ["type mismatch"]),
    ("ptr_fn_return_mismatch.jal",
     ["type mismatch"]),
    ("ptr_fn_call_too_few.jal",
     ["Too few parameters"]),
    ("ptr_const_write.jal",
     ["cannot assign or modify through pointer to const data"]),
    ("byref_is_pointer_removed.jal",
     ['"_is_pointer" not defined']),
    ("byref_is_needs_argument.jal",
     ["requires a value as its argument"]),
    ("byref_is_call_rejected.jal",
     ["takes a value name, not a call or subscript"]),
    ("byref_string_moved.jal",
     ["cannot pass the string s by reference"]),
    ("const_in_write.jal",
     ["cannot pass the const array k to a formal the callee writes through"]),
    ("const_byref_write.jal",
     ["cannot pass the const array k to a formal the callee writes through"]),
    ("const_overlay_write.jal",
     ["cannot pass the const array k to a formal the callee writes through"]),
    ("const_passon_write.jal",
     ["cannot pass the const array k to a formal the callee writes through"]),
    ("const_passon_in_write.jal",
     ["cannot pass the const array k to a formal the callee writes through"]),
    ("ptr_arr_bound_to_scalar.jal",
     ["type mismatch"]),
    # pointer syntax safety (2026-11-03): callable callee, slot binding,
    # bit/record pointees, array-pointer bare store, bind ordering, and
    # malformed dimensions
    ("ptr_call_data.jal",
     ["expression is not callable", "is a data pointer"]),
    ("ptr_call_array.jal",
     ["expression is not callable", "is a data pointer"]),
    ("ptr_call_string.jal",
     ["expression is not callable", "is a data pointer"]),
    ("ptr_call_byte.jal",
     ["expression is not callable"]),
    ("ptr_call_proc_array_no_index.jal",
     ["procedure pointer array requires an index"]),
    ("ptr_slot_bind_pointer.jal",
     ["cannot bind pointer"]),
    ("ptr_bit_pointee.jal",
     ["pointer to a bit is not supported"]),
    ("ptr_bit_array_pointee.jal",
     ["pointer to a bit is not supported"]),
    ("ptr_array_bare_store.jal",
     ["Cannot assign number to array"]),
    ("ptr_use_before_bind.jal",
     ["is used before it is bound"]),
    ("ptr_use_before_bind_array.jal",
     ["is used before any element is bound"]),
    ("ptr_copy_before_bind.jal",
     ["is used before it is bound"]),
    ("ptr_dim_float.jal",
     ["dimension must be an integer constant"]),
    ("ptr_dim_open.jal",
     ["open dimension '[]' is not valid for a pointer pointee"]),
    ("ptr_dim_huge.jal",
     ["dimension is too large for this target's address space"]),
    ("ptr_string_open_dim.jal",
     ["string capacity is written `string*N`; array dimensions go after the name"]),
    ("string_bracket_capacity.jal",
     ["string capacity is written `string*N`; array dimensions go after the name"]),
    ("string_var_open_dim.jal",
     ["string capacity is written `string*N`; array dimensions go after the name"]),
    ("string_const_width.jal",
     ["constant string length 3 does not match its declared width 8"]),
    ("string_const_array_width.jal",
     ["constant string length 6 does not match its declared width 3"]),
    ("string_const_array_runtime_index.jal",
     ["12-bit core: this string operation needs indirect addressing"]),
    ("string_const_array_runtime_fixed_formal.jal",
     ["runtime-indexed ragged string cannot be passed to a fixed string formal; use a constant element index"]),
    ("string_const_array_runtime_out_formal.jal",
     ["a runtime-indexed ragged string is read-only and cannot be passed to an out or in out formal"]),
    ("string_const_array_whole_use.jal",
     ["a ragged constant string array cannot be used as a whole; index one element"]),
    ("string_width_zero.jal",
     ["a fixed string needs a capacity of at least one byte"]),
    ("ptr_record_pointee.jal",
     ["pointer to a record is not supported"]),
    ("ptr_function_no_return.jal",
     ["function pointer requires a return type"]),
    # native bit-array bounds (recovered from the retired
    # scripts/run_bit_array_negative_tests.py; the const-initializer
    # variant only WARNS "more initializers than expected" in the
    # current compiler and is not pinned here)
    ("bita_const_index_oob.jal",
     ["subscript out of range"]),
    ("bita_formal_index_oob.jal",
     ["subscript out of range"]),
    # PIC32MX MVEC table is 64 x 32 bytes (vector index 0..63)
    ("mx_mvec_vector_64.jal",
     ["PIC32MX multi-vector table has 64 entries",
      "out of range (0..63)"]),
    # for-loop counts the counter can never reach (fix_for_loop_count_range;
    # before, the loop-exit relation folded "always FALSE" and everything
    # after the never-exiting loop was silently dead-eliminated)
    ("for_count_byte_overflow.jal",
     ["loop count 300 doesn't fit the loop variable (max 255)"]),
    ("for_count_signed_overflow.jal",
     ["loop count 130 doesn't fit the loop variable (max 127)"]),
    ("for_count_word_overflow.jal",
     ["loop count 70000 doesn't fit the loop variable (max 65535)"]),
]


def compile_one(compiler, path):
    """Return (summary_errors, full_output)."""
    try:
        r = subprocess.run([compiler, "-s", LIBS, "-no-codfile", path],
                           capture_output=True, text=True, timeout=60)
        out = r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return -1, "TIMEOUT"
    m = re.findall(r"(\d+) errors?", out)
    errs = int(m[-1]) if m else -1
    return errs, out


def check_entry(compiler, workdir, entry):
    fname, wants = entry
    path = os.path.join(HERE, "negative", fname)
    if not os.path.exists(path):
        return (fname, False, "file not found")
    errs, out = compile_one(compiler, path)
    if errs < 1:
        return (fname, False, f"compiled clean ({errs} errors) — expected a failure")
    missing = [w for w in wants if w not in out]
    if missing:
        first = next((l for l in out.splitlines()
                      if re.match(r"^\S", l) and ":" in l), out[:200])
        return (fname, False,
                f"diagnostic missing {missing!r}; got: {first[:160]}")
    return (fname, True, f"{errs} errors, {len(wants)} diagnostic(s) pinned")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", default=DEFAULT_COMPILER)
    ap.add_argument("--jobs", type=int, default=4)
    args = ap.parse_args()

    workdir = tempfile.mkdtemp(prefix="jal_negative_")

    entries = []
    for key, want in TABLE:
        entries.append((key, want))

    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
        results = list(ex.map(lambda e: check_entry(args.compiler, workdir, e),
                              entries))

    fails = 0
    for key, ok, msg in results:
        print(f"{'ok  ' if ok else 'FAIL'} {key}: {msg}")
        fails += 0 if ok else 1
    print(f"----\n{len(results) - fails}/{len(results)} negative assertions hold")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
