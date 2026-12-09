#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# A banked skip emitted directly after another skip must not re-bank the
# outer skip.
#
# `r = bx & by` compiles to an adjacent BTFSC/BTFSS pair.  The compare idiom
# only picks that form when the two single-bit operands share a bank, so the
# cross-bank shape is unreachable from JAL; JALV2_TEST_SKIP_PAIR_BANK=1 (a
# test-only hook in pic_val_bank_same) makes the idiom take it anyway, with
# the witness placing bx in bank 0 and by in bank 1.  The nested-skip repair
# must then emit:
#
#     btfsc bx              ; keeps bank 0
#     goto  body
#     goto  after
#   body: movlb by           ; bank 1
#         btfss by
#   after: movlw 0           ; join label on the skip's successor
#
# Without the repair the stream is `movlb by; btfsc bx; btfss by`, which
# tests bx in the wrong bank; the verifier reports a mis-banked skip as an
# error (no image).  The pre-repair build fails this pin on the hard error.
#
# Runtime proof: sims/picsim/16f18857_picsim_skip_pair_bank.jal (the same
# program, r = 1 asserted); it also runs in the normal picsim suite, where it
# takes the ordinary different-bank path.
#
# Usage: unit-tests/test_skip_pair_bank_14h.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0
LIBS='demo_lib;third_party/jallib/lib;sims/shared'
SRC="$REPO/sims/picsim/16f18857_picsim_skip_pair_bank.jal"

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

LOG="$WORK/skip_pair.log"
ASM="$WORK/skip_pair.asm"

JALV2_TEST_SKIP_PAIR_BANK=1 \
  "$CC" -s "$LIBS" -no-codfile -asm "$ASM" -hex "$WORK/skip_pair.hex" \
  "$SRC" >"$LOG" 2>&1 || {
  fail "skip-pair witness did not compile" "$LOG"
  echo "FAILED"
  exit 1
}
if ! grep -qE '^0 errors, 0 warnings$' "$LOG"; then
  fail "skip-pair witness is not 0 errors / 0 warnings" "$LOG"
fi
if grep -q 'data error' "$LOG"; then
  fail "nested-skip repair did not keep each skip's bank" "$LOG"
fi

# Shape: the outer BTFSC's slot is the first goto, the fallthrough is the
# second goto, and the second goto's target labels the instruction after the
# inner BTFSS (the join point on the successor).
if [ -s "$ASM" ]; then
  awk '
    function trim(s) { gsub(/^[ \t]+|[ \t]+$/, "", s); return s }
    /btfsc[ \t]+v_holder1,/ { seen = 1; next }
    seen && /^[ \t]*goto[ \t]+/ { gotos++; goto_line[gotos] = $0; next }
    seen && /btfss[ \t]+v_holder2,/ { inner = NR; next }
    inner && !succ { succ = $0 }
    END {
      if (!seen)     { print "no BTFSC bx"; exit 1 }
      if (gotos < 2) { printf "expected two gotos in the slot, saw %d\n", gotos; exit 1 }
      if (!inner)    { print "no inner BTFSS"; exit 1 }
      tgt = trim(goto_line[2])
      sub(/^goto[ \t]+/, "", tgt)
      tgt = trim(tgt)
      succ = trim(succ)
      if (succ !~ /^l__/) {
        printf "join label does not start the successor: %s\n", succ
        exit 1
      }
      if (index(succ, tgt) != 1) {
        printf "join label %s is not the second goto target %s\n", succ, tgt
        exit 1
      }
    }
  ' "$ASM" >"$WORK/shape.txt" 2>&1 || fail "nested-skip shape" "$WORK/shape.txt"
fi

if [ "$fails" -ne 0 ]; then
  echo "FAILED"
  exit 1
fi
echo "PASS nested-skip bank repair (banked BTFSC/BTFSS pair keeps both banks)"
