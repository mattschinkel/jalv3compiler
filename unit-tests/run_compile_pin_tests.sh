#!/usr/bin/env bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
# Aggregate gate for the compile-pin regression scripts under unit-tests/.
#
# These scripts existed as documented "pins" in fix docs and the project notes
# (each one guards a specific diagnostic or codegen shape) but NOTHING
# ran them: the tiered ladder only invoked the task canaries, the three
# runtime suites, the negative table and the MX clock words.  A pin that
# is never executed silently rots -- two of them had already broken
# (stale sample/include paths) before this runner was added.
#
# Usage: unit-tests/run_compile_pin_tests.sh [--compile-only]
#        [--fast-pins|--slow-pins] [--jobs N] [--fail-fast] [compiler]
# Exit:  0 = every selected pin passed, 1 = at least one pin failed/missing.
#
# Tiers: the default is the complete set.  --fast-pins runs the deterministic
# compile/shape/parser groups; --slow-pins runs the deferred groups (runtime
# gpsim/QEMU, fuzz, plan-gate, access-recipe).  L1 runs --fast-pins and L2
# runs --slow-pins; the union is the full pin set.  The L3 sanitizer build and
# corpus are separate gates in run_gates.sh, not pin groups.
#
# --compile-only skips the four groups that execute gpsim / QEMU.  The CI
# runner has no simulators (they stay local by design), so its pin step uses
# this mode; a developer box runs the selected tier.
#
# --jobs N runs independent groups concurrently (default JALV2_PIN_JOBS=8).
# Each group has its own log and timeout; results print as they finish with
# their elapsed time.  --fail-fast stops launching new groups after the first
# failure (already-running groups are allowed to finish and report).
#
# The compiler defaults to bin/beta/jalv3-x86-64; the gate runner passes its
# pinned compiler snapshot so a mid-run rebuild cannot mix binaries.  A
# relative path is made absolute here because several pin scripts `cd` into a
# scratch directory before invoking the compiler.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC="$ROOT/bin/beta/jalv3-x86-64"
compile_only=0
pin_tier=all
PIN_JOBS="${JALV2_PIN_JOBS:-8}"
PIN_FAIL_FAST=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    --compile-only) compile_only=1; shift ;;
    --fast-pins)    pin_tier=fast; shift ;;
    --slow-pins)    pin_tier=slow; shift ;;
    --jobs)
      [[ $# -ge 2 ]] || { echo "error: --jobs needs a count" >&2; exit 2; }
      PIN_JOBS="$2"; shift 2 ;;
    --jobs=*)       PIN_JOBS="${1#*=}"; shift ;;
    --fail-fast)    PIN_FAIL_FAST=1; shift ;;
    --)             shift; break ;;
    -*)             echo "unknown option: $1" >&2; exit 2 ;;
    *)              CC="$1"; shift ;;
  esac
