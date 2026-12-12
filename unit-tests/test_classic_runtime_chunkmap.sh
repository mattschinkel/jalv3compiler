#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# Pins for the CLASSIC 14-bit runtime chunk-map walk
# (docs/fixes/2026/fix_classic_runtime_chunkmap_20261210.md).
#
# An open-array or byref formal fed two different banked layouts cannot carry
# a baked chunk map; it owns a small runtime map that every call site fills
# with the active layout just before the call.  The walk that consumes it was
# written for FSR0 (PIC18 / 14H), so on the classic 14-bit cores the access
# emitted `_fsr0l`/`_fsr0h` -- register names the part does not have -- and
# the compile failed (16F877: `put(big); put(big2)` with a `byte in out arr[]`
# formal and two banked arrays, 40 errors).
#
# The classic walk stages the map pointer and the element address through
# _fsr/STATUS<IRP>.  A string-view map (a dynamic string actual into the same
# formal) carries a 4-byte header -- [count][payload base lo,hi][pad], entries
# at +4 -- and must also be SIZED for that header; the plain 1 + 3*ct size let
# the call-site fill run three bytes past the map.
#
# Runtime proof: sims/gpsim/16f887_gpsim_runtime_chunkmap.jal,
# ..._byref_runtime_chunkmap.jal and ..._strview_runtime_chunkmap.jal.
#
# Usage: unit-tests/test_classic_runtime_chunkmap.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/jal_rtmap-XXXXXX") || exit 2
trap 'rm -rf "$WORK"' EXIT
fails=0

ok()  { echo "ok   $1"; }
bad() { echo "FAIL $1"; shift; [ "$#" -gt 0 ] && printf '     %s\n' "$@"; fails=$((fails + 1)); }

INC="$REPO/demo_lib;$REPO/third_party/jallib/lib;$REPO/sims/shared"

# compile $WORK/case.jal (writes $WORK/out.asm, $WORK/out.txt); echoes rc
cc_one() {
  timeout 60 "$CC" -s "$INC" -no-codfile -no-fuse \
    -hex "$WORK/out.hex" -asm "$WORK/out.asm" "$WORK/case.jal" \
    >"$WORK/out.txt" 2>&1
  echo $?
}

# check_map NAME DEVICE BODY KIND
# KIND=runtime: the asm must carry a runtime map + the classic walk and no
#               FSR0 names; KIND=none: no runtime map may be created.
check_map() { # name device body kind
  local name="$1" kind="$4" rc

  printf '%s\n' "$3" >"$WORK/case.jal"
  rc=$(cc_one)
  if [ "$rc" -ne 0 ]; then
    bad "$name" "rc=$rc" "$(grep -aE 'error|errors,' "$WORK/out.txt" | head -3)"
    return
  fi
  if ! grep -q "0 errors, 0 warnings" "$WORK/out.txt"; then
    bad "$name" "expected 0 errors" "$(grep -aE 'error|errors,' "$WORK/out.txt" | head -3)"
    return
  fi
  if grep -qE '_fsr0[hl]' "$WORK/out.asm"; then
    bad "$name" "FSR0 register names emitted on a classic part"
    return
  fi
  if [ "$kind" = runtime ]; then
    if ! grep -q '_pic_chunkmap_' "$WORK/out.asm"; then
      bad "$name" "no runtime chunk map in the asm"
      return
    fi
    if ! grep -q '_pic_chunk_cnt' "$WORK/out.asm" \
       || ! grep -q 'decfsz.*_pic_chunk_cnt' "$WORK/out.asm"; then
      bad "$name" "no classic runtime walk loop in the asm"
      return
    fi
  else
    if grep -q '_pic_chunkmap_' "$WORK/out.asm"; then
      bad "$name" "a single-layout formal created a runtime map"
      return
    fi
  fi
  ok "$name"
}

HEAD16='include 16f877
var volatile byte out'

# 1. open-array formal, two different banked layouts (the reported shape)
check_map "16F877: open-array formal fed two banked layouts" 16f877 \
"$HEAD16
procedure put(byte in out arr[], byte in last) is
   arr[0] = 1
   arr[last] = 2
end procedure
var byte big[120]
var byte big2[200]
put(big, 119)
put(big2, 199)
out = big[119]
out = big2[199]" runtime

# 2. the byref twin (the call actual is a `_byrefargN` view)
check_map "16F877: byref formal fed two banked layouts" 16f877 \
"$HEAD16
procedure put(byref in out arr[], byte in last) is
   arr[0] = 1
   arr[last] = 2
end procedure
var byte big[120]
var byte big2[200]
put(big, 119)
put(big2, 199)
out = big[119]
out = big2[199]" runtime

# 3. a dynamic string AND a banked array through one formal: the map takes
#    the string-view header (base word + pad, entries at +4) and must be
#    sized for it
check_map "16F877: string view + banked array through one byref formal" 16f877 \
"include 16f877
pragma target string_heap_size 120
var volatile byte out
procedure get(byref in arr[], byte in last) is
   out = arr[0]
   out = arr[last]
end procedure
var string s
var byte big[120]
s = \"hello\"
big[0] = 1
big[119] = 2
get(s, 4)
get(big, 119)" runtime
if ! grep -q '_pic_chunkmap_1+4' "$WORK/out.asm"; then
  bad "string-view map uses the 4-byte header" \
      "the call-site fill did not write entries at +4"
else
  ok   "string-view map uses the 4-byte header"
fi

# 4. control: ONE layout needs no runtime map (the baked propagation stays)
check_map "16F877: one banked layout keeps the baked map" 16f877 \
"$HEAD16
procedure put(byref in out arr[], byte in last) is
   arr[0] = 1
   arr[last] = 2
end procedure
var byte big[120]
put(big, 119)
out = big[119]" none

# 5. RAM exhaustion while creating the walk scratch must report the no-space
#    diagnostic ONCE, never a "previously defined"/"internal error" cascade
#    from a later pass retrying the same names
cat >"$WORK/case.jal" <<'JAL'
include 16f877
pragma target string_heap_size 120
var volatile byte _ck_s0 = 0
var volatile byte _ck_s4 = 0
var volatile byte _ck_a0 = 0
var volatile byte _ck_a1 = 0
procedure get(byref in arr[], byte in last) is
   _ck_s0 = arr[0]
   _ck_s4 = arr[last]
end procedure
var string s
var byte big[200]
s = "hello"
big[0] = 1
big[199] = 2
get(s, 4)
_ck_a0 = _ck_s0
_ck_a1 = _ck_s4
get(big, 199)
JAL
timeout 60 "$CC" -s "$INC" -no-codfile "$WORK/case.jal" >"$WORK/out.txt" 2>&1
if grep -q 'previously defined' "$WORK/out.txt" \
   || grep -q 'internal error exists' "$WORK/out.txt"; then
  bad "16F877: the walk scratch failure does not cascade" \
      "$(grep -aE 'previously defined|internal error' "$WORK/out.txt" | head -2)"
else
  ok   "16F877: the walk scratch failure does not cascade"
fi

if [ "$fails" -ne 0 ]; then
  echo "classic runtime chunk map: $fails failure(s)"
  exit 1
fi
echo "classic runtime chunk map: all cases pass"
exit 0
