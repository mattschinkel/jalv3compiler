#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
# Pins for the type-directed `&` (string_promotion_20261210, phases 1-3):
# a string operand on EITHER side makes the operator a concatenation, an
# all-const chain folds without a heap pragma, a fixed-only chain needs no
# heap, and the numeric AND (including the relation idiom) is unchanged.
# The negative cases are the intended diagnostics: a string result into a
# byte is a type error, and an over-long initializer warns and clips.
#
# Usage: unit-tests/test_string_promotion.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0

run() { "$CC" -s "$REPO/demo_lib" -s "$REPO/third_party/jallib/lib" "$1" 2>&1; }

expect_ok() { # name file [warnings]
  local name=$1 file=$2 warnings=${3:-0} out
  out=$(run "$file")
  if echo "$out" | grep -q "0 errors, $warnings warning"; then
    echo "ok   $name"
  else
    echo "FAIL $name:"
    echo "$out" | grep -E "error|warning" | sed 's/^/     /'
    fails=$((fails + 1))
  fi
}

expect_fail() { # name file
  local name=$1 file=$2 out
  out=$(run "$file")
  if echo "$out" | grep -q "0 errors"; then
    echo "FAIL $name: compiled, expected a diagnostic"
    fails=$((fails + 1))
  else
    echo "ok   $name"
  fi
}

# no heap pragma: an all-const chain folds, a fixed-only chain is a fixed
# cell, and a fixed destination stores without the heap
cat > "$WORK/ok1.jal" << 'EOF'
include 16f18857
var string[8] s = "a" & "b"
var string[4] t = 5 & "a"
const string c = "a" & "b"
const string[4] d = "a" & 5
procedure main() is
   s = "x" & t
end procedure
EOF
expect_ok "no-heap initializer and const folds" "$WORK/ok1.jal"

cat > "$WORK/ok2.jal" << 'EOF'
include 16f18857
var string[8] a = "abc"
var string[8] b = "bcd"
var volatile byte eq = 0
procedure main() is
   if a == "b" & b then
      eq = 1
   end if
end procedure
EOF
expect_ok "fixed-only chain in a relation (no heap)" "$WORK/ok2.jal"

cat > "$WORK/and.jal" << 'EOF'
include 16f18857
var byte n = 0
var byte b = 0
procedure main() is
   n = 1 & 2
   b = byte("a") & byte("b")
end procedure
EOF
expect_ok "numeric AND controls" "$WORK/and.jal"

cat > "$WORK/clip.jal" << 'EOF'
include 16f18857
var string[4] s = "hello"
const string[3] c = "hello"
EOF
expect_ok "over-long initializers warn and clip" "$WORK/clip.jal" 2

# string result into a byte: a type error, not a silent char-code AND
cat > "$WORK/bad1.jal" << 'EOF'
include 16f18857
var byte c = 0
procedure main() is
   c = "a" & 1
end procedure
EOF
expect_fail "string & number into a byte" "$WORK/bad1.jal"

cat > "$WORK/bad2.jal" << 'EOF'
include 16f18857
var byte c = 0
procedure main() is
   c = 1 & "a"
end procedure
EOF
expect_fail "number & string into a byte" "$WORK/bad2.jal"

if [[ "$fails" -ne 0 ]]; then
  echo "$fails string-promotion pin(s) failed"
  exit 1
fi
echo "all string-promotion pins passed"
exit 0
