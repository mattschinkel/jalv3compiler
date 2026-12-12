#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# DX F1: strict JALV2_* switch parsing, the --features report, and the
# JALV2_FAT_POINTERS retirement.
#
#   1. the accepted on/off sets are case-insensitive and whitespace-tolerant
#      (`FALSE` and ` 0 ` mean OFF, not the old "anything not 0 is ON") --
#      carried by JALV2_ACCESS_AUDIT, a live switch;
#   2. an invalid value is ONE stderr line with the stable code JALV2-SWITCH,
#      the effective mode and the doc anchor, and the default is used;
#   3. --features / -v report the effective modes and exit; the fat engine is
#      always on and the retired switch is not a mode;
#   4. the retirement contract: an explicit `JALV2_FAT_POINTERS=0` is a
#      compile ERROR (one JALV2-RETIRED line, no image), an explicit on value
#      is ONE notice and compiles, and the default is silent;
#   5. the removed `pragma target fat_pointers` gets one error naming the
#      change (test_fat_pointer_deref.sh).
#
# Usage: unit-tests/test_env_switches.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0
LIBS='demo_lib;third_party/jallib/lib;sims/shared'
WITNESS="$REPO/sims/gpsim/16f887_gpsim_pointer_slot_chunked_elem.jal"
WIT14H="$REPO/sims/picsim/16f18857_picsim_fat_pointer.jal"

features() {  # features <log> [ENV=VAL ...]
  local log="$1"; shift
  ( cd "$REPO" && env "$@" "$CC" --features ) > "$log" 2>&1
}

fail() {
  echo "FAIL: $1"
  shift
  sed 's/^/     /' "$@" 2>/dev/null | head -6
  fails=$((fails + 1))
}

