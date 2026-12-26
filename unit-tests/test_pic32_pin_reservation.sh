#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# PIC32 explicit `at` placements must reserve their RAM ranges.
#
# The MIPS allocator used to be a blind bump allocator: a variable pinned
# with `at` was placed at the requested address, but the same bytes were
# still handed to ordinary variables.  The 8-bit backend already removes
# pinned ranges from its free lists; this test pins the equivalent PIC32
# contract, plus the policy around stack reserve, alignment and
# `pragma data_remove`.
#
# Usage: unit-tests/test_pic32_pin_reservation.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0

compile_case() { # dir
  local dir="$1"
  "$CC" -s "$REPO/demo_lib" -s "$REPO/third_party/jallib/lib" \
    -s "$REPO/sims/shared" -no-codfile -asm "$dir/w.asm" \
    -hex "$dir/w.hex" "$dir/w.jal" >"$dir/log" 2>&1
}

expect_ok() { # label dir
  local label="$1" dir="$2"
  if grep -q '^0 errors' "$dir/log"; then
    echo "ok   $label: compiles"
  else
    echo "FAIL $label: witness did not compile"
    tail -20 "$dir/log" | sed 's/^/     /'
    fails=$((fails + 1))
  fi
}

expect_err() { # label dir pattern
  local label="$1" dir="$2" pattern="$3"
  if grep -q '^0 errors' "$dir/log"; then
    echo "FAIL $label: compiler accepted the witness"
    tail -20 "$dir/log" | sed 's/^/     /'
    fails=$((fails + 1))
  elif grep -q -- "$pattern" "$dir/log"; then
    echo "ok   $label: refused as expected"
  else
    echo "FAIL $label: expected diagnostic '$pattern'"
    tail -20 "$dir/log" | sed 's/^/     /'
    fails=$((fails + 1))
  fi
}

expect_symbol_outside() { # label dir symbol lo hi
  local label="$1" dir="$2" name="$3" lo="$4" hi="$5" sym
  sym=$(awk -v n="$name" '$1 == n && $2 == "EQU" { print $3; exit }' \
    "$dir/w.asm")
  if [ -z "$sym" ]; then
    echo "FAIL $label: $name missing from the map"
    fails=$((fails + 1))
  elif [ $((sym)) -ge $((lo)) ] && [ $((sym)) -lt $((hi)) ]; then
    echo "FAIL $label: $name at $sym overlaps the pin at $lo"
    fails=$((fails + 1))
  else
    echo "ok   $label: $name at $sym avoids the pin at $lo"
  fi
}

# The basic witness has a 2048-byte `before`, then the pinned 256-byte
# buffer at offset 0x800, then a 256-byte `after`.  On the old backend
# `after` lands at 0x800 too.  The two cases cover the KSEG0 and KSEG1
# spellings of the same physical RAM address.
run_pin_case() { # label pin
  local label="$1" pin="$2" dir="$WORK/$1"
  mkdir -p "$dir"
  cat > "$dir/w.jal" <<JAL
include 32mz1024efh064
pragma target clock 200_000_000
pragma target OSC FRC_SPLL
pragma target image pfm

var volatile byte pinned[256] at $pin
var byte before[2048]
var byte after[256]

procedure main is
  before[0] = 1
  pinned[0] = 2
  after[0] = 3
end procedure

main()
JAL
  compile_case "$dir"
  expect_ok "$label" "$dir"
  expect_symbol_outside "$label" "$dir" v_after 0x800 0x900
}

run_pin_case kseg0 0x80000800
run_pin_case kseg1 0xA0000800

# Base zero is a real RAM address for a source pin, not a pseudo marker.
run_base0_case() {
  local dir="$WORK/base0"
  mkdir -p "$dir"
  cat > "$dir/w.jal" <<'JAL'
include 32mz1024efh064
pragma target clock 200_000_000
pragma target OSC FRC_SPLL
pragma target image pfm

var volatile byte pinned[256] at 0x80000000
var byte after[16]

procedure main is
  pinned[0] = 1
  after[0] = 2
end procedure

main()
JAL
  compile_case "$dir"
  expect_ok base0 "$dir"
  expect_symbol_outside base0 "$dir" v_after 0 0x100
}

run_base0_case