done
if [[ "$CC" != /* ]]; then
  CC="$(cd "$(dirname "$CC")" && pwd)/$(basename "$CC")" || exit 2
fi
if ! [[ "$PIN_JOBS" =~ ^[0-9]+$ ]] || (( PIN_JOBS < 1 )); then
  echo "error: --jobs must be a positive integer: $PIN_JOBS" >&2
  exit 2
fi
PIN_TIMEOUT="${JALV2_PIN_TIMEOUT:-600}"
LOG_DIR="$(mktemp -d "${TMPDIR:-/tmp}/jalv2_pins-XXXXXX")"
JOB_DIR="$LOG_DIR/jobs"
STATUS_DIR="$LOG_DIR/status"
PIN_STATS_FILE="$(mktemp "${TMPDIR:-/tmp}/jalv2_pin_stats-XXXXXX")"
mkdir -p "$JOB_DIR" "$STATUS_DIR"
trap 'rm -rf "$LOG_DIR" "$PIN_STATS_FILE"' EXIT

fails=()
checked=0
reported=0
skipped=0
tier_skipped=0
STOP_LAUNCH=0

if [[ ! -x "$CC" ]]; then
  echo "error: compiler not executable: $CC" >&2
  exit 2
fi

# The build-deps group runs make, which can replace the repo compiler while
# parallel pin groups are still executing.  Pin every group to a private copy
# so that rebuild cannot change the binary mid-run (the gate runner already
# does this for the tiers around us; this also makes standalone runs safe).
PIN_SNAP_CC="$LOG_DIR/jalv3-x86-64"
if ! cp -p "$CC" "$PIN_SNAP_CC"; then
  echo "error: could not snapshot compiler: $CC" >&2
  exit 2
fi
CC="$PIN_SNAP_CC"

shopt -s nullglob

# Groups that require simulators, fuzz campaigns, the plan baselines or the
# access-recipe surface belong to the deferred tier.  Everything else is
# deterministic compile/shape work and is safe in the L1 fast tier.
is_slow_pin_group() {
  case "$1" in
    front_ir_parity|front_ir_pic32|front_ir_esp32|isr_source_wiring) return 0 ;;
    malformed_input_fuzz|malformed_input_fuzz_multi) return 0 ;;
    access_plan_gate|access_plan_gate_pic32|access_plan_gate_esp32) return 0 ;;
    access_recipes|access_recipe) return 0 ;;
    *) return 1 ;;
  esac
}

should_run_group() {
  case "$pin_tier" in
    all)  return 0 ;;
    fast) if is_slow_pin_group "$1"; then return 1; else return 0; fi ;;
    slow) is_slow_pin_group "$1" ;;
  esac
}

skip_runtime() { # name
  echo "skip $1 (runtime gate; --compile-only)"
  skipped=$((skipped + 1))
}

record_pin_result() { # name result duration_s
  printf '%s\t%s\t%s\n' "$1" "$2" "$3" >> "$PIN_STATS_FILE"
}

report() { # name log rc duration_s
  local name="$1" log="$2" rc="$3" duration="${4:-0.000}"
  reported=$((reported + 1))
  if [[ "$rc" -eq 0 ]]; then
    echo "ok   $name (${duration}s) [$reported/$checked]"
    record_pin_result "$name" pass "$duration"
  else
    echo "FAIL $name (rc=$rc, ${duration}s) [$reported/$checked]"
    tail -60 "$log" | sed 's/^/     /'
    fails+=("$name")
    record_pin_result "$name" fail "$duration"
    if (( PIN_FAIL_FAST )); then
      STOP_LAUNCH=1
    fi
    # In CI the step log needs a token to read; an annotation is visible
    # through the public API, so name the group and the first failure line.
    if [[ -n "${GITHUB_ACTIONS:-}" ]]; then
      local detail
      detail=$(grep -m1 -E 'FAIL|error:|Error|assert' "$log" 2>/dev/null \
               | tr '\r\n' '  ' | cut -c1-300)
      echo "::error title=compile pin group failed::${name} (rc=${rc}) ${detail}"
    fi
  fi
}

register_job() { # name command...
  local name="$1"; shift
  checked=$((checked + 1))
  local id="$checked"
  printf '%s\n' "$name" > "$JOB_DIR/$id.name"
  {
    echo '#!/bin/bash'
    printf 'exec'
    printf ' %q' "$@"
    echo
  } > "$JOB_DIR/$id.sh"
  chmod +x "$JOB_DIR/$id.sh"
}

register_missing_job() { # name script
  local name="$1" script="$2"
  checked=$((checked + 1))
  local id="$checked"
  printf '%s\n' "$name" > "$JOB_DIR/$id.name"
  {
    echo '#!/bin/bash'
    printf 'echo %q >&2\n' "FAIL $name: missing $script"
    echo 'exit 1'
  } > "$JOB_DIR/$id.sh"
  chmod +x "$JOB_DIR/$id.sh"
}

# run_sh NAME SCRIPT [args...]
run_sh() {
  local name="$1" script="$2"
  shift 2
  if ! should_run_group "$name"; then
    tier_skipped=$((tier_skipped + 1))
    return
  fi
  if [[ ! -f "$ROOT/$script" ]]; then
    register_missing_job "$name" "$script"
    return
  fi
  register_job "$name" "$ROOT/$script" "$@"
}

# run_py NAME SCRIPT [args...]
run_py() {
  local name="$1" script="$2"
  shift 2
  if ! should_run_group "$name"; then
    tier_skipped=$((tier_skipped + 1))
    return
  fi
  if [[ ! -f "$ROOT/$script" ]]; then
    register_missing_job "$name" "$script"
    return
  fi
  register_job "$name" python3 "$ROOT/$script" "$@"
}

# run_movlb: the MOVLB pin takes the compiler through $JALV2.
run_movlb() {
  if ! should_run_group "skip_verify_movlb"; then
    tier_skipped=$((tier_skipped + 1))
    return
  fi
  register_job "skip_verify_movlb" env JALV2="$CC" \
    bash "$ROOT/unit-tests/test_skip_verify_movlb_regression.sh"
}

run_job_bg() { # id name
  local id="$1" name="$2"
  local t0 t1 rc dur_ms
  t0=$(date +%s%N)
  timeout "$PIN_TIMEOUT" bash "$JOB_DIR/$id.sh" >"$LOG_DIR/$name.log" 2>&1
  rc=$?
  t1=$(date +%s%N)
  dur_ms=$(( (t1 - t0) / 1000000 ))
  printf '%s\t%d.%03d\n' "$rc" "$((dur_ms / 1000))" "$((dur_ms % 1000))" \
    > "$STATUS_DIR/$id"
}

run_jobs() {
  local total=$checked
  local launched=0 next status id name rc dur_s
  local -A seen=()
  while (( reported < total )); do
    while (( launched < total && (launched - reported) < PIN_JOBS \
             && STOP_LAUNCH == 0 )); do
      next=$((launched + 1))
      name=$(cat "$JOB_DIR/$next.name")
      run_job_bg "$next" "$name" &
      launched=$((launched + 1))
    done
    if (( launched == reported )); then
      break
    fi
    wait -n || true
    for status in "$STATUS_DIR"/*; do
      id="${status##*/}"
      [[ -n "${seen[$id]:-}" ]] && continue
      IFS=$'\t' read -r rc dur_s < "$status" || { rc=1; dur_s=0.000; }
      name=$(cat "$JOB_DIR/$id.name")
      seen[$id]=1
      report "$name" "$LOG_DIR/$name.log" "$rc" "$dur_s"
    done
  done
}

