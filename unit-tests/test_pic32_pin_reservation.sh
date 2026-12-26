#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# PIC32 explicit `at` placements must reserve their RAM ranges.
#
# The MIPS allocator used to be a blind bump allocator: a variable pinned
# with `at` was placed at the requested address, but the same bytes were
# still handed to ordinary variables.  A 256-byte pinned buffer at
# 0x80000800 therefore overlapped the 256-byte array the allocator placed
# next.  The 8-bit backend already removes pinned ranges from its free
# lists; this test pins the equivalent PIC32 contract.
#
# Usage: unit-tests/test_pic32_pin_reservation.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0

# The witness has a 2048-byte `before`, then the pinned 256-byte buffer at
# offset 0x800, then a 256-byte `after`.  On the old backend `after` lands
# at 0x800 too.  The two cases cover the KSEG0 and KSEG1 spellings of the
# same physical RAM address; a third case pins offset 0, which is a real
# RAM address for a source declaration (not a synthetic base-0 marker).
run_case() { # label pin
  local label="$1" pin="$2" dir="$WORK/$1" out base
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
  out=$("$CC" -s "$REPO/demo_lib" -s "$REPO/third_party/jallib/lib" \
    -s "$REPO/sims/shared" -no-codfile -asm "$dir/w.asm" \
    -hex "$dir/w.hex" "$dir/w.jal" 2>&1)
  if ! printf '%s\n' "$out" | grep -q '^0 errors'; then
    echo "FAIL $label: witness did not compile"
    printf '%s\n' "$out" | tail -20 | sed 's/^/     /'
    fails=$((fails + 1))
    return
  fi
  base=$(awk '$1 == "v_after" && $2 == "EQU" { print $3; exit }' \
    "$dir/w.asm")
  if [ -z "$base" ]; then
    echo "FAIL $label: v_after missing from the map"
    fails=$((fails + 1))
    return
  fi
  # v_after is 256 bytes.  It must not touch the pinned 0x800-0x8FF range.
  if [ $((base)) -ge $((0x800)) ] && [ $((base)) -lt $((0x900)) ]; then
    echo "FAIL $label: v_after at $base overlaps the pin at 0x800"
    fails=$((fails + 1))
  else
    echo "ok   $label: v_after at $base avoids the pin at 0x800"
  fi
}

run_case kseg0 0x80000800
run_case kseg1 0xA0000800

# Base zero is a real RAM address for a source pin, not a pseudo marker.
run_base0_case() {
  local dir="$WORK/base0" out base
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
  out=$("$CC" -s "$REPO/demo_lib" -s "$REPO/third_party/jallib/lib" \
    -s "$REPO/sims/shared" -no-codfile -asm "$dir/w.asm" \
    -hex "$dir/w.hex" "$dir/w.jal" 2>&1)
  if ! printf '%s\n' "$out" | grep -q '^0 errors'; then
    echo "FAIL base0: witness did not compile"
    printf '%s\n' "$out" | tail -20 | sed 's/^/     /'
    fails=$((fails + 1))
    return
  fi
  base=$(awk '$1 == "v_after" && $2 == "EQU" { print $3; exit }' \
    "$dir/w.asm")
  if [ -z "$base" ]; then
    echo "FAIL base0: v_after missing from the map"
    fails=$((fails + 1))
    return
  fi
  if [ $((base)) -lt $((0x100)) ]; then
    echo "FAIL base0: v_after at $base overlaps the pin at 0"
    fails=$((fails + 1))
  else
    echo "ok   base0: v_after at $base avoids the pin at 0"
  fi
}

run_base0_case

echo
if [ "$fails" -eq 0 ]; then
  echo "PASS: PIC32 explicit RAM ranges are reserved"
  exit 0
fi
echo "FAIL: $fails check(s)"
exit 1
