#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
# Pins the 12-bit string boundary.
#
# A 12-bit core has no FSR/INDF and no PCLATH.  Dynamic heap strings and any
# string operation that needs a runtime address cannot be built for it.
# Fixed strings are plain byte arrays at known addresses, so direct operations
# work: declarations, constant initialisers and chains, arrays, COUNT, constant
# subscripts, direct assignment/comparison, fixed-width string formals
# (including staged literal actuals), runtime character indexing (a
# constant-position read/write dispatch with a guarded out-of-range), and
# read-only open byte-array formals whose body uses COUNT and character
# subscripts (for example print_string) when called with a direct fixed string.
# Dynamic STRING, plain byte-array actuals, pointer formals, out/in-out
# open-array formals, whole-string operations on an open-array formal, runtime
# element indexing into an array of strings, runtime-length concatenation and
# numeric conversion are gated or reported by the back end's no-indirect
# diagnostic.
#
# The front-end gate reports ONCE, at the construct, and keeps codegen from
# running, so the user sees one line and gets no HEX.  The back-end
# diagnostic is also pinned below.
#
# Boundary that must NOT move: a string LITERAL used as data (the device
# files themselves carry `const byte PICTYPE[] = "12F508"`, and jallib uses
# the same shape everywhere) is compiled as a const byte array and stays
# legal -- the runtime, not the literal, is what a 12-bit core cannot host.
# COUNT() of a literal folds at compile time and stays legal for the same
# reason.
#
# Usage: unit-tests/test_pic12_strings.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
INC="-s $REPO/demo_lib -s $REPO/third_party/jallib/lib"
MSG="dynamic strings are not supported on the 12-bit core; use a fixed STRING*N"
MSG_OP="12-bit core: this string operation needs indirect addressing"
MSG_BACKEND="12-bit core: no indirect addressing"
fails=0

run() { # file -> compiler output; exit status kept in $rc
  out=$("$CC" $INC "$1" 2>&1)
  rc=$?
}

expect_gate() { # name file [phrase]
  local name=$1 file=$2 phrase=${3:-$MSG} hits
  run "$file"
  hits=$(printf '%s\n' "$out" | grep -cF "$phrase")
  if [[ "$rc" -eq 0 ]]; then
    echo "FAIL $name: expected a non-zero exit, got 0"
    printf '%s\n' "$out" | tail -5 | sed 's/^/     /'
    fails=$((fails + 1))
  elif [[ "$hits" -ne 1 ]]; then
    echo "FAIL $name: expected exactly ONE '$phrase', got $hits:"
    printf '%s\n' "$out" | grep -E "error|warning" | head -8 | sed 's/^/     /'
    fails=$((fails + 1))
  elif printf '%s\n' "$out" | grep -qE "_irp' not found|_pclath' not found"; then
    echo "FAIL $name: resolver cascade leaked through the gate:"
    printf '%s\n' "$out" | grep -E "not found" | head -4 | sed 's/^/     /'
    fails=$((fails + 1))
  elif [[ -f "${file%.jal}.hex" ]]; then
    echo "FAIL $name: a gated compile must not write a HEX"
    fails=$((fails + 1))
  else
    echo "ok   $name"
  fi
}

expect_no_gate() { # name file [must-contain]
  local name=$1 file=$2 want=${3:-} hits
  run "$file"
  hits=$(printf '%s\n' "$out" | grep -cF -e "$MSG" -e "$MSG_OP")
  if [[ "$hits" -ne 0 ]]; then
    echo "FAIL $name: 12-bit gate fired on a non-12-bit target:"
    printf '%s\n' "$out" | grep "$MSG" | sed 's/^/     /'
    fails=$((fails + 1))
  elif [[ -n "$want" ]] && ! printf '%s\n' "$out" | grep -q "$want"; then
    echo "FAIL $name: expected '$want' in:"
    printf '%s\n' "$out" | grep -E "error" | head -5 | sed 's/^/     /'
    fails=$((fails + 1))
  else
    echo "ok   $name"
  fi
}