# GATE MODE (2026-11-24): the fat-pointer engine is the default and the
# JALV2_FAT_POINTERS=0 rollback is being retired, so every baseline pin must
# run in the engine's own mode.  No baseline script may pin the retired
# switch: an ambient value would either be ignored (silent) or warn, and the
# baseline would not state why its expectations are what they are.
for _s in test_openarray_chunked_pins.sh test_multibank_array_errors.sh \
          test_alloc_capacity.sh test_access_recipe.sh run_plan_gate.sh \
          run_access_matrix.sh core_feature_matrix.py; do
  if grep -qE '^[[:space:]]*(export[[:space:]]+)?JALV2_FAT_POINTERS=' \
      "$ROOT/unit-tests/$_s"; then
    echo "FAIL: gate-mode pin: $_s still pins JALV2_FAT_POINTERS" >&2
    exit 2
  fi
done

cd "$ROOT" || exit 2

echo "compile-pin gate: compiler=$CC tier=$pin_tier jobs=$PIN_JOBS"

# String / parser diagnostics
run_sh string_error_paths          unit-tests/test_string_error_paths.sh "$CC"
# A const actual through a byref formal emits ONE lookup table per const, not
# one per call site: the byref `_byrefargN` view has no ROM of its own and
# must share the flash-const master's table.
run_sh byref_const_lookup_dedup    unit-tests/test_byref_const_lookup_dedup.sh "$CC"
# Constant `_is_*()` relations must fold all the way to an unconditional/
# absent branch; several nested predicates cost the same as the hand-written
# body, while mixed actual types keep the runtime tag.
run_sh byref_is_fold_branches     unit-tests/test_byref_is_fold_branches.sh "$CC"
# A folded `_is_*` used inside `&'/`|' with a runtime condition must disappear:
# the uniform expression costs the same as the hand-written condition.
run_sh byref_is_fold_logical      unit-tests/test_byref_is_fold_logical.sh "$CC"
# Full tag predicate set (qword/oword/float/signed/array-element/pointer):
# uniform calls fold the tag; a mixed call keeps it.
run_sh byref_is_full_set          unit-tests/test_byref_is_full_set.sh "$CC"
# A pointer actual with a wider numeric/float pointee passes through the
# byref byte view; uniform calls fold the tag.
run_sh byref_ptr_wide            unit-tests/test_byref_ptr_wide.sh "$CC"
# A BANKED array actual for a byref formal must hand the formal the actual's
# chunk map.  The actual is a `_byrefargN` VIEW whose map lives on its master,
# so a copy that looked the map up by the view found nothing and the
# placement's propagation fixpoint spun forever (`big[97+]` on 16F877).
# docs/fixes/2026/fix_byref_banked_array_hang_20261209.md
run_sh byref_banked_actual       unit-tests/test_byref_banked_actual.sh "$CC"
# A formal serving two different banked layouts walks a runtime chunk map.
# The walk was FSR0-only (PIC18/14H), so the classic 14-bit cores emitted
# `_fsr0l`/`_fsr0h` and failed; they now walk through _fsr/IRP, and a
# string-view map is sized for its 4-byte header.
# docs/fixes/2026/fix_classic_runtime_chunkmap_20261210.md
run_sh classic_runtime_chunkmap  unit-tests/test_classic_runtime_chunkmap.sh "$CC"
# A dynamic string with a <= 64-byte heap passed to a classic 14-bit ARRAY
# formal must be handed over as the payload VIEW, not a bare pointer: a pointer
# carries no layout, so a callee that also serves a banked array addressed it
# linearly (silent wrong byte).  Also pins the string-view map sizing and the
# "differing single-chunk layouts still need a runtime map" rule.
# docs/fixes/2026/fix_string_banked_smallheap_classic_20261210.md
run_sh string_banked_smallheap   unit-tests/test_string_banked_smallheap.sh "$CC"
# A chunked USER ARRAY and a plain POINTER fed to ONE byref array formal: the
# pointer actual sets PTR_LOOKUP on the shared formal, and the element access
# used to take the pointer-class linear path (the array call crossed its bank
# runs).  A formal with a runtime chunk map now routes to the walk; the pointer
# call walks the map's count-0 LINEAR marker.
# docs/fixes/2026/fix_array_pointer_formal_20261210.md
run_sh array_pointer_formal    unit-tests/test_array_pointer_formal.sh "$CC"
# Core x feature matrix: the tag / masked-predicate / logical folds are
# policy, not a classic-PIC pass -- they are registered once in the pfile
# vectors and must fire on 12/14/18F/PIC32/ESP32 alike.  Each core also
# states what it cannot lower (n/a) or refuses (diagnostic pinned), so a
# shared pass can never silently stop running on one back end.
run_py core_feature_matrix        unit-tests/core_feature_matrix.py --compiler "$CC"
# Typed front-end semantic subscript layer (the retired JALV2_FRONT_IR
# switch is gone; the layer is the only lowering): the clone witnesses run
# under gpsim and must keep passing as the single-arm pin.  The next two are
# the same runtime equivalence on the flat 32-bit (PIC32/ESP32) back ends.
if [[ "$compile_only" -eq 0 ]]; then
  run_sh front_ir_parity           unit-tests/test_front_ir_parity.sh "$CC"
  run_sh front_ir_pic32            unit-tests/test_front_ir_parity_pic32.sh "$CC"
  run_sh front_ir_esp32            unit-tests/test_front_ir_parity_esp32.sh "$CC"