# --- 1. accepted sets (JALV2_ACCESS_AUDIT: a live boolean switch) --------
for spec in "JALV2_ACCESS_AUDIT=FALSE:off" "JALV2_ACCESS_AUDIT= 0 :off" \
            "JALV2_ACCESS_AUDIT=false:off" "JALV2_ACCESS_AUDIT=TRUE:on" \
            "JALV2_ACCESS_AUDIT=1:on" "JALV2_ACCESS_AUDIT=on:on"; do
  envspec=${spec%:*}; want=${spec##*:}
  log="$WORK/f_${envspec//[^A-Za-z0-9]/_}.log"
  features "$log" "$envspec"
  if grep -qE "access audit      : $want " "$log" \
      && ! grep -q 'JALV2-SWITCH' "$log"; then
    echo "ok   accepted value: $envspec -> $want"
  else
    fail "accepted value: $envspec -> $want" "$log"
  fi
done

# --- 2. the default report ------------------------------------------------
log="$WORK/default.log"
( cd "$REPO" && env -u JALV2_FAT_POINTERS \
    "$CC" --features ) > "$log" 2>&1
if grep -q 'fat pointers      : on  (always; JALV2_FAT_POINTERS is retired)' \
    "$log" \
    && ! grep -q 'JALV2-SWITCH' "$log" && ! grep -q 'JALV2-RETIRED' "$log"; then
  echo "ok   unset: fat pointers always on, no notice"
else
  fail "unset feature report" "$log"
fi

# --- 3. the invalid-value contract (one JALV2-SWITCH line) ----------------
log="$WORK/typo.log"
features "$log" "JALV2_ACCESS_AUDIT=flase"
sw_ct=$(grep -c 'JALV2-SWITCH' "$log" || true)
if [ "$sw_ct" -eq 1 ] \
    && grep -q 'JALV2-SWITCH: JALV2_ACCESS_AUDIT' "$log" \
    && grep -q 'is not on/off' "$log" \
    && grep -q 'one-access-model.md#feature-switches' "$log" \
    && grep -qE 'access audit      : off ' "$log"; then
  echo "ok   invalid value: one JALV2-SWITCH line and the default mode"
else
  fail "invalid value contract (warnings=$sw_ct)" "$log"
fi
# the same typo through a compile (the switch is read many times): still one
log="$WORK/typo_compile.log"
( cd "$REPO" && JALV2_ACCESS_AUDIT=flase "$CC" -s "$LIBS" -no-codfile \
    -asm "$WORK/typo.asm" -hex "$WORK/typo.hex" "$WIT14H" ) > "$log" 2>&1
sw_ct=$(grep -c 'JALV2-SWITCH' "$log" || true)
if [ "$sw_ct" -eq 1 ] && grep -q '^0 errors' "$log"; then
  echo "ok   invalid value: warned exactly once across a compile"
else
  fail "invalid value warning count across a compile (warnings=$sw_ct)" "$log"
fi

# --- 4. --features / -v exist --------------------------------------------
log="$WORK/alias.log"
( cd "$REPO" && "$CC" -v ) > "$log" 2>&1
if grep -q 'JALV2 feature switches' "$log"; then
  echo "ok   -v reports the feature switches"
else
  fail "-v report" "$log"
fi

# --- 5. the retirement contract ------------------------------------------
# =1: one notice, compile succeeds, fat tables present
log="$WORK/retired_on.log"
( cd "$REPO" && JALV2_FAT_POINTERS=1 "$CC" -s "$LIBS" -no-codfile \
    -asm "$WORK/retired_on.asm" -hex "$WORK/retired_on.hex" "$WITNESS" ) \
    > "$log" 2>&1
ret_ct=$(grep -c 'JALV2-RETIRED' "$log" || true)
if [ "$ret_ct" -eq 1 ] \
    && grep -q 'JALV2_FAT_POINTERS is retired and ignored' "$log" \
    && grep -q '^0 errors' "$log" \
    && grep -qE '_pic_fat_desc_tbl|_pic_fat_desc_1' "$WORK/retired_on.asm"; then
  echo "ok   =1: one JALV2-RETIRED notice and a normal fat compile"
else
  fail "retired on value (notices=$ret_ct)" "$log"
fi

# unset: silent, fat tables present
log="$WORK/default_compile.log"
( cd "$REPO" && env -u JALV2_FAT_POINTERS "$CC" -s "$LIBS" -no-codfile \
    -asm "$WORK/default.asm" -hex "$WORK/default.hex" "$WITNESS" ) > "$log" 2>&1
if ! grep -q 'JALV2-RETIRED\|JALV2-NOTICE' "$log" \
    && grep -q '^0 errors' "$log" \
    && grep -qE '_pic_fat_desc_tbl|_pic_fat_desc_1' "$WORK/default.asm"; then
  echo "ok   unset: no notice, fat tables by default"
else
  fail "default compile notices" "$log"
fi

# =0 spellings: one error line each, compile fails, no image
for spec in "JALV2_FAT_POINTERS=0" "JALV2_FAT_POINTERS=FALSE" \
            "JALV2_FAT_POINTERS= 0 " "JALV2_FAT_POINTERS=off"; do
  asm="$WORK/retired_off.asm"; hex="$WORK/retired_off.hex"
  rm -f "$asm" "$hex"
  log="$WORK/off_${spec//[^A-Za-z0-9]/_}.log"
  if ( cd "$REPO" && env "$spec" "$CC" -s "$LIBS" -no-codfile \
      -asm "$asm" -hex "$hex" "$WITNESS" ) > "$log" 2>&1; then
    fail "retired off value was accepted: $spec" "$log"
  elif ! grep -q 'JALV2-RETIRED: JALV2_FAT_POINTERS no longer selects the classic' \
      "$log"; then
    fail "retired off value has no diagnostic: $spec" "$log"
  elif [ -f "$hex" ]; then
    fail "retired off value installed an image: $spec"
  else
    echo "ok   $spec: compile error, one retirement diagnostic, no image"
  fi
done

# the old classic-mode deprecation notice is gone
if grep -q 'JALV2-NOTICE' "$WORK/default_compile.log"; then
  fail "the classic-mode JALV2-NOTICE is still printed"
else
  echo "ok   no classic-mode deprecation notice"
fi

if (( fails )); then
  echo "FAIL: $fails switch check(s)"
  exit 1
fi
echo "ok   JALV2 switch parsing and the fat-switch retirement"