expect_clean() { # name file
  local name=$1 file=$2
  run "$file"
  if [[ "$rc" -eq 0 ]] && printf '%s\n' "$out" | grep -q "0 errors, 0 warnings"; then
    echo "ok   $name"
  else
    echo "FAIL $name: expected 0 errors, 0 warnings:"
    printf '%s\n' "$out" | grep -E "error|warning" | head -6 | sed 's/^/     /'
    fails=$((fails + 1))
  fi
}

pic12_head() { # file
  cat > "$1" << 'EOF'
include 12f508
pragma target clock 4_000_000
pragma target OSC INTOSC_NOCLKOUT
pragma target WDT DISABLED
pragma target MCLR EXTERNAL
EOF
}

pic12_509_head() { # file
  cat > "$1" << 'EOF'
include 12f509
pragma target clock 4_000_000
pragma target OSC INTOSC_NOCLKOUT
pragma target WDT DISABLED
pragma target MCLR EXTERNAL
EOF
}

# --- 1: the dynamic string TYPE is refused ---------------------------
pic12_head "$WORK/dyn.jal"
cat >> "$WORK/dyn.jal" << 'EOF'
var string s
forever loop
  s = "ab"
end loop
EOF
expect_gate "var string on 12f508" "$WORK/dyn.jal"

# --- 2: fixed strings are legal (static and direct operations) -------
pic12_head "$WORK/fixed.jal"
cat >> "$WORK/fixed.jal" << 'EOF'
var string*4 s = "abc"
var string*4 tags[2] = {"one","two"}
const string*3 tag = "abc"
var byte b
b = COUNT(s)
b = s[1]
b = tags[0][1]
forever loop
end loop
EOF
expect_clean "fixed STRING*N declaration/initialiser on 12f508" "$WORK/fixed.jal"

pic12_509_head "$WORK/ops.jal"
cat >> "$WORK/ops.jal" << 'EOF'
var string*4 s = "a" & "bc"
var string*4 t = "xyz"
var string*4 arr[2] = {"one","two"}
const string*3 c = "o" & "ne"
const string*3 ca[2] = {"abc","def"}
var volatile byte r = 0
s = c
s = t
s = "def"
s = "one"
arr[0] = "abc"
arr[1] = c
if (s == "xyz") & (arr[0] == "abc") & (arr[1] == "one") & (s != c) then
   r = 1
end if
if s == t then
   r = r + 2
end if
if s != arr[1] then
   r = r + 4
end if
s = "a" & "bc"
s = "abc" & "def"
s = 5
if s == "5" then
   r = r + 8
end if
s = ca[1]
if s == "def" then
   r = r + 16
end if
if c == "one" then
   r = r + 32
end if
s = 5 & "a"
if s == "5a" then
   r = r + 64
end if
forever loop
end loop
EOF
expect_clean "direct fixed-string operations on 12f509" "$WORK/ops.jal"

pic12_509_head "$WORK/formals.jal"
cat >> "$WORK/formals.jal" << 'EOF'
var string*4 s = "abc"
var volatile byte r = 0
procedure p(string*4 in out a) is
   a = "xyz"
   if a == "xyz" then
      r = 1
   end if
end procedure
procedure q(string*4 in a) is
   if a == "abc" then
      r = r + 4
   end if
end procedure
p(s)
if s == "xyz" then
   r = r + 2
end if
q("abc")
if s == "xyz" then
   r = r + 8
end if
forever loop
end loop
EOF
expect_clean "fixed-string formals and literal actuals on 12f509" "$WORK/formals.jal"

pic12_509_head "$WORK/runidx.jal"
cat >> "$WORK/runidx.jal" << 'EOF'
var string*4 s = "abc"
var string*4 arr[2] = {"one","two"}
const string*3 c = "one"
var volatile byte i = 1
var volatile byte b = 0
var byte j
var bit flag
for 4 using j loop
   b = b + s[j]