else
  skip_runtime front_ir_parity
  skip_runtime front_ir_pic32
  skip_runtime front_ir_esp32
fi
run_sh asm_32bit                   unit-tests/test_asm_32bit_pin.sh "$CC"
# The finer alias attribution: the distinct-global clone is allowed, the
# same-string case is still refused.
run_sh front_ir_clone_builtin      unit-tests/test_front_ir_clone_builtin.sh "$CC"
# Public `string_*` helper calls are outlined through the strings_dynamic
# forwarder (one shared body, ~21 words/site) instead of expanding the whole
# builtin body (~740 words/site). docs/fixes/fix_string_outline_calls.md.
run_sh string_outline_calls         unit-tests/test_string_outline_calls.sh "$CC"
# Phase 4b: EVERY user-level string store must lower to the shared body (the
# ~500-word inline expansion stays legal only inside the forwarder itself, per
# the measurement recorded in docs/fixes/full_ir_phase4_decision_*).
run_sh string_store_outline_coverage unit-tests/test_string_store_outline_coverage.sh "$CC"
# A 'put/'get accessor used inside its own body compiles to a self-call (an
# unbounded hardware-stack recursion, silently) -- refused with one message.
run_sh accessor_self_recursion     unit-tests/test_accessor_self_recursion.sh "$CC"
run_sh pic12_strings               unit-tests/test_pic12_strings.sh "$CC"
run_sh string_heap_sizing          unit-tests/test_string_heap_sizing.sh "$CC"
run_sh string_formal_literals      unit-tests/test_string_formal_literals.sh "$CC"
# Open-array formal CHUNK-MAP ambiguity: a formal serving two different
# multi-bank actuals walks only the first one's chunks (silently read the
# first string's text); the compiler's `_strargN` buffer is the case the
# author can act on (docs/fixes/2026/fix_openarray_formal_chunk_map.md).
run_sh string_arg_chunk_map        unit-tests/test_string_arg_chunk_map.sh "$CC"
# `at <string-var>` aliases the handle (fixed RAM), never the heap payload,
# so it is refused; the byref-formal overlay aliases the payload and stays.
# docs/fixes/2026/fix_at_string_overlay_reject_20261118.md
run_sh at_string_overlay_reject    unit-tests/test_at_string_overlay_reject.sh "$CC"
# The USER-array half of the same defect: a formal fed two different multi-bank
# user arrays addressed the second one with the first one's bank math.  Now
# every such formal owns a map that each call site fills (and none is created
# for a single layout -- the inertness the corpus relies on).
# docs/fixes/2026/fix_openarray_user_array_percall.md
run_sh openarray_user_array_percall unit-tests/test_openarray_user_array_percall.sh "$CC"
# docs/fixes/2026/fix_openarray_out_formals.md
run_sh openarray_out_params unit-tests/test_openarray_out_params.sh "$CC"
# docs/fixes/2026/fix_openarray_pointer_store.md
run_sh openarray_pointer_store unit-tests/test_openarray_pointer_store.sh "$CC"
# docs/fixes/2026/fix_open_bit_formal_out.md
run_sh open_bit_out_refused unit-tests/test_open_bit_out_refused.sh "$CC"
run_sh error_hook                  unit-tests/test_error_hook.sh "$CC"
run_sh optional_params_negative    unit-tests/test_optional_params_negative.sh "$CC"
run_sh optional_empty_string       unit-tests/test_optional_empty_string.sh "$CC"
run_py proc_entry_bsr              unit-tests/test_proc_entry_bsr.py --compiler "$CC"
run_sh include_runtime_error       unit-tests/test_include_runtime_error.sh "$CC"
run_sh print_shadow_negative      unit-tests/test_print_shadow_negative.sh "$CC"
run_sh openarray_chunked_pins    unit-tests/test_openarray_chunked_pins.sh "$CC"
run_sh label_leak_clean            unit-tests/test_label_leak_clean.sh "$CC"
run_py helper_entry_bsr            unit-tests/test_helper_entry_bsr.py --compiler "$CC"
# Compiler-owned names are reserved and a malformed _string_heap_size reports
# ONCE, not as a cascade (fix_reserved_internal_names, the internal-name guard
# family). The exact error count is part of the contract.
run_sh reserved_internal_names    unit-tests/test_reserved_internal_names.sh "$CC"

