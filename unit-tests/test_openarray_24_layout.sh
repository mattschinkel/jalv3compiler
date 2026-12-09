#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# A 24+ open-array formal procedure must not collapse the data layout.
#
# The 24-formal generic frame is 122 bytes; it places in the low shared
# window at 0x00..0x79 and pic_blist_remove() was then asked to drop that
# span from the DATA free list too.  Removing a span that starts at 0 and
# covers a node's top set the node's hi to lo - 1, which underflowed to
# SIZE_MAX; the empty-node test stayed false and a phantom free node over
# the whole address space was left at the head of the list.  Every later
# group "placed" at the same first base (0x0079), so v_s / v_arr / v_ok
# all aliased the string heap, `Data area` read 63, the software-stack
# figure underflowed, and the compile reported 0 errors.
#
# This pin compiles 24 and 31 formals (the clone-mask top bit) with the
# prelude that reproduced the collapse and asserts that the globals get
# distinct, real addresses.  The runtime proof is
# sims/gpsim/18f4620_gpsim_openarray_24_formals.jal and
# sims/gpsim/18f4620_gpsim_openarray_31_formals.jal.
#
# Usage: unit-tests/test_openarray_24_layout.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0
LIBS='demo_lib;third_party/jallib/lib;sims/shared;sims'

fail() {
  echo "FAIL: $1"
  shift
  sed 's/^/     /' "$@" 2>/dev/null | tail -6
  fails=$((fails + 1))
}

gen() {  # gen <n> <file>
  local n=$1 f=$2 i actuals
  {
    echo 'include regression_18f4620_device'
    echo 'include regression'
    echo 'pragma target string_heap_size 64'
    echo 'var string s = "abc"'
    echo 'var byte arr[8] = {1,2,3,4,5,6,7,8}'
    echo 'var volatile byte ok = 0'
    printf 'procedure many('
    i=1
    while [ "$i" -le "$n" ]; do
      printf 'byte in out a%d[], ' "$i"
      i=$((i + 1))
    done
    printf 'byte in k, byte in v) is\n'
    printf '   a%d[k] = v\n' "$n"
    echo 'end procedure'
    printf '  many('
    i=1
    while [ "$i" -lt "$n" ]; do
      printf 'arr, '
      i=$((i + 1))
    done
    printf 's, 3, "d")\n'
    echo '  ok = COUNT(s)'
    echo '  forever loop end loop'
  } > "$f"
}

equ() {  # equ <file> <symbol> -> the hex address, or empty
  awk -v sym="$2" '$1 == sym { print $3; exit }' "$1"
}

check_layout() {  # check_layout <n>
  local n=$1 asm="$WORK/m$1.asm" log="$WORK/log$1.txt"
  local hs ha hok hheap da st before

  before=$fails

  if [ ! -s "$log" ]; then
    fail "$n formals: no compile log" "$log"
    return
  fi
  if ! grep -q '^0 errors' "$log"; then
    fail "$n formals: expected a clean 0-error compile" "$log"
    return
  fi

  hs=$(equ "$asm" v_s)
  ha=$(equ "$asm" v_arr)
  hok=$(equ "$asm" v_ok)
  hheap=$(equ "$asm" v__string_heap)
  if [ -z "$hs" ] || [ -z "$ha" ] || [ -z "$hok" ] || [ -z "$hheap" ]; then
    fail "$n formals: missing a global or the heap EQU in the listing" "$asm"
    return
  fi
  if [ "$hs" = "$ha" ] || [ "$hs" = "$hok" ] || [ "$ha" = "$hok" ]; then
    fail "$n formals: globals share an address (s=$hs arr=$ha ok=$hok)" "$asm"
  fi
  if [ "$hs" = "$hheap" ] || [ "$ha" = "$hheap" ] || [ "$hok" = "$hheap" ]; then
    fail "$n formals: a global aliases the string heap at $hheap" "$asm"
  fi

  da=$(grep -o 'Data area: [0-9]*' "$log" | head -1 | awk '{ print $3 }')
  if [ -z "$da" ] || [ "$da" -lt 200 ]; then
    fail "$n formals: Data area ${da:-missing} looks collapsed (expected >= 200)" "$log"
  fi

  st=$(grep -o 'Software stack available: [0-9]*' "$log" | head -1 \
      | awk '{ print $4 }')
  if [ -n "$st" ] && ! awk -v v="$st" 'BEGIN { exit !(v <= 100000) }'; then
    fail "$n formals: software-stack figure ${st} underflowed" "$log"
  fi

  if [ "$fails" -eq "$before" ]; then
    echo "ok: ${n} formals -> s=$hs arr=$ha ok=$hok heap=$hheap, Data area $da"
  fi
}

for n in 24 31; do
  gen "$n" "$WORK/m$n.jal"
  if ! "$CC" -s "$LIBS" -no-codfile -asm "$WORK/m$n.asm" \
      -hex "$WORK/m$n.hex" "$WORK/m$n.jal" > "$WORK/log$n.txt" 2>&1; then
    fail "$n formals: compile failed" "$WORK/log$n.txt"
    continue
  fi
  check_layout "$n"
done

if [ "$fails" -ne 0 ]; then
  echo "FAILED: $fails check(s)"
  exit 1
fi
echo "PASS: 24+ open-array formals keep the data layout"
exit 0
