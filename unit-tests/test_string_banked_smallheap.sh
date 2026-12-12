#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# Pins for the CLASSIC 14-bit small-heap string + banked array defect
# (docs/fixes/2026/fix_string_banked_smallheap_classic_20261210.md).
#
# A dynamic string whose heap is <= 64 bytes used to be passed to a byref
# formal as a bare payload POINTER (`_string_argptrN`).  That pointer carries
# no layout, so a callee whose formal ALSO receives a banked user array took
# the linear pointer-read helper for both actuals: `arr[119]` read the wrong
# byte (0 instead of 2) with no diagnostic.  A classic 14-bit ARRAY formal now
# takes the payload VIEW (heap array + staged base into the formal's runtime
# chunk map), so the formal walks its chunks.
#
# Two supporting fixes are on the same path and pinned here:
#   * the string-view map is sized 4 + 3*max(max_ct, sv_piece_max) -- sizing by
#     the string pair's pieces alone let a wider ARRAY layout's fill run past
#     the map into the walk scratch;
#   * a string-view formal whose layouts DIFFER needs the runtime map even when
#     neither layout is chunked (two single-chunk layouts with different bases
#     cannot share one baked map).
#
# Runtime proof: sims/gpsim/16f887_gpsim_string_banked_smallheap.jal.
# 14H/PIC18 keep the small-heap pointer path on purpose: their runtime-map walk
# has a separate open layout-sensitive defect (see TODOS.md).
#
# Usage: unit-tests/test_string_banked_smallheap.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/jal_strbank-XXXXXX") || exit 2
trap 'rm -rf "$WORK"' EXIT
fails=0

ok()  { echo "ok   $1"; }
bad() { echo "FAIL $1"; shift; [ "$#" -gt 0 ] && printf '     %s\n' "$@"; fails=$((fails + 1)); }

INC="$REPO/demo_lib;$REPO/third_party/jallib/lib;$REPO/sims/shared"

# gen DEVICE ARRAY_SIZE PINS -- writes the mixed probe to $WORK/case.jal
gen() { # device array_size pins
  cat >"$WORK/case.jal" <<JAL
include $1
pragma target string_heap_size 64
var volatile byte out0
var volatile byte out1
procedure get(byref in arr[], byte in i) is
   out0 = arr[0]
   out1 = arr[i]
end procedure
procedure put(byref in out arr[], byte in i, byte in c) is
   arr[i] = c
end procedure
var string s
var byte big[$2]
$3
s = "hello"
big[0] = 1
big[$(($2 - 1))] = 2
get(s, 4)
get(big, $(($2 - 1)))
put(s, 1, 0x45)
put(big, $(($2 - 1)), 9)
JAL
}

# the PIC18 GPR is contiguous, so the array only chunks with pinned overlays
pic18_pins() {
  local a pins
  pins=""
  for a in 0x00 0x100 0x200 0x300 0x400 0x500 0x600 0x700 0x800 0x900 \
           0xA00 0xB00 0xC00 0xD00 0xE00 0xF00; do
    pins="$pins
var volatile byte pin_$a[176] at $a"
  done
  printf '%s' "$pins"
}

# check_one NAME DEVICE ARRAY_SIZE EXPECT_VIEW
# EXPECT_VIEW=yes: the callee must walk the runtime chunk map (view + map);
# no:  a plain small heap into a NON-array formal keeps the pointer path.
check_one() { # name device size view [pins]
  local name="$1" rc

  gen "$2" "$3" "${5:-}"
  rc=$(timeout 60 "$CC" -s "$INC" -no-codfile -no-fuse \
    -hex "$WORK/out.hex" -asm "$WORK/out.asm" "$WORK/case.jal" \
    >"$WORK/out.txt" 2>&1; echo $?)
  if [ "$rc" -ne 0 ]; then
    bad "$name" "rc=$rc" "$(grep -aE 'error|errors,' "$WORK/out.txt" | head -3)"
    return
  fi
  if ! grep -q "0 errors, 0 warnings" "$WORK/out.txt"; then
    bad "$name" "expected 0 errors" "$(grep -aE 'error|errors,' "$WORK/out.txt" | head -2)"
    return
  fi
  if [ "$4" = yes ]; then
    if ! grep -q '_string_argbase' "$WORK/out.asm"; then
      bad "$name" "the small heap was not handed over as a payload view"
      return
    fi
    if ! grep -q '_pic_chunkmap_' "$WORK/out.asm"; then
      bad "$name" "no runtime chunk map for the mixed formal"
      return
    fi
    if ! grep -q '_pic_chunk_cnt' "$WORK/out.asm"; then
      bad "$name" "the callee does not walk the runtime map"
      return
    fi
    if grep -q '_pic_pointer_read' "$WORK/out.asm"; then
      bad "$name" "the callee still uses the bare pointer-read helper"
      return
    fi
  fi
  ok "$name"
}

# 1. the reported shape: a banked (multi-run) array beside a small heap
check_one "16F887: small-heap string + banked array through one byref formal" \
  16f887 120 yes
# 2. the same on the reported 16F877
check_one "16F877: small-heap string + banked array through one byref formal" \
  16f877 120 yes
# 3. a SINGLE-bank array beside the small heap: the layouts differ (bases), so
#    the runtime map must still be created
check_one "16F887: small-heap string + single-bank array through one formal" \
  16f887 60 yes
# 4. 14H: the same shape walks the runtime map (the small-heap view used to be
#    a bare pointer here; the runtime map's LINEAR marker also lets one formal
#    take a string view and a plain pointer)
check_one "16F18857: small-heap string + banked array through one formal" \
  16f18857 200 yes
# 5. PIC18: the GPR is contiguous, so the pins carve the array into runs
check_one "18F4620: small-heap string + pinned banked array through one formal" \
  18f4620 200 yes "$(pic18_pins)"

if [ "$fails" -ne 0 ]; then
  echo "string + banked array: $fails failure(s)"
  exit 1
fi
echo "string + banked array: all cases pass"
exit 0