# Malformed input must fail with DIAGNOSTICS, never a signal (SIGABRT/SIGSEGV).
# The fixture pin covers the two known entries into the p-code builder's
# missing-operand path; the fuzz run is the broad sweep. Both are DETERMINISTIC
# (fixed seed + fixed input count) and the fuzz job fails on any crash or hang.
# docs/fixes/fix_malformed_input_clean.md.
run_sh malformed_input_clean       unit-tests/test_malformed_input_clean.sh "$CC"
# Shape-pathological inputs the mutating fuzzer cannot generate (deep
# nesting, 2000 blocks, 1 MB arrays, binary junk). Every entry pins a
# defect found by hand: unbounded parser recursion (SIGSEGV), the 1000-block
# map cap that printed ERROR and exited 0, and the 1024-byte clamp that
# silently skipped BSS clearing. docs/fixes/2026/fix_bounded_parser_recursion.md,
# docs/fixes/fix_data_area_map_guards.md.
run_sh adversarial_inputs          unit-tests/test_adversarial_inputs.sh "$CC"
# Address-space exhaustion is a clean fatal exit (one line, exit 1, no signal,
# no half-built-program diagnostics, no leftover HEX): fix_oom_policy +
# fix_compiler_oom_null_guards. Enforced with ulimit -v on a corpus giant.
run_sh oom_policy                  unit-tests/test_oom_policy.sh "$CC"
run_py malformed_input_fuzz        unit-tests/fuzz_jal_inputs.py --compiler "$CC" \
  --inputs 4000 --seed 20261030 --minutes 30 --out-dir tmp/fuzz_gate
# A4: the SAME sweep through the in-process seam (JAL_MULTI), which compiles a
# whole batch in one process. It is also this gate's only coverage of the
# multi-file path and of jal_reset_between_compiles() under load.
run_py malformed_input_fuzz_multi  unit-tests/fuzz_jal_inputs.py --compiler "$CC" \
  --inputs 2000 --seed 20261030 --minutes 30 --in-process --batch 100 \
  --out-dir tmp/fuzz_gate_multi

