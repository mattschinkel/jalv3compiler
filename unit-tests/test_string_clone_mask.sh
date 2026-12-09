#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# The string-flavored clone's per-formal flavour mask: its width and its
# boundary.
#
# The clone is keyed by a mask whose bit N is DEFINITION MEMBER N of the
# procedure (member 0 is the return slot, and an open byte-array formal
# contributes a count member then a pointer member), so an all-open-array
# parameter list reaches bit 2*N for the N-th formal.  The mask is one
# pointer-sized word -- 64 bits on the two shipped x86-64 targets -- so:
#
#   * 1 formal   -> pointer member 2  -> mask 0x4
#   * 23 formals -> pointer member 46 -> mask 0x400000000000
#   * 31 formals -> pointer member 62 -> mask 0x4000000000000000 (the top
#                  usable bit; member 63 is the 32nd formal's count slot)
#   * 32 formals -> pointer member 64 -> past the mask: a string that needs
#                  the clone must be REFUSED, not silently handed to the
#                  payload view (which cannot append -- the store at COUNT
#                  runs past the string and COUNT never changes)
#
# The runtime half of the width is sims/esp32/esp32_body_string_clone_mask.jal
# (31 formals, string into the last, QEMU append check).  The classic targets
# cap lower for a different reason: both the generic and the cloned frame are
# volatile shared-RAM objects, and a 23-formal pair already uses 229 of the
# 18F4620's 256 shared bytes, so this pin stays compile-only and observes the
# front-end mask (see docs/fixes/2026/fix_string_clone_mask_width_20261125.md).
#
# Usage: unit-tests/test_string_clone_mask.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0
LIBS='demo_lib;third_party/jallib/lib'

fail() {
  echo "FAIL: $1"
  shift
  sed 's/^/     /' "$@" 2>/dev/null | tail -6
  fails=$((fails + 1))
}

# one procedure with N open byte-array formals; the LAST actual is the string
gen() {  # gen <n> <file>
  local n=$1 f=$2 i
  {
    echo 'include 16f887'
    echo 'pragma target clock 4_000_000'
    echo 'pragma target string_heap_size 64'
    echo 'var string s'
    echo 'var byte arr[4]'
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
    printf 's, 0, "X")\n'
    echo '  forever loop end loop'
  } > "$f"
}

compile() {  # compile <n>
  local n=$1
  "$CC" -s "$LIBS" -no-codfile -asm "$WORK/m$n.asm" \
      -hex "$WORK/m$n.hex" "$WORK/m$n.jal" > "$WORK/log$n.txt" 2>&1
}

expect_tag() {  # expect_tag <n> <hex-mask>
  local n=$1 tag=$2
  if grep -q "l__strp_many_${tag}\$" "$WORK/m$n.asm" 2>/dev/null; then
    echo "ok: ${n} formals -> clone mask 0x${tag}"
  else
    fail "${n} formals: expected clone mask 0x${tag} (label l__strp_many_${tag})" \
        "$WORK/log$n.txt"
    grep -o '_strp_many_[0-9a-f]*' "$WORK/m$n.asm" 2>/dev/null \
        | sort -u | sed 's/^/     saw: /'
  fi
}

# --- the mask is the member index, not a parameter counter -----------------
for n in 1 23 31; do
  gen "$n" "$WORK/m$n.jal"
  if ! compile "$n"; then
    fail "${n} formals: compile failed" "$WORK/log$n.txt"
    continue
  fi
  if ! grep -q '^0 errors' "$WORK/log$n.txt"; then
    fail "${n} formals: expected a clean 0-error compile" "$WORK/log$n.txt"
  fi
done
expect_tag 1  4
expect_tag 23 400000000000
expect_tag 31 4000000000000000

# --- the 32nd formal is past the mask: a clone-needed string is refused ----
gen 32 "$WORK/m32.jal"
if compile 32; then
  fail "32 formals: expected a compile error, got a clean compile" \
      "$WORK/log32.txt"
else
  echo "ok: 32 formals -> compiler exits non-zero"
fi
if grep -q 'too many parameters for the string clone' "$WORK/log32.txt"; then
  echo "ok: 32 formals -> the clone-width diagnostic is reported"
else
  fail "32 formals: expected the 'too many parameters for the string clone' diagnostic" \
      "$WORK/log32.txt"
fi
if [ -e "$WORK/m32.hex" ]; then
  fail "32 formals: a refused compile must not leave an image"
fi
if grep -q '_strp_many_' "$WORK/m32.asm" 2>/dev/null; then
  fail "32 formals: no clone may be created past the mask"
fi

if [ "$fails" -ne 0 ]; then
  echo "FAILED: $fails check(s)"
  exit 1
fi
echo "PASS: string clone mask width"
exit 0