end loop
b = arr[1][i]
b = c[i]
s[i] = byte("x")
b = s[word(i)]
flag = true
b = s[flag]
s[flag] = byte("y")
forever loop
end loop
EOF
expect_clean "runtime fixed-string character indexing on 12f509" "$WORK/runidx.jal"

# demo_lib precedes jallib in $INC, so this exercises the demo_lib byref form
# of print_string with a fixed-string actual.
pic12_509_head "$WORK/printstr.jal"
cat >> "$WORK/printstr.jal" << 'EOF'
include print
var volatile byte dev = 0
print_string(dev, "abc")
forever loop
end loop
EOF
expect_clean "fixed-string print_string (byref signature) on 12f509" "$WORK/printstr.jal"

pic12_head "$WORK/readopen.jal"
cat >> "$WORK/readopen.jal" << 'EOF'
var string*4 s = "abc"
var volatile byte r = 0
procedure p(byte in x[]) is
   r = x[1]
end procedure
p(s)
forever loop
end loop
EOF
expect_clean "read-only open-array formal with a fixed string on 12f508" "$WORK/readopen.jal"

# --- 3: operations that still need indirect addressing --------------
pic12_head "$WORK/index.jal"
cat >> "$WORK/index.jal" << 'EOF'
var string*4 arr[2] = {"abc","def"}
var volatile byte i = 1
var volatile byte b = 0
b = arr[i][0]
forever loop
end loop
EOF
expect_gate "runtime string-array element index on 12f508" "$WORK/index.jal" "$MSG_BACKEND"

pic12_head "$WORK/constindex.jal"
cat >> "$WORK/constindex.jal" << 'EOF'
const string*3 c = "abc"
var volatile byte i = 1
c[i] = byte("x")
forever loop
end loop
EOF
expect_gate "const fixed-string character write on 12f508" "$WORK/constindex.jal" "cannot assign to a const fixed string"

pic12_head "$WORK/openarray.jal"
cat >> "$WORK/openarray.jal" << 'EOF'
var byte arr[4] = {1,2,3,4}
var volatile byte r = 0
procedure p(byte in x[]) is
   r = x[1]
end procedure
p(arr)
forever loop
end loop
EOF
expect_gate "plain byte-array actual to an open-array formal on 12f508" "$WORK/openarray.jal" "$MSG_BACKEND"

pic12_head "$WORK/openarrayout.jal"
cat >> "$WORK/openarrayout.jal" << 'EOF'
var string*3 s = "abc"
procedure p(byte in out str[], byte in pos) is
   str[pos] = 1
end procedure
p(s, 1)
forever loop
end loop
EOF
expect_gate "fixed string to writable open-array formal on 12f508" "$WORK/openarrayout.jal" "writes through it would corrupt the string"

pic12_head "$WORK/concat.jal"
cat >> "$WORK/concat.jal" << 'EOF'
var string*4 s = "abc"
var string*4 t = "xyz"
s = t & "q"
forever loop
end loop
EOF
expect_gate "runtime-length concatenation on 12f508" "$WORK/concat.jal" "$MSG_OP"

pic12_head "$WORK/numeric.jal"
cat >> "$WORK/numeric.jal" << 'EOF'
var byte n = 5
var string*4 s = "abc"
s = n
forever loop
end loop
EOF
expect_gate "runtime numeric conversion on 12f508" "$WORK/numeric.jal" "$MSG_OP"

pic12_head "$WORK/runidxsrc.jal"
cat >> "$WORK/runidxsrc.jal" << 'EOF'
var string*4 arr[2] = {"abc","def"}
var volatile byte i = 1
var string*4 s = "abc"
s = arr[i]
forever loop
end loop
EOF
expect_gate "runtime-indexed fixed-string source on 12f508" "$WORK/runidxsrc.jal" "$MSG_OP"