# Storage / allocation / target rules
run_sh pointer_bind_semantics      unit-tests/test_pointer_bind_semantics.sh "$CC"
# The bind enforces the pointee signature: a scalar pointee takes a variable
# of the same signature (or an element / scalar pseudo-variable), never an
# array or a string.  docs/fixes/fix_pointer_bind_signature.md.
run_sh pointer_bind_signature      unit-tests/test_pointer_bind_signature.sh "$CC"
run_sh pointer_pseudo_binds        unit-tests/test_pointer_pseudo_binds.sh "$CC"
run_sh multibank_array_errors      unit-tests/test_multibank_array_errors.sh "$CC"
run_sh pic_data_alloc_padding      unit-tests/test_pic_data_alloc_padding.sh "$CC"
run_sh pic_shared_window_pins      unit-tests/test_pic_shared_window_pins.sh "$CC"
# PIC32 explicit `at` RAM pins must reserve their ranges too.  KSEG0 and
# KSEG1 spellings of the same physical address both count.
run_sh pic32_pin_reservation       unit-tests/test_pic32_pin_reservation.sh "$CC"
run_sh pointer_array_capacity      unit-tests/test_pointer_array_capacity.sh "$CC"
run_sh pointer_array_chunk_init    unit-tests/test_pointer_array_chunk_init.sh "$CC"
run_sh fat_pointer_tags           unit-tests/test_fat_pointer_tags.sh "$CC"
run_sh fat_pointer_deref          unit-tests/test_fat_pointer_deref.sh "$CC"
run_sh alloc_segment_audit        unit-tests/test_alloc_segment_audit.sh "$CC"
run_sh alloc_capacity             unit-tests/test_alloc_capacity.sh "$CC"
# A3 increment 1: an ISR / indirect frame that cannot fit one bank window is
# refused, never laid out from VARIABLE_BASE_UNKNOWN (silent aliasing before).
run_sh frame_overflow             unit-tests/test_frame_overflow.sh "$CC"
run_sh access_audit               unit-tests/test_access_audit.sh "$CC"
# ENG S1: -explain-access / -dump-plan CLI validation (line grammar, path,
# unreadable source, unwritable dump with atomic output, happy paths).
run_sh access_cli                 unit-tests/test_access_cli.sh "$CC"
# The -dev_options CLI: the '=' form works in every argument position,
# including as the last argument, and the mode still refuses a missing,
# empty or unknown sub-command without generating code.
run_sh dev_options_cli            unit-tests/test_dev_options_cli.sh "$CC"
# Phase 4: the ISR source bodies dispatch on QEMU and their negative
# controls (mismatched CPU route, muted source, priority 0) do not.
if [[ "$compile_only" -eq 0 ]]; then
  run_sh isr_source_wiring        unit-tests/test_isr_source_wiring.sh "$CC"
else
  skip_runtime isr_source_wiring
