#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# Pins for a BANKED array actual passed to a byref formal on the PIC classic
# cores (docs/fixes/2026/fix_byref_banked_array_hang_20261209.md).
#
# The defect: the single-layout chunk-map hand-off
# (pic_var_chunk_map_propagate) walks the open-array pairs and copies the
# actual's map onto the formal.  A byref call actual is not the array itself
# but a `_byrefargN` VIEW whose master is the array, so its chunk map is
# registered on the MASTER -- and pic_variable_chunk_map_find resolves
# through variable_master_get while the copy searched `map->var == src`
# directly.  The copy found nothing, the propagation fixpoint never saw a
# change, and the compiler spun at 100% CPU forever.
#
# Scope: the view is created only for an actual of 255 bytes or less, and the
# spin needs that actual to be placed in more than one segment.  That is the
# normal case on classic 14-bit (16F877: one GPR bank is 96 bytes -- 90
# compiles in 0.01 s, 97+ never returns) and on 14H (one bank run is ~80
# bytes: 100/200-byte actuals never finish, 300+ skip the view and compile).
# PIC18's GPR is contiguous, so it takes a fragmented layout to reach it; the
# pinned-overlay case below does.  12-bit has no FSR/IRP (the byref access is
# refused before a map can exist) and the flat 32-bit back ends have no chunk
# maps, so neither can hit it.
#
# The fix resolves the source the way the registry does (master fallback after
# an exact match) and makes "progress" mean an actual map copy, so the formal
# receives the walk and a failed lookup cannot spin the loop.
#
# The compile cap is the hang assertion: each case runs under `timeout`, and a
# pre-fix compiler leaves the case at rc 124 (never finishes).
#
# Runtime proof: sims/gpsim/16f887_gpsim_byref_banked_array.jal (classic,
# 120-byte shape), sims/picsim/16f18857_picsim_byref_banked_array.jal (14H,
# 200 bytes) and sims/gpsim/18f4620_gpsim_byref_banked_array.jal (PIC18,
# fragmented 200 bytes), each walking across the bank split at offsets 0 and
# the last byte.
#
# Usage: unit-tests/test_byref_banked_actual.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/jal_byrefbank-XXXXXX") || exit 2
trap 'rm -rf "$WORK"' EXIT
fails=0

ok()  { echo "ok   $1"; }
bad() { echo "FAIL $1"; shift; [ "$#" -gt 0 ] && printf '     %s\n' "$@"; fails=$((fails + 1)); }

INC="$REPO/demo_lib;$REPO/third_party/jallib/lib;$REPO/sims/shared"

# compile $WORK/defect.jal; echoes the exit code (124 = the pre-fix hang)
cc_one() {
  timeout 15 "$CC" -s "$INC" -no-codfile -no-fuse \
    -hex "$WORK/out.hex" -asm "$WORK/out.asm" "$WORK/defect.jal" \
    >"$WORK/out.txt" 2>&1
  echo $?
}

# gen DEVICE SIZE FORMAL -- byref|in -- writes the probe to $WORK/defect.jal
gen() { # device size formal
  local proc

  case "$3" in
    byref) proc='byref in v[]' ;;
    in)    proc='byte in v[]' ;;
    *)     echo "gen: bad formal $3" >&2; exit 2 ;;
  esac
  cat >"$WORK/defect.jal" <<JAL
include $1
var volatile byte out
procedure p($proc) is
   out = v[0]
   out = v[$(($2 - 1))]
end procedure
var byte big[$2]
big[$(($2 - 1))] = 1
p(big)
JAL
}

# check_result NAME WALK WANT -- rc/output/asm assertions on $WORK/defect.jal
check_result() { # name walk want
  local name="$1" walk="$2" want="$3" rc

  rc=$(cc_one)
  if [ "$rc" -ne 0 ]; then
    if [ "$rc" -eq 124 ]; then
      bad "$name" "compiler did not finish (the pre-fix hang)"
    else
      bad "$name" "rc=$rc" "$(grep -aE 'error|errors,' "$WORK/out.txt" | head -2)"
    fi
    return
  fi
  if ! grep -q "$want" "$WORK/out.txt"; then
    bad "$name" "expected '$want'" "$(tail -2 "$WORK/out.txt")"
    return
  fi
  if [ "$walk" = yes ] && ! grep -q 'subwf' "$WORK/out.asm"; then
    bad "$name" "the formal did not receive the chunk map (no walk in the asm)"
    return
  fi
  if [ "$walk" = no ] && grep -q 'subwf' "$WORK/out.asm"; then
    bad "$name" "a single-bank actual emitted a chunk walk"
    return
  fi
  ok "$name"
}

# case NAME DEVICE SIZE FORMAL WALK --expect
# WALK=yes requires the chunk ladder (`subwf` + two base loads); no forbids it
# (a single-bank actual must keep the linear pointer path).
case_one() { # name device size formal walk want
  gen "$2" "$3" "$4"
  check_result "$1" "$5" "$6"
}

# PIC18's GPR is contiguous, so the banked shape needs a fragmented layout:
# pin 176-byte blocks every 0x100 (plus one at 0xEB0) and leave 80-byte gaps,
# so a 200-byte actual is placed across three of them.
gen_pic18_frag() {
  local addrs="0x00 0x100 0x200 0x300 0x400 0x500 0x600 0x700"
  local a

  addrs="$addrs 0x800 0x900 0xA00 0xB00 0xC00 0xD00 0xE00 0xEB0"
  {
    echo "include 18f4620"
    echo "var volatile byte out"
    echo "procedure p(byref in v[]) is"
    echo "   out = v[0]"
    echo "   out = v[199]"
    echo "end procedure"
    for a in $addrs; do
      echo "var volatile byte pin_$a[176] at $a"
    done
    echo "var byte big[200]"
    for a in $addrs; do
      echo "pin_$a[0] = 1"
    done
    echo "big[199] = 1"
    echo "p(big)"
  } >"$WORK/defect.jal"
}

# 1. the defect: the reported device and size (97+ crosses the GPR bank)
case_one "16F877: byref of a 120-byte banked array compiles (was a hang)" \
  16f877 120 byref yes "0 errors, 0 warnings"
# 2. same placement class on the classic runtime-gate device
case_one "16F887: byref of a 120-byte banked array compiles (was a hang)" \
  16f887 120 byref yes "0 errors, 0 warnings"
# 3. the enhanced-midrange family: a bank run is ~80 bytes, so 100/200-byte
#    actuals took the view path and spun (300+ skip the view and compiled)
case_one "16F18857 (14H): byref of a 200-byte banked array compiles (was a hang)" \
  16f18857 200 byref yes "0 errors, 0 warnings"
# 4. PIC18: contiguous GPR, so only the fragmented layout reaches the spin
gen_pic18_frag
check_result "18F4620 (fragmented): byref of a 200-byte banked array compiles" \
  yes "0 errors, 0 warnings"
# 5. control: one GPR bank fits, no map, the linear pointer path stays
case_one "16F877: byref of a 90-byte single-bank array stays linear" \
  16f877 90 byref no "0 errors, 0 warnings"
# 6. control: the same actual through a value open-array formal never hung
case_one "16F877: 120-byte array through a value formal compiles" \
  16f877 120 in yes "0 errors, 0 warnings"

if [ "$fails" -ne 0 ]; then
  echo "byref banked actual: $fails failure(s)"
  exit 1
fi
echo "byref banked actual: all cases pass"
exit 0
