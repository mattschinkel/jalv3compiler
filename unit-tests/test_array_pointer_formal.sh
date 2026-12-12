#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# Pins: a chunked USER ARRAY and a plain POINTER fed to ONE byref array
# formal must not address the array through the pointer-class linear path.
# The pointer actual sets PTR_LOOKUP on the shared formal, and the element
# store/load used to take that linear path, so the array call addressed the
# array's virtual base and crossed its bank runs (silently).  A formal with a
# runtime chunk map is now routed to the indirect/plan path: the array call
# walks its layout, the pointer call walks the map's LINEAR marker (count 0)
# through the formal's pointer.
#
# Runtime proof: sims/gpsim/16f887_gpsim_array_pointer_formal.jal,
# sims/picsim/16f18857_picsim_array_pointer_formal.jal,
# sims/gpsim/18f4620_gpsim_array_pointer_formal.jal.
#
# Usage: unit-tests/test_array_pointer_formal.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/jal_arrptr-XXXXXX") || exit 2
trap 'rm -rf "$WORK"' EXIT
fails=0

ok()  { echo "ok   $1"; }
bad() { echo "FAIL $1"; shift; [ "$#" -gt 0 ] && printf '     %s\n' "$@"; fails=$((fails + 1)); }

INC="$REPO/demo_lib;$REPO/third_party/jallib/lib;$REPO/sims/shared"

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

gen() { # device pins
  cat >"$WORK/case.jal" <<JAL
include $1
var volatile byte out
procedure get(byref in arr[], byte in i) is
   out = arr[i]
end procedure
procedure put(byref in out arr[], byte in i, byte in c) is
   arr[i] = c
end procedure
var byte big[200]
var byte b3
var pointer p as var byte
$2
big[0] = 1
big[199] = 2
b3 = 0x33
p is b3
get(big, 199)
get(p, 0)
put(big, 199, 9)
put(p, 0, 0x44)
JAL
}

check_one() { # name device pins
  local name="$1" rc

  gen "$2" "${3:-}"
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
  if ! grep -q '_pic_chunkmap_' "$WORK/out.asm"; then
    bad "$name" "the array+pointer formal got no runtime chunk map"
    return
  fi
  if ! grep -q '_pic_chunk_cnt' "$WORK/out.asm"; then
    bad "$name" "the callee does not walk the runtime map"
    return
  fi
  # (the runtime dispatch also emits its ROM branch, which uses the
  # pointer-read helper; that is correct for a const-array actual and is not
  # the array path)
  if ! grep -q 'btfsc    v__status, v__z' "$WORK/out.asm"; then
    bad "$name" "the walk has no count==0 LINEAR branch"
    return
  fi
  ok "$name"
}

check_one "16F887: chunked array + pointer through one byref formal" 16f887
check_one "16F18857: chunked array + pointer through one byref formal" 16f18857
check_one "18F4620: pinned chunked array + pointer through one byref formal" \
  18f4620 "$(pic18_pins)"

if [ "$fails" -ne 0 ]; then
  echo "array + pointer formal: $fails failure(s)"
  exit 1
fi
echo "array + pointer formal: all cases pass"
exit 0