fi
# Phase 7: the string-clone eligibility decision after the body_pos
# marker was deleted (forward/defined, guarded, empty, call-before-body).
run_sh proc_clone_eligibility     unit-tests/test_proc_clone_eligibility.sh "$CC"
# The clone's per-formal flavour mask: member-index bits (0x4 at 1 formal,
# 0x400000000000 at 23, 0x4000000000000000 at 31) and the clean refusal
# past the 64-bit mask (32 formals).  Runtime width: the ESP32 witness.
run_sh string_clone_mask          unit-tests/test_string_clone_mask.sh "$CC"
# The 24+ open-array formal data-layout collapse: the 24-formal frame's
# shared placement once underflowed pic_blist_remove and left a phantom
# free node, aliasing every global onto the heap at 0x0079.  Runtime:
# sims/gpsim/18f4620_gpsim_openarray_{24,31}_formals.jal.
run_sh openarray_24_layout        unit-tests/test_openarray_24_layout.sh "$CC"
# A MOVLB for the instruction in a skip slot must not be inserted before the
# skip: when the skipped access is in another bank than the test's operand it
# re-banked the test (the 16F18857 float-divide `data error`).  The emitter
# now branches around the access instead.  Runtime pin:
# sims/picsim/16f18857_picsim_float_chain.jal.
run_sh skip_bank_guard            unit-tests/test_skip_bank_guard_14h.sh "$CC"
# A banked skip appended into another skip's slot (adjacent BTFSC/BTFSS with
# the operands in different banks).  Unreachable from JAL -- the compare
# idiom's same-bank gate prevents it -- so the pin uses the test-only
# JALV2_TEST_SKIP_PAIR_BANK hook and the witness places the bits in different
# banks.  Runtime: sims/picsim/16f18857_picsim_skip_pair_bank.jal.
run_sh skip_pair_bank             unit-tests/test_skip_pair_bank_14h.sh "$CC"
run_sh byref_tag_fold             unit-tests/test_byref_tag_fold.sh "$CC"
run_sh byref_rmw_word             unit-tests/test_byref_rmw_word.sh "$CC"
run_sh byref_return_refusal       unit-tests/test_byref_return_refusal.sh "$CC"
run_sh ptr_return_no_hang          unit-tests/test_ptr_return_no_hang.sh "$CC"
run_sh ptr_return_typecheck        unit-tests/test_ptr_return_typecheck.sh "$CC"
run_sh ptr_formal                 unit-tests/test_ptr_formal.sh "$CC"
run_sh string_array_boundary       unit-tests/test_string_array_boundary.sh "$CC"
run_sh openarray_pair_over_cap    unit-tests/test_openarray_pair_over_cap.sh "$CC"
# DX F1: strict JALV2_* on/off parsing (FALSE/space/typos) and --features.
run_sh env_switches              unit-tests/test_env_switches.sh "$CC"
# Dynamic-string append growth on a chunked heap (spare capacity, geometric
# growth, one compact-and-retry).
run_sh string_heap_append        unit-tests/test_string_heap_append.sh "$CC"
# Type-directed `&`: either side's type decides the concatenation, an
# all-const chain folds and a fixed-only chain needs no heap; numeric AND
# (the relation idiom) is unchanged.
run_sh string_promotion          unit-tests/test_string_promotion.sh "$CC"
# F5 section 4: the walk-path null guard (an unbound pointer traps instead
# of silently reading the target's first byte).
run_sh unbound_walk_guard        unit-tests/test_unbound_walk_guard.sh "$CC"
# U3 Phase 1: the open-array pairs live on the CALL command; the acceptance
# comparator re-derives them from the parameters (with drop/alter fault hooks
# proving it is non-vacuous).
run_sh u3_pair_attach             unit-tests/test_u3_pair_attach.sh "$CC"
run_sh pic12_indirect_refusal     unit-tests/test_pic12_indirect_refusal.sh "$CC"
run_sh two_compiles               unit-tests/test_two_compiles.sh "$CC"
# Header dependency tracking (the mixed-object lesson): a header edit must
# rebuild the CURRENT flavor's object, and building another flavor must not
# rewrite the dependency rules. docs/fixes/2026/fix_build_dep_flavor_collision.md
run_sh build_deps                  unit-tests/test_build_deps.sh
# Stack-depth walker edge classes: small CFG shapes with an unambiguous depth,
# plus the at-limit / over-limit diagnostics (docs/fixes/fix_pic_stack_depth_*.md).
run_sh stack_depth_cfg             unit-tests/test_stack_depth_cfg.sh "$CC"
run_py in_process_units            unit-tests/test_inprocess_units.py --compiler "$CC"
run_sh task_locals                 unit-tests/test_task_locals.sh "$CC"
run_sh task_yield_scope            unit-tests/test_task_yield_scope.sh "$CC"
run_sh cores_pragma                unit-tests/test_cores_pragma.sh "$CC"
run_movlb
run_py pic18_v6_access_bank        unit-tests/test_pic18_v6_access_bank.py --compiler "$CC"
# Classic 14-bit JALV2_RP_CALL_CLEAR: exit clears are live, the float-divide
# denormal arms survive the reachability walk, and selects drop not grow.
run_py rp_call_clear               unit-tests/test_rp_call_clear.py --compiler "$CC"
run_py esp32_sfr_bit_alignment    unit-tests/test_esp32_sfr_bit_alignment.py --compiler "$CC"
run_py esp32_isr_cpu_int          unit-tests/test_esp32_isr_cpu_int.py --compiler "$CC"
run_py esp32_sfr_bitfield         unit-tests/test_esp32_sfr_bitfield.py --compiler "$CC"
# Driver/output contract the corpus and simulators cannot see: CLI requests
# terminate, HEX install is atomic (a failed compile preserves the previous
# good image), and a non-regular destination is never renamed over or removed
# (fix_cli_help_infinite_loop, fix_atomic_hex_rename_install,
# fix_hex_output_dev_null_guard). Uses a FIFO, never /dev/null.
# COD (debug info) output: the only path that exercises src/libutils/cod_file.c.
run_sh codfile_output             unit-tests/test_codfile_output.sh "$CC"
run_sh cli_hex_contract           unit-tests/test_cli_hex_contract.sh "$CC"