# A BDT-shaped declaration: the master array owns the storage, and endpoint
# descriptors are overlays.  The master range must still be reserved.
run_bdt_case() {
  local dir="$WORK/bdt"
  mkdir -p "$dir"
  cat > "$dir/w.jal" <<'JAL'
include 32mz1024efh064
pragma target clock 200_000_000
pragma target OSC FRC_SPLL
pragma target image pfm

var volatile byte usb_bdt[256] at 0x80000800 align 512
var volatile byte usb_bd0in[4] at usb_bdt[0]
var volatile byte usb_bd0in_stat at usb_bd0in[0]
var volatile word usb_bd0in_addr at usb_bd0in[2]
var volatile byte usb_bd1in[4] at usb_bdt[8]
var byte before[2048]
var byte after[256]

procedure main is
  before[0] = 1
  usb_bdt[0] = 2
  usb_bd0in_stat = 3
  usb_bd0in_addr = 4
  after[0] = 5
end procedure

main()
JAL
  compile_case "$dir"
  expect_ok bdt "$dir"
  expect_symbol_outside bdt "$dir" v_after 0x800 0x900
}

run_bdt_case

# Same reservation contract on the MX family.
run_mx_case() {
  local dir="$WORK/mx"
  mkdir -p "$dir"
  cat > "$dir/w.jal" <<'JAL'
include 32mx270f256b
pragma target clock 40_000_000
pragma target OSC FRC_SPLL
pragma target image pfm

var volatile byte pinned[256] at 0x80000800
var byte before[2048]
var byte after[256]

procedure main is
  before[0] = 1
  pinned[0] = 2
  after[0] = 3
end procedure

main()
JAL
  compile_case "$dir"
  expect_ok mx "$dir"
  expect_symbol_outside mx "$dir" v_after 0x800 0x900
}

run_mx_case

# `align` validates an absolute at address; the BDT case above already
# exercises the accepting arm.
run_align_bad() { # label at-expr align-expr pattern
  local label="$1" atexpr="$2" alignexpr="$3" pattern="$4"
  local dir="$WORK/$label"
  mkdir -p "$dir"
  cat > "$dir/w.jal" <<JAL
include 32mz1024efh064
pragma target clock 200_000_000
pragma target OSC FRC_SPLL
pragma target image pfm

var volatile byte bdt[256] at $atexpr align $alignexpr
procedure main is
  bdt[0] = 1
end procedure
main()
JAL
  compile_case "$dir"
  expect_err "$label" "$dir" "$pattern"
}

run_align_bad align_misaligned 0x80000801 512 \
  "address 0x80000801 is not 512-byte aligned"
run_align_bad align_not_power2 0x80000800 3 \
  "align requires a positive power-of-two constant"

# `pragma data_remove` reserves a hole even when no JAL variable is pinned
# there.  Both KSEG spellings must reach the MIPS allocator.
run_data_remove_case() { # label range
  local label="$1" range="$2" dir="$WORK/$1"
  mkdir -p "$dir"
  cat > "$dir/w.jal" <<JAL
include 32mz1024efh064
pragma target clock 200_000_000
pragma target OSC FRC_SPLL
pragma target image pfm
pragma data_remove $range

var byte before[2048]
var byte after[256]

procedure main is
  before[0] = 1
  after[0] = 2
end procedure

main()
JAL
  compile_case "$dir"
  expect_ok "$label" "$dir"
  expect_symbol_outside "$label" "$dir" v_after 0x800 0x900
}

run_data_remove_case data_remove_kseg0 0x80000800-0x800008FF
run_data_remove_case data_remove_kseg1 0xA0000800-0xA00008FF

# A pin may end exactly at the data ceiling, but may not enter the stack
# reserve above it.
run_stack_case() {
  local dir="$WORK/stack_bad"
  mkdir -p "$dir"
  cat > "$dir/w.jal" <<'JAL'
include 32mz1024efh064
pragma target clock 200_000_000
pragma target OSC FRC_SPLL
pragma target image pfm

var byte buf[256] at 0x80070000
procedure main is
  buf[0] = 1
end procedure
main()
JAL
  compile_case "$dir"
  expect_err stack_reserve "$dir" "overlaps the stack reserve"

  dir="$WORK/stack_edge"
  mkdir -p "$dir"
  cat > "$dir/w.jal" <<'JAL'
include 32mz1024efh064
pragma target clock 200_000_000
pragma target OSC FRC_SPLL
pragma target image pfm

var byte buf[256] at 0x8006FF00
procedure main is
  buf[0] = 1
end procedure
main()
JAL
  compile_case "$dir"
  expect_ok stack_edge "$dir"
}

run_stack_case

echo
if [ "$fails" -eq 0 ]; then
  echo "PASS: PIC32 RAM reservation policy"
  exit 0
fi
echo "FAIL: $fails check(s)"
exit 1
