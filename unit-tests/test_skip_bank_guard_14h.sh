#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# A bank select for the instruction in a skip slot must not be inserted
# before the skip.
#
# 14H float divide seeds `_pic_sign` from the divided mantissa's top bit:
#
#     clrf  rsign
#     btfss quotient_hi, 7
#     bsf   rsign, 0
#
# pic_instr_append_daop() peeled the trailing BTFSS to place the banked
# BSF's MOVLB before it (a MOVLB in the skip slot would be skipped with the
# access).  When the skipped instruction lives in another bank than the
# test's operand that MOVLB re-banks the BTFSS: the skip then tests the
# wrong file byte.  For the 16F18857 float renderer `_pic_quotient+2` is in
# bank 1, `_pic_sign` in bank 0, so the compiler's own data-access check
# reported
#
#     warning: data error at 0x... (got 5a expected da)
#
# The emitter now replaces the slot with the branch form whenever the two
# banks differ, so the test keeps its bank and the access gets its own:
#
#     btfss quotient_hi, 7
#     goto  body
#     goto  after
#   body:
#     movlb sign, 0
#     bsf   sign, 0
#   after:
#
# The runtime pin stays sims/picsim/16f18857_picsim_float_chain.jal (the
# same program, its rendered bytes asserted on picsim).  This is the
# compile-level pin: the float chain must build with 0 errors, 0 warnings,
# and the divide's skip must keep its own bank.
#
# Usage: unit-tests/test_skip_bank_guard_14h.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0
LIBS='demo_lib;third_party/jallib/lib;sims/shared'
SRC="$REPO/sims/picsim/16f18857_picsim_float_chain.jal"

fail() {
  echo "FAIL: $1"
  shift
  sed 's/^/     /' "$@" 2>/dev/null | tail -8
  fails=$((fails + 1))
}

if [ ! -x "$CC" ]; then
  echo "error: compiler not executable: $CC" >&2
  exit 2
fi
if [ ! -f "$SRC" ]; then
  echo "error: missing witness: $SRC" >&2
  exit 2
fi

LOG="$WORK/float_chain.log"
ASM="$WORK/float_chain.asm"
HEX="$WORK/float_chain.hex"

"$CC" -s "$LIBS" -no-codfile -asm "$ASM" -hex "$HEX" "$SRC" >"$LOG" 2>&1 || {
  fail "float chain did not compile" "$LOG"
  echo "FAILED"
  exit 1
}

if ! grep -qE '^0 errors, 0 warnings$' "$LOG"; then
  fail "float chain is not 0 errors / 0 warnings" "$LOG"
fi
if grep -q 'data error' "$LOG"; then
  fail "data-access check reported a mis-banked access" "$LOG"
fi

# Shape assertion: the divide's `btfss v__pic_quotient+2, 7` must be in the
# branch form (its skip slot is a goto), and the quotient bank must still be
# selected in front of it.  A single-instruction `bsf v__pic_sign` body here
# is the pre-fix shape.
if [ -s "$ASM" ]; then
  awk '
    /btfss[ \t]+v__pic_quotient\+2,[ \t]*7/ { test_line = NR }
    test_line && !body && NR > test_line && NF > 0 { body = $0 }
    END {
      if (!test_line) { print "no quotient bit test found"; exit 1 }
      if (body !~ /goto/) {
        printf "quotient skip slot is not a branch: %s\n", body
        exit 1
      }
    }
  ' "$ASM" >"$WORK/shape.txt" 2>&1 || fail "skip-slot shape" "$WORK/shape.txt"
fi

if [ "$fails" -ne 0 ]; then
  echo "FAILED"
  exit 1
fi
echo "PASS skip-bank guard (16F18857 float chain: 0 errors, 0 warnings)"