# PIC32 implementation-defined shapes that QEMU cannot model
run_py pic32_bootflash_fuses       unit-tests/test_pic32_bootflash_fuses.py --compiler "$CC"
# One ascending 16-byte DEVCFG block, written exactly once, in every image
# shape: the defaults used to sit beside the solved words at the same
# addresses, descending (fix_pic32_devcfg_hex_records_20261127).
run_py pic32_devcfg_hex_records    unit-tests/test_pic32_devcfg_hex_records.py --compiler "$CC"
run_py pic32_isr_shapes            unit-tests/test_pic32_isr_shapes.py --compiler "$CC"
run_py pic32_image_shape           unit-tests/test_pic32_image_shape.py --compiler "$CC"
run_py pic32_pbclk                 unit-tests/test_pic32_pbclk.py --compiler "$CC"
run_py pic32_loader_internal       unit-tests/test_pic32_loader_internal.py --compiler "$CC"
run_py pic32mx_mvec_layout         unit-tests/test_pic32mx_mvec_layout.py --compiler "$CC"

# Source comment blocks vs the code they document (no build needed).
run_py comment_docs                unit-tests/check_comment_docs.py
# Step 4: FAT recipe dispatch, fatal default, and plan generations.
run_sh access_recipes              unit-tests/test_access_recipes.sh
# Step 2: the plan-diff gate over the pinned classic subset.
run_sh access_plan_gate            unit-tests/run_plan_gate.sh "$CC"
# ENG A4/DX F12: the per-backend plan-diff subset through the ONE gate
# (no per-backend script fork)
run_sh access_plan_gate_pic32      unit-tests/run_plan_gate.sh "$CC" --backend pic32
run_sh access_plan_gate_esp32      unit-tests/run_plan_gate.sh "$CC" --backend esp32
# E3: the neutral dispatcher, both back ends' table self-checks, and the
# PIC32 pointer-read spike's byte-identical pin.
run_sh access_recipe               unit-tests/test_access_recipe.sh "$CC"
# Every simulator validate block must pin something a stall cannot satisfy:
# a checkpoint-counter expectation or at least one nonzero value.  The
# runtime harness cannot see the difference (18f4620_float_str_battery passed
# `-n 1` with only `expect v__fb_bad 0` until 2026-11-01).  No build needed.
run_py validate_contract           unit-tests/check_validate_contract.py
# No NEW validate-block exemption (skip_gpsim / checkpoint_verify: off /
# allow_compiler_warnings); pinned in unit-tests/validate_exemptions_baseline.txt.
run_py validate_exemptions         unit-tests/check_validate_exemptions.py
# The harness's own decision points (crash-without-summary = failure, spawn
# error vs sample failure, asm-noise normalization, --compare with no
# baseline exits 2). Every bug in docs/fixes/fix_unittests_*.md was a green harness
# measuring nothing; this is the self-test that does not need a compiler.
run_py harness_contract            unit-tests/test_harness_contract.py
# Singleton function-value devirtualization: switch reported by -v, singleton
# site loses its indirect branch, re-bound pointer refused, plain image
# untouched, =0 behaves like unset.
run_py alias_devirt                unit-tests/test_alias_devirt.py "$CC"
# The persistent test-stats tool's own contract (temp stats file; the real
# unit-tests/reports/test_stats.json is never touched by this self-test).
run_py test_stats                  unit-tests/test_test_stats.py
# (test_pic32mx_clock_words.py is its own L1 gate in unit-tests/run_gates.sh.)

echo "compile-pin gate: $checked group(s) selected, $tier_skipped not in tier, $skipped runtime-skipped; jobs=$PIN_JOBS"
run_jobs

if [[ -s "$PIN_STATS_FILE" ]]; then
  python3 "$ROOT/unit-tests/test_stats.py" \
    --record-tsv "$PIN_STATS_FILE" --kind compile-pin --suite compile-pin \
    --prefix compile-pin/ >/dev/null 2>&1 || true
fi

echo ""
if [[ "${#fails[@]}" -gt 0 ]]; then
  echo "RESULT: FAIL (${#fails[@]} failed of $checked selected pin groups; $reported reported, $((checked - reported)) not run; $tier_skipped not in tier)"
  printf '  failed: %s\n' "${fails[@]}"
  exit 1
fi
if (( skipped > 0 || tier_skipped > 0 )); then
  echo "RESULT: PASS ($reported pin groups, $skipped runtime skipped, $tier_skipped not in tier)"
else
  echo "RESULT: PASS ($reported pin groups)"
fi
exit 0
