#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# CLI pin for -dev_options.  The developer sub-command carries its value
# either as the next argument or after '=', and the '=' form must work in
# every argument position, including as the LAST argument (it used to be
# rejected with "Required parameter to dev_options is missing!" because the
# inline-value rule was tied to the "no-" prefix instead of to the option).
#
# The pin also keeps the negative cases honest -- a missing, empty or
# unknown sub-command is a usage error -- and proves the syntax mode stops
# after the pointer slot bind check.  Because the mode emits nothing, it
# must also leave the tree alone: a syntax probe creates no asm/hex/lst
# targets and a previous image at the same paths survives byte-identically
# (opening the targets before the parse used to empty the asm and replace
# the hex with the EOF record).  A named -log still works.
#
# Usage: unit-tests/test_dev_options_cli.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0
INC='demo_lib;third_party/jallib/lib;sims/shared'
WITNESS=sims/gpsim/16f887_gpsim_pointer_slot_chunked_elem.jal

fail() {
  echo "FAIL: $1"
  shift
  sed 's/^/     /' "$@" 2>/dev/null | tail -6
  fails=$((fails + 1))
}

run() {  # run <log> <args...>; returns the compiler's status
  local log="$1"
  shift
  ( cd "$REPO" && "$CC" -s "$INC" -no-codfile "$@" ) > "$log" 2>&1
}

expect_ok() {  # expect_ok <name> <log> <args...>
  local name="$1" log="$2"
  shift 2
  if run "$log" "$@"; then
    if grep -q 'parse finished OK' "$log"; then
      echo "ok   $name"
    else
      fail "$name: no parse report" "$log"
    fi
  else
    fail "$name: refused" "$log"
  fi
}

expect_same() {  # expect_same <name> <path> <saved copy>
  local name="$1" path="$2" saved="$3"
  if cmp -s "$path" "$saved"; then
    echo "ok   $name"
  else
    fail "$name: changed or disappeared" "$path"
  fi
}

# --- the '=' form works before the source and as the last argument ---------
# Fresh targets: the probe must not create any of them.
expect_ok "-dev_options=syntax before the source" \
  "$WORK/before.log" \
  -asm "$WORK/before.asm" -hex "$WORK/before.hex" -lst "$WORK/before.lst" \
  -dev_options=syntax "$WITNESS"

expect_ok "-dev_options=syntax as the last argument" \
  "$WORK/after.log" \
  -asm "$WORK/after.asm" -hex "$WORK/after.hex" -lst "$WORK/after.lst" \
  "$WITNESS" \
  -dev_options=syntax

# --- the space form keeps working ------------------------------------------
expect_ok "-dev_options syntax as the last arguments" \
  "$WORK/space.log" \
  -asm "$WORK/space.asm" -hex "$WORK/space.hex" -lst "$WORK/space.lst" \
  "$WITNESS" \
  -dev_options syntax

# --- syntax mode creates no output targets --------------------------------
if [[ -e "$WORK/before.asm" || -e "$WORK/before.hex" || -e "$WORK/before.lst" \
      || -e "$WORK/after.asm" || -e "$WORK/after.hex" || -e "$WORK/after.lst" \
      || -e "$WORK/space.asm" || -e "$WORK/space.hex" || -e "$WORK/space.lst" ]]; then
  fail "syntax mode created an output target"
else
  echo "ok   syntax mode creates no asm/hex/lst"
fi

# --- a previous image survives a syntax probe ------------------------------
# Control: a normal compile installs one, so the survival check below cannot
# pass vacuously on missing files.
if run "$WORK/control.log" -asm "$WORK/keep.asm" -hex "$WORK/keep.hex" \
    -lst "$WORK/keep.lst" "$WITNESS" \
    && [[ -s "$WORK/keep.asm" ]] && [[ -s "$WORK/keep.hex" ]]; then
  echo "ok   control compile installs an image"
else
  fail "control compile did not install an image" "$WORK/control.log"
fi
cp "$WORK/keep.asm" "$WORK/keep.asm.orig"
cp "$WORK/keep.hex" "$WORK/keep.hex.orig"

expect_ok "syntax probe over an existing image" \
  "$WORK/keep.log" \
  -asm "$WORK/keep.asm" -hex "$WORK/keep.hex" -lst "$WORK/keep.lst" \
  -dev_options=syntax "$WITNESS"
expect_same "asm survives a syntax probe" "$WORK/keep.asm" "$WORK/keep.asm.orig"
expect_same "hex survives a syntax probe" "$WORK/keep.hex" "$WORK/keep.hex.orig"

# --- a failing parse also leaves the image alone ---------------------------
# The error path used to delete the target asm outright.
printf 'include 16f887\nmain is\n  var byte x\n  x =\nend\n' > "$WORK/bad.jal"
if run "$WORK/bad_run.log" -asm "$WORK/keep.asm" -hex "$WORK/keep.hex" \
    -dev_options=syntax "$WORK/bad.jal"; then
  fail "a failing parse was accepted"
elif ! grep -q 'errors' "$WORK/bad_run.log"; then
  fail "a failing parse reported no errors" "$WORK/bad_run.log"
else
  expect_same "asm survives a failing syntax probe" \
    "$WORK/keep.asm" "$WORK/keep.asm.orig"
  expect_same "hex survives a failing syntax probe" \
    "$WORK/keep.hex" "$WORK/keep.hex.orig"
fi

# --- a named -log is still opened -----------------------------------------
expect_ok "syntax probe with -log" \
  "$WORK/logrun.log" \
  -asm "$WORK/log.asm" -hex "$WORK/log.hex" -log "$WORK/probe.log" \
  -dev_options=syntax "$WITNESS"
if [[ -s "$WORK/probe.log" ]] && grep -q '0 errors, 0 warnings' "$WORK/probe.log"; then
  echo "ok   -log receives the parse report"
else
  fail "-log was not written" "$WORK/probe.log"
fi

# --- negative cases --------------------------------------------------------
expect_usage_error() {  # expect_usage_error <name> <message> <args...>
  local name="$1" want="$2" log
  shift 2
  log="$WORK/neg_$(echo "$name" | tr -c 'A-Za-z0-9' '_').log"
  if run "$log" "$@"; then
    fail "$name was accepted" "$log"
  elif ! grep -qF -- "$want" "$log"; then
    fail "$name: no diagnostic '$want'" "$log"
  else
    echo "ok   $name is refused ($want)"
  fi
}

expect_usage_error "-dev_options with no mode" \
  "Required parameter to dev_options is missing" "$WITNESS" -dev_options
expect_usage_error "-dev_options=" \
  "empty subcommand" -dev_options= "$WITNESS"
expect_usage_error "-dev_options=bogus" \
  'unknown dev_options subcommand "bogus"' -dev_options=bogus "$WITNESS"

if [[ "$fails" -ne 0 ]]; then
  echo "FAILED: $fails"
  exit 1
fi
echo "PASS: dev_options CLI"