pic12_head "$WORK/relchain.jal"
cat >> "$WORK/relchain.jal" << 'EOF'
var string*4 s = "abc"
var string*4 t = "abc"
var byte b = 0
if s == t & "x" then
   b = 1
end if
forever loop
end loop
EOF
expect_gate "runtime-length comparison operand on 12f508" "$WORK/relchain.jal" "$MSG_OP"

# --- 4: including the strings library is refused --------------------
pic12_head "$WORK/lib.jal"
cat >> "$WORK/lib.jal" << 'EOF'
pragma target string_heap_size 16
include strings_dynamic
forever loop
end loop
EOF
expect_gate "include strings_dynamic on 12f508" "$WORK/lib.jal"

# --- 5..7: every other core is untouched ----------------------------
cat > "$WORK/14h.jal" << 'EOF'
include 16f1825
pragma target clock 32_000_000
pragma target OSC INTOSC_NOCLKOUT
pragma target PLLEN DISABLED
pragma target CLKOUTEN DISABLED
pragma target WDT DISABLED
pragma target MCLR EXTERNAL
pragma target LVP DISABLED
pragma target DEBUG DISABLED
pragma target BROWNOUT DISABLED
pragma target FCMEN DISABLED
pragma target IESO DISABLED
pragma string index byte
include strings_dynamic
var string s
procedure demo() is
   s = "ab"
end procedure
demo()
forever loop
end loop
EOF
expect_no_gate "16f1825 (14-bit hybrid) still accepts strings" "$WORK/14h.jal"

cat > "$WORK/14.jal" << 'EOF'
include 16f887
pragma target clock 8_000_000
pragma target OSC INTOSC_NOCLKOUT
pragma target WDT CONTROL
pragma target DEBUG DISABLED
pragma target BROWNOUT DISABLED
pragma target FCMEN DISABLED
pragma target IESO DISABLED
pragma target LVP DISABLED
pragma target MCLR EXTERNAL
WDTCON_SWDTEN = OFF
OSCCON_SCS = 0
enable_digital_io()
pragma target string_heap_size 16
pragma string index byte
include strings_dynamic
var string s
procedure demo() is
   s = "ab"
end procedure
demo()
forever loop
end loop
EOF
expect_no_gate "16f887 (14-bit) still accepts strings" "$WORK/14.jal"

cat > "$WORK/16.jal" << 'EOF'
include 18f4620
pragma target clock 20_000_000
pragma target OSC HS
pragma target WDT DISABLED
pragma target XINST DISABLED
pragma target DEBUG DISABLED
pragma target LVP DISABLED
pragma target MCLR EXTERNAL
pragma target string_heap_size 16
pragma string index byte
include strings_dynamic
var string s
procedure demo() is
   s = "ab"
end procedure
demo()
forever loop
end loop
EOF
expect_no_gate "18f4620 (16-bit) still accepts strings" "$WORK/16.jal"

# --- 8: a literal used as DATA stays legal on a 12-bit core ---------
# (the device files ship this shape themselves: PICTYPE[] = "12F508")
pic12_head "$WORK/data.jal"
cat >> "$WORK/data.jal" << 'EOF'
const byte ptype[] = "12F508"
var byte led
forever loop
  led = ptype[5]
end loop
EOF
expect_clean "const byte[] = literal still compiles on 12f508" "$WORK/data.jal"

# --- 9: COUNT() of a literal folds at compile time and stays legal --
pic12_head "$WORK/count.jal"
cat >> "$WORK/count.jal" << 'EOF'
var byte n
n = COUNT("hello")
forever loop
  n = n + 1
end loop
EOF
expect_clean "COUNT(literal) still folds on 12f508" "$WORK/count.jal"

echo ""
if [[ "$fails" -gt 0 ]]; then
  echo "RESULT: FAIL ($fails case(s))"
  exit 1
fi
echo "RESULT: PASS"
exit 0
