/************************************************************
 **
 ** jal_string.c : dynamic string runtime helpers
 **
 ** Copyright (c) 2026, Matthew Schinkel
 ** All rights reserved
 **
 ************************************************************/
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include "../libutils/mem.h"
#include "../libcore/pf_cmd.h"
#include "../libcore/pf_expr.h"
#include "../libcore/pfile.h"
#include "../libcore/pfiled.h"
#include "../libcore/pf_block.h"
#include "../libcore/pf_proc.h"
#include "../libcore/variable.h"
#include "../libcore/value.h"
#include "../libcore/cmd.h"
#include "../libpic12/pic.h"
#include "../libpic12/pic_var.h"
#include "jal_build.h"
#include "jal_expr.h"
#include "jal_string.h"
#include "jal_error.h"
#include "jal_tokn.h"

typedef struct jal_str_heap_use_ {
  variable_t       var;
  variable_const_t max_len;
} jal_str_heap_use_t;

/*
 * Per-compile state, in ONE object (Tier-A A4; see
 * fix_jal_string_state_reset.md). The heap-use table was grown by the
 * string heap planner and never freed by anything.
 */
/* one may-grow record: the procedure, and WHICH string variable its body
 * (or something it called) can reallocate; VARIABLE_NONE = an unnamed
 * target (pointer-deref, unparsed/indirect path, inline builtin) */
typedef struct jal_string_grow_ent_ {
  pfile_proc_t       *proc;
  variable_t         var;
} jal_string_grow_ent_t;

/* ragged constant string arrays (`const string names = {"abc","defg"}`):
 * each element has its own exact-capacity constant string and the element
 * index must be a compile-time constant.  The element variables are owned
 * by the pfile, which closes before this state is reset, so the reset only
 * frees the table, never the variables. */
typedef struct jal_string_ragged_ent_ {
  variable_t      var;
  variable_t      blob;
  variable_t      table;
  variable_t     *elems;
  size_t         *offs;
  size_t          ct;
  size_t          entry_sz;
  variable_def_t  view_def;
} jal_string_ragged_ent_t;

typedef struct jal_string_state_ {
  unsigned            silent_truncate_nest;
  boolean_t           silent_had_truncate;
  jal_str_heap_use_t *heap_use;
  size_t              heap_use_used;
  size_t              heap_use_alloc;
  boolean_t           heap_use_runtime;
  boolean_t           heap_size_reported; /* _string_heap_size complaint
                                           * already issued (see
                                           * jal_string_runtime_ensure) */
  boolean_t           heap_size_invalid;  /* _string_heap_size failed the
                                           * declaration-time type/range
                                           * check; suppress follow-on
                                           * "heap missing" diagnostics */
  boolean_t           core_checked;   /* `target_cpu' examined for this
                                       * compile */
  boolean_t           core_is_12bit;  /* target is a 12-bit core */
  boolean_t           core_reported;  /* dynamic-strings-not-supported
                                       * diagnostic already issued (see
                                       * jal_string_core_gate) */
  boolean_t           core_op_reported; /* run-time-operation diagnostic
                                         * already issued (see
                                         * jal_string_core_op_gate) */
  unsigned            dec_no_shared;
  /* ALIAS-AWARE REALLOCATION TAINT (docs/fixes/2026/fix_string_arg_view.md): one
   * entry per (procedure, string variable it may grow); VARIABLE_NONE
   * means "some string we cannot name" (growth through a pointer, an
   * unparsed/indirect call path, an inline builtin fallback).  The
   * consumer asks whether a callee's set can alias one given string --
   * most "tainted" callees grow OTHER strings and keep the payload view. */
  jal_string_grow_ent_t *grow;
  size_t               grow_used;
  size_t               grow_alloc;
  /* STORES THROUGH OPEN-ARRAY FORMALS (docs/fixes/2026/fix_string_arg_clone.md):
   * (procedure, formal variable) pairs noted when a body assigns through
   * that formal -- only storing formals need the string clone; read-only
   * formals keep the cheaper payload view */
  jal_string_grow_ent_t *formal_store;
  size_t               formal_store_used;
  size_t               formal_store_alloc;
  /* READ SUBSCRIPTS OF OPEN-ARRAY FORMALS: (procedure, formal variable)
   * pairs noted when a body subscripts the formal.  A plain byte-array actual
   * can still work through the COUNT-only path; a formal that is subscripted
   * needs the fixed-string dispatch on 12-bit and its diagnostic. */
  jal_string_grow_ent_t *formal_subscript;
  size_t               formal_subscript_used;
  size_t               formal_subscript_alloc;
  jal_string_ragged_ent_t *ragged;
  size_t               ragged_used;
  size_t               ragged_alloc;
} jal_string_state_t;

static jal_string_state_t jal_string_state;

/* TEARDOWN between compiles: frees the heap-use table and zeroes. */
void jal_string_state_reset(void)
{
  size_t ii;

  for (ii = 0; ii < jal_string_state.ragged_used; ii++) {
    FREE(jal_string_state.ragged[ii].elems);
    FREE(jal_string_state.ragged[ii].offs);
  }
  free(jal_string_state.ragged);
  free(jal_string_state.heap_use);
  free(jal_string_state.formal_store);
  free(jal_string_state.formal_subscript);
  memset(&jal_string_state, 0, sizeof(jal_string_state));
}

/* the target_cpu 12-bit flag, examined once per compile */
boolean_t jal_string_core_is_12bit(pfile_t *pf)
{
  if (!jal_string_state.core_checked) {
    value_t cpu;

    jal_string_state.core_checked = BOOLEAN_TRUE;
    cpu = pfile_value_find(pf, PFILE_LOG_NONE, "target_cpu");
    if (VALUE_NONE != cpu) {
      jal_string_state.core_is_12bit =
        (PIC_TARGET_CPU_12BIT == (pic_target_cpu_t) value_const_get(cpu));
      value_release(cpu);
    }
  }
  return jal_string_state.core_is_12bit;
}

/*
 * NAME
 *   jal_string_core_gate
 *
 * DESCRIPTION
 *   A 12-bit core (PIC10F, PIC12F5xx, PIC16F5x) has neither FSR/INDF nor
 *   a PCLATH-paged const table, so the string runtime (heap handles, heap
 *   subscripts, const-table reads) cannot be built for it.  Every string
 *   entry point reports this once per compile and lets the parse run on:
 *   the parse-time error keeps codegen from starting, which is what used
 *   to bury the user under a page of "_irp not found" / "_pclath not
 *   found" resolver diagnostics.
 *
 *   `target_cpu' is the device file's own pragma constant (same lookup
 *   the back end uses, so a custom device file without it is left alone).
 *
 * PARAMETERS
 *   pf : pfile (the target must already have been included)
 */

/* the dynamic (heap) string type and its runtime need indirect addressing */
void jal_string_core_gate(pfile_t *pf)
{
  if (jal_string_core_is_12bit(pf) && !jal_string_state.core_reported) {
    jal_string_state.core_reported = BOOLEAN_TRUE;
    pfile_log(pf, PFILE_LOG_ERR,
        "dynamic strings are not supported on the 12-bit core; "
        "use a fixed STRING*N");
  }
}

/* a run-time string operation (fixed or dynamic) needs indirect addressing
 * or the const table, neither of which the 12-bit core has */
void jal_string_core_op_gate(pfile_t *pf)
{
  if (jal_string_core_is_12bit(pf) && !jal_string_state.core_op_reported) {
    jal_string_state.core_op_reported = BOOLEAN_TRUE;
    pfile_log(pf, PFILE_LOG_ERR,
        "12-bit core: this string operation needs indirect addressing "
        "(a runtime element index, pointer/open-array formal, "
        "runtime-length concatenation or numeric conversion); direct "
        "fixed strings support assignment, comparison, runtime character "
        "indexing and constant chains");
  }
}

/* TRUE when a value is a ragged constant string array */
boolean_t jal_string_ragged_array_p(value_t val)
{
  variable_def_t def;

  if (!val || !value_is_array(val)) {
    return BOOLEAN_FALSE;
  }
  def = value_def_get(val);
  return def && variable_def_flag_test(def,
      VARIABLE_DEF_FLAG_STRING_RAGGED);
}

/* record the packed blob, the const offset table, the per-element exact
 * strings and the max-capacity view def of a ragged constant array */
void jal_string_ragged_register(pfile_t *pf, variable_t var,
    const jal_string_ragged_info_t *info)
{
  jal_string_ragged_ent_t *nv;
  size_t                   nalloc;

  if (!info) {
    return;
  }
  if (!var || !info->elems || !info->offs || !info->ct) {
    FREE(info->elems);
    FREE(info->offs);
    return;
  }
  if (jal_string_state.ragged_used == jal_string_state.ragged_alloc) {
    nalloc = jal_string_state.ragged_alloc
      ? (jal_string_state.ragged_alloc * 2U) : 8U;
    nv = realloc(jal_string_state.ragged, nalloc * sizeof(*nv));
    if (!nv) {
      pfile_log_syserr(pf, ENOMEM);
      FREE(info->elems);
      FREE(info->offs);
      return;
    }
    jal_string_state.ragged = nv;
    jal_string_state.ragged_alloc = nalloc;
  }
  jal_string_state.ragged[jal_string_state.ragged_used].var = var;
  jal_string_state.ragged[jal_string_state.ragged_used].blob = info->blob;
  jal_string_state.ragged[jal_string_state.ragged_used].table = info->table;
  jal_string_state.ragged[jal_string_state.ragged_used].elems = info->elems;
  jal_string_state.ragged[jal_string_state.ragged_used].offs = info->offs;
  jal_string_state.ragged[jal_string_state.ragged_used].ct = info->ct;
  jal_string_state.ragged[jal_string_state.ragged_used].entry_sz =
    info->entry_sz;
  jal_string_state.ragged[jal_string_state.ragged_used].view_def =
    info->view_def;
  jal_string_state.ragged_used++;
}

/* runtime-indexed element: read the offset table, then point a max-capacity
 * view into the packed blob; its text length comes from the terminating NUL */
static value_t jal_string_ragged_view_runtime(pfile_t *pf,
    jal_string_ragged_ent_t *entry, value_t index)
{
  value_t tbl;
  value_t idx;
  value_t view;

  jal_string_core_op_gate(pf);
  tbl = value_alloc(entry->table);
  if (!tbl) {
    return VALUE_NONE;
  }
  variable_use_ct_bump(entry->table, CTR_BUMP_INCR);
  value_dereference(tbl);
  if (1U == entry->entry_sz) {
    idx = value_clone(index);
  } else {
    value_t         szv;
    variable_def_t  odef;
    variable_const_t moff;
    variable_sz_t   needs;

    idx = VALUE_NONE;
    odef = VARIABLE_DEF_NONE;
    if (entry->ct > 1U) {
      moff = (variable_const_t) (entry->ct - 1U)
        * (variable_const_t) entry->entry_sz;
      if (moff > 255U) {
        needs = (moff > 0xFFFFFFFFUL) ? 8
          : ((moff > 0xFFFFUL) ? 4 : 2);
        if (needs > variable_def_sz_get(value_def_get(index))) {
          odef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
              VARIABLE_DEF_FLAG_NONE, needs);
        }
      }
    }
    szv = pfile_constant_get(pf, (variable_const_t) entry->entry_sz, odef);
    if (szv) {
      pfile_cmd_op_add(pf, OPERATOR_MUL, &idx, index, szv);
      value_release(szv);
    }
  }
  if (!idx) {
    value_release(tbl);
    return VALUE_NONE;
  }
  jal_val_baseofs_add(pf, tbl, idx);
  value_release(idx);
  view = value_alloc(entry->blob);
  if (!view) {
    value_release(tbl);
    return VALUE_NONE;
  }
  variable_use_ct_bump(entry->blob, CTR_BUMP_INCR);
  value_def_set(view, entry->view_def);
  value_baseofs_set(view, tbl);
  value_flag_set(view, VALUE_FLAG_STRING_RAGGED_VIEW);
  value_release(tbl);
  return view;
}

/* resolve one element of a ragged constant string array: a constant index
 * keeps its exact capacity, a runtime index reads the const offset table
 * and yields a runtime-length view into the packed blob */
value_t jal_string_ragged_element_get(pfile_t *pf, value_t val,
    value_t index)
{
  variable_t var;
  size_t     ii;

  if (!jal_string_ragged_array_p(val)) {
    return VALUE_NONE;
  }
  var = value_variable_get(val);
  for (ii = 0; ii < jal_string_state.ragged_used; ii++) {
    jal_string_ragged_ent_t *entry;

    entry = &jal_string_state.ragged[ii];
    if (entry->var == var) {
      if (value_is_const(index)) {
        size_t n;

        n = (size_t) value_const_get(index);
        if (n >= entry->ct) {
          pfile_log(pf, PFILE_LOG_ERR, "subscript out of range");
          return VALUE_NONE;
        }
        return value_alloc(entry->elems[n]);
      }
      return jal_string_ragged_view_runtime(pf, entry, index);
    }
  }
  pfile_log(pf, PFILE_LOG_ERR,
      "constant string array: cannot resolve the element");
  return VALUE_NONE;
}


#define _STRING_HEAP_NAME      "_string_heap"
#define _STRING_FREE_HEAD_NAME "_string_free_head"
#define _STRING_ERROR_NAME     "_string_error"
/* the compaction's live-block count and work table, read back after the
 * compact runs to re-point a string formal's handle copy */
#define _STRING_CPT_N_NAME     "_string_cpt_n"
#define _STRING_CPT_WORK_NAME  "_pfile_strc_cpt"

#define _STRING_ERROR_NONE      0
#define _STRING_ERROR_HEAP_FULL 1
#define _STRING_ERROR_OVERFLOW  2
#define _STRING_ERROR_INVALID   3
#define _STRING_ERROR_RANGE     4

#define _STRING_INDEX_AUTO  0
#define _STRING_INDEX_BYTE  1
#define _STRING_INDEX_WORD  2

/*
 * p-file assigns can warn when the compiler lowers wide max/index temps into
 * byte handle/heap fields; those truncations are intentional. Suppress
 * "assignment to smaller type" only while emitting string-heap p-code.
 */

static void jal_string_silent_truncate_begin(pfile_t *pf)
{
  if (0U == jal_string_state.silent_truncate_nest) {
    jal_string_state.silent_had_truncate
        = pfile_flag_test(pf, PFILE_FLAG_WARN_TRUNCATE);
    pfile_flag_clr(pf, PFILE_FLAG_WARN_TRUNCATE);
  }
  jal_string_state.silent_truncate_nest++;
}

static void jal_string_silent_truncate_end(pfile_t *pf)
{
  if (0U == jal_string_state.silent_truncate_nest) {
    return;
  }
  jal_string_state.silent_truncate_nest--;
  if (0U == jal_string_state.silent_truncate_nest
      && jal_string_state.silent_had_truncate) {
    pfile_flag_set(pf, PFILE_FLAG_WARN_TRUNCATE);
  }
}

#define _STRING_FIELD_OFFSET 0
#define _STRING_FIELD_LENGTH 1
#define _STRING_FIELD_CAP    2

/* `string_heap_compact` work: one row per registered dynamic `var string`
 * (see `pfile_dynstr_reg_ct_get`), 4 fields per row (old_off, bsz, new_off,
 * reg_ix). Each field is stored as a little-endian u16 (2 bytes) so prefix
 * sums and offsets are not truncated when `pragma string index byte` is used
 * for the real heap. Buffer size is 8 * reg_ct bytes (flat byte array). */

static variable_sz_t jal_string_current_index_size_get(pfile_t *pf);
static void jal_string_heap_compact_fill_bld(pfile_t *pf, value_t res);
static boolean_t jal_string_heap_compact_jal_call_emit(pfile_t *pf,
    value_t result);
static value_t jal_string_heap_cpt_u16_temp_get(pfile_t *pf);

static variable_def_t jal_string_byte_def_alloc(flag_t flags)
{
  return variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER, flags, 1);
}

static variable_def_t jal_string_index_def_alloc(pfile_t *pf, flag_t flags)
{
  return variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER, flags,
      jal_string_current_index_size_get(pf));
}

static variable_const_t jal_string_index_max(variable_sz_t index_sz)
{
  switch (index_sz) {
    case _STRING_INDEX_BYTE:
      return 255;
    case _STRING_INDEX_WORD:
      return 65535;
    default:
      return 0;
  }
}

/* ---- heap sizing recommendation (Option A diagnostic) --------------
 * Per heap HANDLE (user `var string` plus the retained `_string_chainN`
 * evaluation cells), the largest compile-time-constant payload length
 * ever requested.  At end of parse the sum of payload + headers x1.25
 * is the smallest heap that can hold every literal-driven allocation
 * simultaneously with fragmentation headroom; a user heap below that
 * warns.  Any RUNTIME-length allocation (string_from_array, concat
 * with runtime operands, rendered numbers) makes the aggregate
 * uncomputable and skips the diagnostic entirely (agreed Option A). */
static variable_sz_t jal_string_index_size_get(pfile_t *pf,
    variable_const_t heap_sz);
static value_t jal_string_const_get(pfile_t *pf, variable_const_t n);



static void jal_string_heap_use_note(value_t dst, value_t len)
{
  variable_t var;
  size_t     ii;

  var = value_variable_get(dst);
  if (!var) {
    return;
  }
  if (!value_is_const(len)) {
    jal_string_state.heap_use_runtime = BOOLEAN_TRUE;
    return;
  }
  for (ii = 0; ii < jal_string_state.heap_use_used; ii++) {
    if (jal_string_state.heap_use[ii].var == var) {
      if (value_const_get(len) > jal_string_state.heap_use[ii].max_len) {
        jal_string_state.heap_use[ii].max_len = value_const_get(len);
      }
      return;
    }
  }
  if (jal_string_state.heap_use_used == jal_string_state.heap_use_alloc) {
    size_t              resize;
    jal_str_heap_use_t *tmp;

    resize = jal_string_state.heap_use_alloc ? 2 * jal_string_state.heap_use_alloc : 16;
    tmp    = REALLOC(jal_string_state.heap_use, resize * sizeof(*tmp));
    if (!tmp) {
      return; /* diagnostic only: skip silently on OOM */
    }
    jal_string_state.heap_use       = tmp;
    jal_string_state.heap_use_alloc = resize;
  }
  jal_string_state.heap_use[jal_string_state.heap_use_used].var     = var;
  jal_string_state.heap_use[jal_string_state.heap_use_used].max_len = value_const_get(len);
  jal_string_state.heap_use_used++;
}

/* `dst = <dynamic src>` with a RUNTIME length: when src's own static
 * max is known (literal- or const-chain-driven), the copy gives dst
 * the same static bound -- only an src with no static bound makes the
 * aggregate uncomputable (the report's skip rule). */
static void jal_string_heap_use_copy_note(pfile_t *pf, value_t dst,
    value_t src)
{
  variable_t dvar;
  variable_t svar;
  size_t     ii;

  dvar = value_variable_get(dst);
  svar = value_variable_get(src);
  if (!dvar || !svar || (dvar == svar)) {
    return;
  }
  for (ii = 0; ii < jal_string_state.heap_use_used; ii++) {
    if (jal_string_state.heap_use[ii].var == svar) {
      value_t cv;

      cv = jal_string_const_get(pf, jal_string_state.heap_use[ii].max_len);
      jal_string_heap_use_note(dst, cv);
      value_release(cv);
      return;
    }
  }
  jal_string_state.heap_use_runtime = BOOLEAN_TRUE;
}

void jal_string_heap_sizing_report(pfile_t *pf)
{
  value_t          heap_val;
  variable_const_t heap_sz;
  variable_const_t payload;
  unsigned long    header;
  unsigned long    total;
  unsigned long    recommended;
  variable_sz_t    index_sz;
  size_t           ii;

  if (!jal_string_state.heap_use_used || jal_string_state.heap_use_runtime
      || jal_string_state.heap_size_invalid) {
    return;
  }
  if (pfile_errct_get(pf)) {
    return; /* error runs stay clean (heap-fit errors already spoke) */
  }
  heap_val = pfile_value_find(pf, PFILE_LOG_NONE, "_string_heap_size");
  if (!heap_val) {
    return; /* no heap declared: jal_string_dynamic_def_alloc errored */
  }
  heap_sz = value_const_get(heap_val);
  value_release(heap_val);
  if (!heap_sz) {
    return;
  }

  payload = 0;
  for (ii = 0; ii < jal_string_state.heap_use_used; ii++) {
    payload += jal_string_state.heap_use[ii].max_len;
  }

  /* header from the chosen heap's index width; a recommendation that
   * crosses an index boundary widens the header and recomputes once
   * (a forced `pragma string index` pins the width -- no iteration) */
  index_sz = jal_string_index_size_get(pf, heap_sz);
  if (!index_sz) {
    return;
  }
  header = 3UL * (unsigned long) index_sz;
  total  = (unsigned long) payload
      + header * (unsigned long) jal_string_state.heap_use_used;
  recommended = (total * 5UL + 3UL) / 4UL;
  {
    variable_sz_t wide;

    wide = jal_string_index_size_get(pf, (variable_const_t) recommended);
    if (wide && (wide > index_sz)) {
      header = 3UL * (unsigned long) wide;
      total  = (unsigned long) payload
          + header * (unsigned long) jal_string_state.heap_use_used;
      recommended = (total * 5UL + 3UL) / 4UL;
    }
  }

  if ((variable_const_t) recommended > heap_sz) {
    pfile_log(pf, PFILE_LOG_WARN,
        "_string_heap_size is %lu but the literals assigned recommend "
        "at least %lu (%lu payload + %lu-byte headers across %lu "
        "string%s, 25%% headroom) -- runtime assigns will exhaust the "
        "heap and set _string_error",
        (unsigned long) heap_sz,
        recommended,
        (unsigned long) payload,
        header,
        (unsigned long) jal_string_state.heap_use_used,
        (1 == jal_string_state.heap_use_used) ? "" : "s");
  }
}

/*
 * A user declaration of `_string_heap_size` -- the removed legacy form.  One
 * diagnostic naming the pragma; the heap builder then stays quiet instead of
 * adding its own "storage requires ..." error on the next dynamic string.
 */
void jal_string_heap_size_legacy_declared(pfile_t *pf)
{
  if (!jal_string_state.heap_size_reported) {
    jal_string_state.heap_size_reported = BOOLEAN_TRUE;
    pfile_log(pf, PFILE_LOG_ERR,
        "_string_heap_size is set with `pragma target string_heap_size "
        "<bytes>`");
  }
  jal_string_state.heap_size_invalid = BOOLEAN_TRUE;
}

/*
 * Declaration-time validation of `_string_heap_size`.
 *
 * The constant is stored in its declared type, so a later
 * `value_const_get` cannot see an out-of-range initializer: `const word
 * _string_heap_size = 65599` is already 63 by the time the heap is built.
 * Validate the initializer here, before it is truncated, and tell the
 * heap builder not to add a second "heap missing" diagnostic.
 */
boolean_t jal_string_heap_size_const_check(pfile_t *pf, const char *name,
    variable_def_t def, value_t expr)
{
  variable_def_type_t type;
  variable_const_t    n;
  variable_sz_t       sz;

  if (!name || strcmp(name, "_string_heap_size")) {
    return BOOLEAN_TRUE;
  }
  if (!expr || !value_is_const(expr)) {
    return BOOLEAN_TRUE; /* the constant-expected path already spoke */
  }
  if (jal_string_state.heap_size_invalid) {
    return BOOLEAN_FALSE;
  }
  if (value_is_float(expr)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "_string_heap_size must be a constant integer "
        "(set it with: pragma target string_heap_size <bytes>)");
    jal_string_state.heap_size_reported = BOOLEAN_TRUE;
    jal_string_state.heap_size_invalid  = BOOLEAN_TRUE;
    return BOOLEAN_FALSE;
  }
  type = value_type_get(expr);
  if (VARIABLE_DEF_TYPE_INTEGER != type) {
    pfile_log(pf, PFILE_LOG_ERR,
        "_string_heap_size must be a constant integer "
        "(set it with: pragma target string_heap_size <bytes>)");
    jal_string_state.heap_size_reported = BOOLEAN_TRUE;
    jal_string_state.heap_size_invalid  = BOOLEAN_TRUE;
    return BOOLEAN_FALSE;
  }
  n = value_const_get(expr);
  if (value_is_signed(expr)
      && variable_const_is_negative(n, VARIABLE_CONST_BIT_CT)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "_string_heap_size must not be negative");
    jal_string_state.heap_size_reported = BOOLEAN_TRUE;
    jal_string_state.heap_size_invalid  = BOOLEAN_TRUE;
    return BOOLEAN_FALSE;
  }
  if (n > 65535U) {
    pfile_log(pf, PFILE_LOG_ERR,
        "dynamic string heap is currently limited to 65535 bytes");
    jal_string_state.heap_size_reported = BOOLEAN_TRUE;
    jal_string_state.heap_size_invalid  = BOOLEAN_TRUE;
    return BOOLEAN_FALSE;
  }
  sz = def ? variable_def_sz_get(def) : 0;
  if (sz && (sz < 16U)) {
    variable_const_t max;

    max = variable_const_mask_get((unsigned) sz * 8U);
    if (n > max) {
      pfile_log(pf, PFILE_LOG_ERR,
          "_string_heap_size value does not fit its declared constant type");
      jal_string_state.heap_size_reported = BOOLEAN_TRUE;
      jal_string_state.heap_size_invalid  = BOOLEAN_TRUE;
      return BOOLEAN_FALSE;
    }
  }
  return BOOLEAN_TRUE;
}

static value_t jal_string_pragma_const_get(pfile_t *pf, const char *name)
{
  value_t val;

  if (jal_string_state.heap_size_invalid
      && (0 == strcmp(name, "_string_heap_size"))) {
    return VALUE_NONE;
  }
  val = pfile_value_find(pf, PFILE_LOG_NONE, name);
  if (val && !value_is_const(val)) {
    if (0 != strcmp(name, "_string_heap_size")) {
      pfile_log(pf, PFILE_LOG_ERR, "%s must be constant", name);
    } else if (!jal_string_state.heap_size_reported) {
      jal_string_state.heap_size_reported = BOOLEAN_TRUE;
      pfile_log(pf, PFILE_LOG_ERR,
          "_string_heap_size must be a constant integer "
          "(set it with: pragma target string_heap_size <bytes>)");
    }
    value_release(val);
    val = VALUE_NONE;
  }
  return val;
}

static variable_sz_t jal_string_index_size_get(pfile_t *pf,
    variable_const_t heap_sz)
{
  value_t index_val;
  variable_const_t requested;
  variable_sz_t index_sz;

  requested = _STRING_INDEX_AUTO;
  index_val = jal_string_pragma_const_get(pf, "_string_index_size");
  if (index_val) {
    requested = value_const_get(index_val);
    value_release(index_val);
  }
  if (_STRING_INDEX_AUTO == requested) {
    if (heap_sz <= jal_string_index_max(_STRING_INDEX_BYTE)) {
      index_sz = _STRING_INDEX_BYTE;
    } else if (heap_sz <= jal_string_index_max(_STRING_INDEX_WORD)) {
      index_sz = _STRING_INDEX_WORD;
    } else {
      pfile_log(pf, PFILE_LOG_ERR,
          "dynamic string heap is currently limited to 65535 bytes");
      index_sz = _STRING_INDEX_AUTO;
    }
  } else if ((_STRING_INDEX_BYTE == requested)
      || (_STRING_INDEX_WORD == requested)) {
    index_sz = (variable_sz_t) requested;
  } else {
    pfile_log(pf, PFILE_LOG_ERR,
        "pragma string index must be auto, byte, or word");
    index_sz = _STRING_INDEX_AUTO;
  }
  if (index_sz && (heap_sz > jal_string_index_max(index_sz))) {
    pfile_log(pf, PFILE_LOG_ERR,
        "_string_heap_size does not fit pragma string index");
    index_sz = _STRING_INDEX_AUTO;
  }
  return index_sz;
}

static variable_sz_t jal_string_current_index_size_get(pfile_t *pf)
{
  value_t heap_sz_val;
  variable_const_t heap_sz;

  heap_sz = 0;
  heap_sz_val = jal_string_pragma_const_get(pf, "_string_heap_size");
  if (heap_sz_val) {
    heap_sz = value_const_get(heap_sz_val);
    value_release(heap_sz_val);
  }
  return jal_string_index_size_get(pf, heap_sz);
}

static variable_sz_t jal_string_header_size_get(pfile_t *pf)
{
  return (variable_sz_t) (3 * jal_string_current_index_size_get(pf));
}

/* Bare `const string S = "..."`: a compile-time flash string, not a heap
 * handle. Open byte-count ARRAY carrying the STRING flag (no DYNAMIC);
 * the initializer's array-init path sizes it from the literal exactly
 * like `const byte x[] = "..."`, and every const-string consumer
 * (COUNT fold, [i], ==, chains, const-table marshalling) treats it like
 * the already-working sized form `const string*N`. */
variable_def_t jal_string_const_def_alloc(pfile_t *pf)
{
  variable_def_t byte_def;
  variable_def_t arr_def;

  UNUSED(pf);
  /* a constant string is a fixed compile-time array: usable on the
   * 12-bit core as long as no run-time string operation is requested */
  byte_def = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  arr_def = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_STRING, 0);
  if (!byte_def || !arr_def
      || (RESULT_OK != variable_def_member_add(arr_def, 0, byte_def,
          VARIABLE_CT_UNKNOWN))) {
    if (arr_def) {
      variable_def_free(arr_def);
    }
    arr_def = VARIABLE_DEF_NONE;
  }
  return arr_def;
}

variable_def_t jal_string_dynamic_def_alloc(pfile_t *pf)
{
  variable_def_t byte_def;
  variable_def_t arr_def;
  variable_sz_t index_sz;

  jal_string_core_gate(pf);
  index_sz = jal_string_current_index_size_get(pf);
  if (!index_sz) {
    return VARIABLE_DEF_NONE;
  }
  byte_def = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  arr_def = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC, 0);
  if (!byte_def || !arr_def
      || (RESULT_OK != variable_def_member_add(arr_def, 0, byte_def,
          (variable_ct_t) (3 * index_sz)))) {
    if (arr_def) {
      variable_def_free(arr_def);
    }
    arr_def = VARIABLE_DEF_NONE;
  }
  return arr_def;
}

boolean_t jal_string_pointer_dynamic_dst_p(value_t val)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        pt;

  if (!val || !value_is_pointer(val)) {
    return BOOLEAN_FALSE;
  }
  def = value_def_get(val);
  mbr = def ? variable_def_member_get(def) : 0;
  pt = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  return pt && variable_def_flag_test(pt,
      VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC);
}

/* Mutates `dst` in place: pointer slot -> indirect heap-string aggregate (same
 * model as data-pointer RVALUE deref). No-op if `dst` is not pointer-to-heap
 * string. */
static void jal_string_dynamic_dst_through_pointer_maybe(value_t dst)
{
  if (jal_string_pointer_dynamic_dst_p(dst)) {
    value_dereference(dst);
  }
}

static value_t jal_string_to_array_emit(pfile_t *pf, value_t dst,
    value_t src, value_t max, boolean_t truncate);

boolean_t jal_string_is_dynamic(value_t val)
{
  return val && value_dflag_test(val,
      VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC);
}

/* A data pointer that designates a heap string: `var pointer p as var string`.
 * The pointer holds the ADDRESS of the handle; the payload lives in
 * `_string_heap`.  Read-only string contexts accept it like the string it
 * designates -- the handle FIELD accesses already do, because `jal_string_array_elem_get`
 * dereferences.  Two shapes reach here: the plain pointer value (def is the
 * pointer def, the handle is behind the member) and a subscript view
 * (def is already the handle, VALUE_FLAG_POINTER marks the indirect read). */
boolean_t jal_string_pointer_is(value_t val)
{
  variable_def_t        def;
  variable_def_member_t mbr;

  if (!val) {
    return BOOLEAN_FALSE;
  }
  def = value_def_get(val);
  if (!def) {
    return BOOLEAN_FALSE;
  }
  if (value_flag_test(val, VALUE_FLAG_POINTER)
      && variable_def_flag_test(def,
           VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
    return BOOLEAN_TRUE;
  }
  if (VARIABLE_DEF_TYPE_POINTER != variable_def_type_get(def)) {
    return BOOLEAN_FALSE;
  }
  mbr = variable_def_member_get(def);
  if (!mbr || variable_def_member_link_get(mbr)) {
    return BOOLEAN_FALSE;
  }
  return variable_def_flag_test(variable_def_member_def_get(mbr),
      VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC)
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

static value_t jal_string_const_get(pfile_t *pf, variable_const_t n)
{
  return pfile_constant_get(pf, n, VARIABLE_DEF_NONE);
}

static value_t jal_string_index_const_get(pfile_t *pf, variable_const_t n)
{
  value_t val;
  variable_def_t def;

  def = jal_string_index_def_alloc(pf, VARIABLE_DEF_FLAG_CONST);
  val = pfile_constant_get(pf, n, def);
  return val;
}

static value_t jal_string_temp_index_get(pfile_t *pf)
{
  return pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_INTEGER,
      jal_string_current_index_size_get(pf));
}

/* Work temps that participate in `max` comparisons/assigns must be at least as
 * wide as the *max* operand: word actuals to byte|word in max_len must not be
 * silently narrowed into index-sized byte temps (pf_expr user-facing warning). */
static variable_sz_t jal_string_work_index_sz_for_max(pfile_t *pf, value_t max)
{
  variable_def_t  mdef;
  variable_sz_t   idx_sz;
  variable_sz_t   mwide;

  idx_sz = jal_string_current_index_size_get(pf);
  if (!max) {
    return idx_sz;
  }
  mdef = value_def_get(max);
  if (!mdef) {
    return idx_sz;
  }
  mwide = variable_def_sz_get(mdef);
  if (mwide > idx_sz) {
    return mwide;
  }
  return idx_sz;
}

static value_t jal_string_temp_index_get_for_max(pfile_t *pf, value_t max)
{
  variable_sz_t wsz;

  wsz = jal_string_work_index_sz_for_max(pf, max);
  if (!wsz) {
    wsz = 1;
  }
  return pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_INTEGER, wsz);
}

/* When pragma string index is byte, a wide *integer* constant in max (e.g.
 * word 5) would otherwise mix with byte index temps and the length field. */
static value_t jal_string_max_index_coerce(pfile_t *pf, value_t max)
{
  variable_def_t  mdef;
  variable_def_type_t mty;
  variable_sz_t  msz;
  variable_def_t  bdef;
  value_t         b;
  variable_const_t n;

  if (!max || !value_is_const(max)) {
    return max;
  }
  mdef = value_def_get(max);
  if (!mdef) {
    return max;
  }
  mty = variable_def_type_get(mdef);
  if (mty != VARIABLE_DEF_TYPE_INTEGER && mty != VARIABLE_DEF_TYPE_BOOLEAN) {
    return max;
  }
  msz = variable_def_sz_get(mdef);
  if (msz < 2U) {
    return max;
  }
  if (_STRING_INDEX_BYTE != jal_string_current_index_size_get(pf)) {
    return max;
  }
  n = value_const_get(max);
  if (n > 255U) {
    return max;
  }
  bdef = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  if (!bdef) {
    return max;
  }
  b = pfile_constant_get(pf, n, bdef);
  if (!b) {
    return max;
  }
  /* the coerced constant is RETURNED; `max` belongs to the caller, which
   * releases it when it replaces its handle */
  return b;
}

static void jal_string_assign_value(pfile_t *pf, value_t dst, value_t src)
{
  pfile_cmd_op_add(pf, OPERATOR_ASSIGN, &dst, src, VALUE_NONE);
}

/*
 * A user rvalue read of _string_error snapshots the value into a temp, then
 * clears the slot to STRING_ERROR_NONE. Compiler-internal p-code in this file
 * that assigns _string_error does not go through jal_parse_value, so it is
 * not affected.
 */
void jal_string_error_rvalue_consumed(pfile_t *pf, int is_rvalue, value_t *pval)
{
  const char       *nm;
  value_t           v;
  value_t           lval;
  value_t           z;
  value_t           temp;
  variable_def_t    vdef;
  variable_t        vvar;
  variable_t        lvar;

  v = pval ? *pval : VALUE_NONE;
  if (!v || !is_rvalue) {
    return;
  }
  nm = value_name_get(v);
  if (!nm || (0 != strcmp(nm, _STRING_ERROR_NAME))
      || value_baseofs_get(v)) {
    return;
  }
  lval = pfile_value_find(pf, PFILE_LOG_NONE, _STRING_ERROR_NAME);
  if (!lval) {
    return;
  }
  vvar = value_variable_get(v);
  lvar = value_variable_get(lval);
  if (vvar && lvar && (vvar != lvar)) {
    value_release(lval);
    return;
  }
  vdef = value_def_get(v);
  if (!vdef) {
    value_release(lval);
    return;
  }
  temp = pfile_value_temp_get_from_def(pf, vdef);
  pfile_cmd_op_add_assign(pf, OPERATOR_ASSIGN, &temp, v);
  value_release(v);
  z = pfile_constant_get(pf, _STRING_ERROR_NONE, value_def_get(lval));
  pfile_cmd_op_add_assign(pf, OPERATOR_ASSIGN, &lval, z);
  value_release(z);
  value_release(lval);
  value_lock(temp);
  *pval = temp;
}

static value_t jal_string_binary_emit(pfile_t *pf, operator_t op,
    value_t a, value_t b)
{
  value_t dst;

  dst = VALUE_NONE;
  pfile_cmd_op_add(pf, op, &dst, a, b);
  return dst;
}

static value_t jal_string_add_const(pfile_t *pf, value_t val,
    variable_const_t n)
{
  value_t c;
  value_t r;

  c = jal_string_const_get(pf, n);
  r = jal_string_binary_emit(pf, OPERATOR_ADD, val, c);
  value_release(c);
  return r;
}

static value_t jal_string_array_elem_get(pfile_t *pf, value_t arr,
    value_t ofs)
{
  value_t elem;

  if (!arr || (!value_is_array(arr) && !value_is_pointer(arr)
      && !value_flag_test(arr, VALUE_FLAG_POINTER))) {
    /* Callers classify their operands, but an internal mismatch must not
     * become a value_dereference assertion on user source.  Open-array
     * formals arrive as pointers, so pointer values stay legal here. */
    return VALUE_NONE;
  }
  elem = value_clone(arr);
  if (elem) {
    /* add to any offset the value already carries (an element of an array
     * of strings is itself an array, and its field/byte access must stay
     * inside that element) */
    jal_val_baseofs_add(pf, elem, ofs);
    value_dereference(elem);
  }
  return elem;
}

static value_t jal_string_named_value_get(pfile_t *pf, const char *name)
{
  return pfile_value_find(pf, PFILE_LOG_ERR, name);
}

static value_t jal_string_heap_elem_get(pfile_t *pf, value_t ofs)
{
  value_t heap;
  value_t elem;

  heap = jal_string_named_value_get(pf, _STRING_HEAP_NAME);
  elem = heap ? jal_string_array_elem_get(pf, heap, ofs) : VALUE_NONE;
  value_release(heap);
  return elem;
}

static value_t jal_string_index_byte_lvalue_get(pfile_t *pf, value_t base,
    value_t ofs)
{
  UNUSED(pf);
  return jal_string_array_elem_get(pf, base, ofs);
}

static value_t jal_string_index_load_emit(pfile_t *pf, value_t base,
    value_t ofs)
{
  variable_sz_t index_sz;
  value_t result;
  value_t zero;
  variable_sz_t ii;

  index_sz = jal_string_current_index_size_get(pf);
  result = jal_string_temp_index_get(pf);
  zero = jal_string_const_get(pf, 0);
  jal_string_assign_value(pf, result, zero);
  value_release(zero);
  for (ii = 0; ii < index_sz; ii++) {
    value_t byte_ofs;
    value_t byte_lval;
    value_t byte_val;

    byte_ofs = ii ? jal_string_add_const(pf, ofs, ii) : value_clone(ofs);
    byte_lval = jal_string_index_byte_lvalue_get(pf, base, byte_ofs);
    byte_val = byte_lval;
    if (ii) {
      value_t scale;

      scale = jal_string_index_const_get(pf, (variable_const_t) 256 * ii);
      byte_val = jal_string_temp_index_get(pf);
      pfile_cmd_op_add(pf, OPERATOR_MUL, &byte_val, byte_lval, scale);
      value_release(scale);
    }
    pfile_cmd_op_add(pf, OPERATOR_ADD, &result, result, byte_val);
    if (ii) {
      value_release(byte_val);
    }
    value_release(byte_lval);
    value_release(byte_ofs);
  }
  return result;
}

static void jal_string_index_store_emit(pfile_t *pf, value_t base,
    value_t ofs, value_t val)
{
  variable_sz_t index_sz;
  variable_sz_t ii;

  index_sz = jal_string_current_index_size_get(pf);
  for (ii = 0; ii < index_sz; ii++) {
    value_t byte_ofs;
    value_t byte_lval;
    value_t byte_val;

    byte_ofs = ii ? jal_string_add_const(pf, ofs, ii) : value_clone(ofs);
    byte_lval = jal_string_index_byte_lvalue_get(pf, base, byte_ofs);
    if (ii) {
      value_t scale;

      scale = jal_string_index_const_get(pf, (variable_const_t) 256 * ii);
      byte_val = jal_string_temp_index_get(pf);
      pfile_cmd_op_add(pf, OPERATOR_DIV, &byte_val, val, scale);
      value_release(scale);
    } else {
      byte_val = value_clone(val);
    }
    value_def_set(byte_val, jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE));
    jal_string_assign_value(pf, byte_lval, byte_val);
    value_release(byte_val);
    value_release(byte_lval);
    value_release(byte_ofs);
  }
}

static value_t jal_string_heap_value_get(pfile_t *pf)
{
  return jal_string_named_value_get(pf, _STRING_HEAP_NAME);
}

static value_t jal_string_heap_index_get(pfile_t *pf, value_t ofs)
{
  value_t heap;
  value_t val;

  heap = jal_string_heap_value_get(pf);
  val = heap ? jal_string_index_load_emit(pf, heap, ofs) : VALUE_NONE;
  value_release(heap);
  return val;
}

static void jal_string_heap_index_set(pfile_t *pf, value_t ofs, value_t val)
{
  value_t heap;

  heap = jal_string_heap_value_get(pf);
  if (heap) {
    jal_string_index_store_emit(pf, heap, ofs, val);
  }
  value_release(heap);
}

/* Handle VIEW of a string pointer: the pointer's pointee def (the handle)
 * with the pointer flag set, so a field offset becomes an INDIRECT byte read
 * THROUGH the pointer.  Returns `val` itself when nothing is needed. */
static value_t jal_string_handle_view_get(value_t val)
{
  value_t        view;
  variable_def_t pto;

  if (!val || !jal_string_pointer_is(val)) {
    return val;
  }
  if (VARIABLE_DEF_TYPE_POINTER != value_type_get(val)) {
    return val;
  }
  pto = jal_pointer_pointee_def_get(val);
  if (!pto) {
    return val;
  }
  view = value_clone(val);
  if (!view) {
    return val;
  }
  value_def_set(view, pto);
  value_flag_set(view, VALUE_FLAG_POINTER);
  return view;
}

static value_t jal_string_handle_field_ofs_get(pfile_t *pf,
    variable_const_t field)
{
  return jal_string_const_get(pf,
      field * jal_string_current_index_size_get(pf));
}

static value_t jal_string_handle_index_get(pfile_t *pf, value_t str,
    variable_const_t field)
{
  value_t ofs;
  value_t val;
  value_t view;

  view = jal_string_handle_view_get(str);
  ofs = jal_string_handle_field_ofs_get(pf, field);
  val = jal_string_index_load_emit(pf, view, ofs);
  value_release(ofs);
  if (view != str) {
    value_release(view);
  }
  return val;
}

static void jal_string_handle_index_set(pfile_t *pf, value_t str,
    variable_const_t field, value_t val)
{
  value_t ofs;
  value_t view;

  view = jal_string_handle_view_get(str);
  ofs = jal_string_handle_field_ofs_get(pf, field);
  jal_string_index_store_emit(pf, view, ofs, val);
  value_release(ofs);
  if (view != str) {
    value_release(view);
  }
}

/* Zero every handle field of a freshly declared dynamic string. Used by
 * the declaration-initializer lowering only: a power-on garbage
 * CAP >= len would make the runtime assign skip allocation and copy
 * through a garbage block pointer (classic cores do not zero RAM).
 * Statement assigns must NOT do this -- they rely on CAP to decide
 * in-place reuse of the already-allocated block. */
void jal_string_handle_zero_emit(pfile_t *pf, value_t str)
{
  value_t zero;

  zero = jal_string_index_const_get(pf, 0);
  if (zero) {
    jal_string_handle_index_set(pf, str, _STRING_FIELD_OFFSET, zero);
    jal_string_handle_index_set(pf, str, _STRING_FIELD_LENGTH, zero);
    jal_string_handle_index_set(pf, str, _STRING_FIELD_CAP, zero);
    value_release(zero);
  }
}

boolean_t jal_string_is_source(value_t val)
{
  return jal_string_is_dynamic(val)
      || (val && value_is_array(val) && value_is_string(val));
}

/* A `"x"` literal is a const, one-byte STRING array.  In a numeric context
 * it keeps the long-standing char-code meaning, while `const string c =
 * "x"` / `string*1` still denote strings -- distinguish the lexer's
 * generated `_cstrN` name from a user declaration. */
boolean_t jal_string_char_literal_is(value_t val)
{
  const char *name;

  if (!val || !value_is_const(val) || !value_is_array(val)
      || !value_is_string(val) || (1U != value_ct_get(val))) {
    return BOOLEAN_FALSE;
  }
  name = value_name_get(val);
  return (name && (0 == strncmp(name, "_cstr", 5))) ? BOOLEAN_TRUE
      : BOOLEAN_FALSE;
}

/* Stage a const/fixed string SOURCE into a compiler string cell (the
 * `_string_chainN` global machinery) -- jal_parse_call uses this to
 * marshal literal actuals into DYNAMIC-string formals (a raw literal's
 * plain array def never matches the formal's heap-handle def). Empty
 * sources take the assign's len-0 path: COUNT sees 0. Returns the
 * assigned cell value or VALUE_NONE. */
static value_t jal_string_chain_var_get(pfile_t *pf);

value_t jal_string_stage_source_cell(pfile_t *pf, value_t src)
{
  value_t cell = jal_string_chain_var_get(pf);

  if (cell) {
    if (jal_string_assignment_emit(pf, cell, src)) {
      return cell;
    }
    value_release(cell);
  }
  return VALUE_NONE;
}

/* Stage a CONST string source into a compiler `var string*cap` cell
 * for a FIXED-string formal (`string*N in s`) -- the literal's
 * char-count def never matches the formal's capacity def (only the
 * exact count==N coincidence ever compiled). The fixed assign
 * zero-pads; a literal longer than the capacity is a clean compile
 * error (the runtime copy could never hold it). Returns the cell
 * value or VALUE_NONE. */
static void jal_string_fixed_assignment_emit(pfile_t *pf, value_t dst,
    value_t src);
static void jal_string_12bit_fixed_assignment_emit(pfile_t *pf, value_t dst,
    value_t src);
static boolean_t jal_string_12bit_direct_fixed_p(value_t val,
    boolean_t writable);

value_t jal_string_stage_fixed_cell(pfile_t *pf, value_t src,
    variable_sz_t cap)
{
  static unsigned seq;
  char            name[32];
  variable_def_t  bdef;
  variable_def_t  adef;
  variable_t      var;
  value_t         val;

  if (!cap || (value_ct_get(src) > (variable_const_t) cap)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "string literal is %lu characters but the fixed-string"
        " parameter's capacity is %u",
        (unsigned long) value_ct_get(src), (unsigned) cap);
    return VALUE_NONE;
  }
  bdef = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  adef = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_STRING, 0);
  if (!bdef || !adef
      || (RESULT_OK != variable_def_member_add(adef, 0, bdef, cap))) {
    if (adef) {
      variable_def_free(adef);
    } else if (bdef) {
      variable_def_free(bdef);
    }
    return VALUE_NONE;
  }
  sprintf(name, "_string_fixarg%u", seq++);
  if (RESULT_OK != pfile_variable_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL,
      name, adef, VARIABLE_NONE, &var)) {
    variable_def_free(adef);
    return VALUE_NONE;
  }
  val = value_alloc(var);
  variable_release(var);
  if (val) {
    if (jal_string_core_is_12bit(pf)
        && jal_string_12bit_direct_fixed_p(val, BOOLEAN_TRUE)
        && jal_string_12bit_direct_fixed_p(src, BOOLEAN_FALSE)) {
      jal_string_12bit_fixed_assignment_emit(pf, val, src);
    } else {
      jal_string_fixed_assignment_emit(pf, val, src);
    }
  }
  return val;
}

/*
 * Fixed-capacity string `var string*N`: a plain byte array whose outer def
 * carries the STRING flag (no heap handle). Assignment and `&` concatenation
 * on these copy effective text bytes into the destination and zero-fill the
 * remainder; a total longer than N leaves the destination unchanged and
 * sets `_string_error` (STRING_ERROR_OVERFLOW).
 */
boolean_t jal_string_is_fixed(value_t val)
{
  return val && value_is_array(val) && value_is_string(val)
      && !jal_string_is_dynamic(val);
}

static boolean_t jal_string_global_byte_alloc(pfile_t *pf, const char *name,
  flag_t flags, variable_const_t init);
static boolean_t jal_string_global_const_alloc(pfile_t *pf, const char *name,
  variable_const_t init);

static boolean_t jal_string_fixed_runtime_ensure_impl(pfile_t *pf,
    boolean_t gate)
{
  variable_t err;

  if (gate) {
    jal_string_core_op_gate(pf);
  }
  err = pfile_variable_find(pf, PFILE_LOG_NONE, _STRING_ERROR_NAME, 0);
  if (err) {
    variable_release(err);
    return BOOLEAN_TRUE;
  }
  /* fixed strings need no heap: only the shared error byte and the
   * symbolic error constants */
  return jal_string_global_byte_alloc(pf, _STRING_ERROR_NAME,
           VARIABLE_DEF_FLAG_NONE, _STRING_ERROR_NONE)
      && jal_string_global_const_alloc(pf, "_string_error_none",
           _STRING_ERROR_NONE)
      && jal_string_global_const_alloc(pf, "_string_error_heap_full",
           _STRING_ERROR_HEAP_FULL)
      && jal_string_global_const_alloc(pf, "_string_error_overflow",
           _STRING_ERROR_OVERFLOW)
      && jal_string_global_const_alloc(pf, "_string_error_invalid",
           _STRING_ERROR_INVALID)
      && jal_string_global_const_alloc(pf, "_string_error_range",
           _STRING_ERROR_RANGE)
      && jal_string_global_const_alloc(pf, "string_error_none",
           _STRING_ERROR_NONE)
      && jal_string_global_const_alloc(pf, "string_error_heap_full",
           _STRING_ERROR_HEAP_FULL)
      && jal_string_global_const_alloc(pf, "string_error_overflow",
           _STRING_ERROR_OVERFLOW)
      && jal_string_global_const_alloc(pf, "string_error_invalid",
           _STRING_ERROR_INVALID)
      && jal_string_global_const_alloc(pf, "string_error_range",
           _STRING_ERROR_RANGE);
}

static boolean_t jal_string_fixed_runtime_ensure(pfile_t *pf)
{
  return jal_string_fixed_runtime_ensure_impl(pf, BOOLEAN_TRUE);
}

/* 12-bit direct fixed-string code needs the error cell/constants but must not
 * take the run-time-string gate: the code it emits uses constant addresses. */
static boolean_t jal_string_fixed_runtime_ensure_direct(pfile_t *pf)
{
  return jal_string_fixed_runtime_ensure_impl(pf, BOOLEAN_FALSE);
}

boolean_t jal_string_error_cell_ensure(pfile_t *pf)
{
  /* The error-hook prologue is not a string operation: allocate its cell
   * without taking the 12-bit string gate. */
  return jal_string_fixed_runtime_ensure_impl(pf, BOOLEAN_FALSE);
}

/* Start an operation that can report a string error from STRING_ERROR_NONE,
 * so a successful operation reads back none rather than a stale earlier
 * code.  Operations that cannot report an error (an unchecked character read,
 * a compile-time-resolved character store) must not call this. */
static void jal_string_error_clear_emit(pfile_t *pf)
{
  value_t cell;
  value_t none;

  if (!jal_string_error_cell_ensure(pf)) {
    return;
  }
  cell = jal_string_named_value_get(pf, _STRING_ERROR_NAME);
  none = jal_string_const_get(pf, _STRING_ERROR_NONE);
  if (cell && none) {
    jal_string_assign_value(pf, cell, none);
  }
  value_release(cell);
  value_release(none);
}

/* A fixed string value that the 12-bit back end can address with constant
 * file/ROM operands: no pointer, no indirect flag and a constant base offset.
 * `writable` additionally rejects const storage. */
static boolean_t jal_string_12bit_direct_fixed_p(value_t val,
    boolean_t writable)
{
  variable_t var;
  value_t    baseofs;

  if (!val || !jal_string_is_fixed(val)) {
    return BOOLEAN_FALSE;
  }
  if (jal_string_is_dynamic(val) || jal_string_pointer_is(val)) {
    return BOOLEAN_FALSE;
  }
  if (value_is_pointer(val)
      || value_flag_test(val, VALUE_FLAG_POINTER)
      || value_flag_test(val, VALUE_FLAG_INDIRECT)
      || value_is_indirect(val)) {
    return BOOLEAN_FALSE;
  }
  baseofs = value_baseofs_get(val);
  if (baseofs && !value_is_const(baseofs)) {
    return BOOLEAN_FALSE;
  }
  var = value_variable_get(val);
  if (!var || variable_is_pointer(var)
      || variable_label_get(var) || variable_value_get(var)) {
    return BOOLEAN_FALSE;
  }
  if (writable && (variable_is_const(var) || value_is_const(val))) {
    return BOOLEAN_FALSE;
  }
  return BOOLEAN_TRUE;
}

/* A direct fixed string that can take a runtime character subscript on the
 * 12-bit core.  The outer def must be one string array (a byte member), not
 * an array of strings; baseofs2 must be free for the runtime index. */
boolean_t jal_string_12bit_fixed_runtime_base_p(pfile_t *pf, value_t val)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        elem;

  if (!pf || !val || !jal_string_core_is_12bit(pf)) {
    return BOOLEAN_FALSE;
  }
  if (value_flag_test(val, VALUE_FLAG_STRING_RAGGED_VIEW)) {
    return BOOLEAN_FALSE;
  }
  if (!jal_string_12bit_direct_fixed_p(val, BOOLEAN_FALSE)) {
    return BOOLEAN_FALSE;
  }
  if (VALUE_NONE != value_baseofs2_get(val)) {
    return BOOLEAN_FALSE;
  }
  def = value_def_get(val);
  if (!def || (VARIABLE_DEF_TYPE_ARRAY != variable_def_type_get(def))) {
    return BOOLEAN_FALSE;
  }
  mbr = variable_def_member_get(def);
  if (!mbr || variable_def_member_link_get(mbr)) {
    return BOOLEAN_FALSE;
  }
  elem = variable_def_member_def_get(mbr);
  if (!elem || (VARIABLE_DEF_TYPE_INTEGER != variable_def_type_get(elem))
      || (1 != variable_def_sz_get(elem))
      || variable_def_flag_test(elem, VARIABLE_DEF_FLAG_BIT)) {
    return BOOLEAN_FALSE;
  }
  return BOOLEAN_TRUE;
}

static value_t jal_string_parse_operand(pfile_t *pf);
static boolean_t jal_string_is_numeric_value(value_t val);
static value_t jal_string_chain_item_resolve(pfile_t *pf, value_t item,
    value_t *len);
/* effective text length of any string source (dynamic field, const scan,
 * fixed runtime scan); see the definition for the exact rules */
static value_t jal_string_text_len_emit(pfile_t *pf, value_t src);
static value_t jal_string_fixed_cell_get(pfile_t *pf, variable_sz_t cap,
    const char *prefix);
static void jal_string_fixed_concat_emit(pfile_t *pf, value_t dst,
    value_t *items, size_t item_ct);
static value_t jal_string_12bit_fixed_text_len_emit(pfile_t *pf,
    value_t src);
static value_t jal_string_12bit_relation_emit_dst(pfile_t *pf, value_t dst,
    value_t left, value_t right, operator_t op);
static value_t jal_string_number_source_emit(pfile_t *pf, value_t v,
    value_t *len_out);
value_t jal_string_concat_chain_emit(pfile_t *pf, value_t first);

value_t jal_string_length_value_get(pfile_t *pf, value_t val)
{
  if (!jal_string_is_dynamic(val) && !jal_string_pointer_is(val)) {
    return VALUE_NONE;
  }
  jal_string_core_gate(pf);
  return jal_string_handle_index_get(pf, val, _STRING_FIELD_LENGTH);
}

/* COUNT of a constant string is its text, not its zero-padded capacity */
value_t jal_string_const_text_len_value_get(pfile_t *pf, value_t val)
{
  return jal_string_text_len_emit(pf, val);
}

/* String actual -> open byte-array formal coercion (call arguments).
 * Allocates a temp byte buffer (capacity bounded by the string heap,
 * or 255 when no heap const is visible), copies the string content in
 * with the string_to_array machinery, and returns the buffer value.
 * The caller passes the buffer to the formal; pair with
 * jal_string_length_value_get for the hidden count parameter (the
 * buffer capacity would over-report). Returns VALUE_NONE when val is
 * not a string.
 *
 * A marshalling buffer larger than one RAM bank is split by the allocator,
 * so a callee body that serves several of them cannot carry any one layout:
 * the BACK END hands the active layout over at run time through a per-formal
 * map (docs/fixes/2026/fix_openarray_formal_chunk_map.md, then
 * docs/fixes/2026/fix_openarray_user_array_percall.md).  Nothing is created here -- the
 * map's size depends on the final placement, so it is created after it. */
value_t jal_string_arg_byte_array(pfile_t *pf, value_t src)
{
  variable_def_t bdef;
  variable_def_t adef;
  value_t        buf;
  value_t        cap_val;
  value_t        res;

  /* only heap strings coerce (directly or through a string pointer);
   * const literals already work as arrays */
  if (!jal_string_is_dynamic(src) && !jal_string_pointer_is(src)) {
    return VALUE_NONE;
  }
  cap_val = pfile_value_find(pf, PFILE_LOG_NONE, "_string_heap_size");
  if (!cap_val) {
    cap_val = pfile_constant_get(pf, 255, VARIABLE_DEF_NONE);
  }
  /* byte[cvalue] def: build array-of-byte with a constant count from
   * the cap value (heap const or the 255 fallback) */
  {
    variable_const_t cap = value_const_get(cap_val);

    value_release(cap_val);
    if (!cap || (cap > 32768)) {
      cap = 255;
    }
    bdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
        VARIABLE_DEF_FLAG_NONE, 1);
    if (!bdef) {
      return VALUE_NONE;
    }
    adef = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
        VARIABLE_DEF_FLAG_NONE, 1);
    if (!adef) {
      return VALUE_NONE;
    }
    variable_def_member_add(adef, 0, bdef, (size_t) cap);
  }
  {
    static unsigned long seq;
    char        nbuf[32];
    result_t    rc;

    /* a real local variable (temps carry no RAM backing, and the
     * callee reads the bytes through the pointer) */
    sprintf(nbuf, "_strarg%lu", seq++);
    rc = pfile_value_alloc(pf, PFILE_VARIABLE_ALLOC_LOCAL, nbuf, adef,
        &buf);
    if (RESULT_OK != rc) {
      pfile_log_syserr(pf, rc);
      return VALUE_NONE;
    }
    /* nb: a marshalling buffer larger than one RAM bank gets a runtime chunk
     * map from the BACK END (one per formal, created after placement) -- see
     * pic_chunk_desc_store / pic_var_chunk_prepare_emit. */
  }
  res = jal_string_to_array_emit(pf, buf, src, VALUE_NONE,
      BOOLEAN_FALSE);
  value_release(res);
  return buf;
}

/* A ragged runtime view is a const sub-array at a runtime offset: it has no
 * static lookup table of its own.  An open-array formal therefore needs the
 * content in RAM: copy the text into a local byte array of the view's
 * capacity and pass that; the caller passes the runtime text length as the
 * hidden count. */
value_t jal_string_ragged_arg_byte_array(pfile_t *pf, value_t src)
{
  variable_def_t bdef;
  variable_def_t adef;
  value_t        buf;
  value_t        res;
  size_t         cap;
  static unsigned long seq;
  char           nbuf[32];
  result_t       rc;

  cap = (size_t) value_ct_get(src);
  if (0U == cap) {
    cap = 1U;
  }
  bdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
      VARIABLE_DEF_FLAG_NONE, 1);
  adef = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_NONE, 0);
  if (!bdef || !adef) {
    if (bdef) {
      variable_def_free(bdef);
    }
    if (adef) {
      variable_def_free(adef);
    }
    return VALUE_NONE;
  }
  if (RESULT_OK != variable_def_member_add(adef, 0, bdef,
      (variable_ct_t) cap)) {
    variable_def_free(bdef);
    variable_def_free(adef);
    return VALUE_NONE;
  }
  sprintf(nbuf, "_ragarg%lu", seq++);
  rc = pfile_value_alloc(pf, PFILE_VARIABLE_ALLOC_LOCAL, nbuf, adef, &buf);
  if (RESULT_OK != rc) {
    pfile_log_syserr(pf, rc);
    return VALUE_NONE;
  }
  res = jal_string_to_array_emit(pf, buf, src, VALUE_NONE,
      BOOLEAN_FALSE);
  value_release(res);
  return buf;
}

static boolean_t jal_string_global_byte_alloc(pfile_t *pf, const char *name,
    flag_t flags, variable_const_t init)
{
  variable_t var;
  variable_def_t def;
  result_t rc;

  var = pfile_variable_find(pf, PFILE_LOG_NONE, name, 0);
  if (var) {
    if (variable_is_array(var) || (1U != variable_sz_get(var))
        || (VARIABLE_DEF_TYPE_INTEGER != variable_type_get(var))) {
      pfile_log(pf, PFILE_LOG_ERR,
          "'%s' is reserved for the compiler (wrong type or width)", name);
      variable_release(var);
      return BOOLEAN_FALSE;
    }
    variable_release(var);
    return BOOLEAN_TRUE;
  }
  var = VARIABLE_NONE;
  def = jal_string_byte_def_alloc(flags);
  if (!def) {
    pfile_log_syserr(pf, ENOMEM);
    return BOOLEAN_FALSE;
  }
  rc = pfile_variable_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL, name, def,
      VARIABLE_NONE, &var);
  if (RESULT_OK != rc) {
    pfile_log_syserr(pf, rc);
    return BOOLEAN_FALSE;
  }
  variable_const_set(var, def, 0, init);
  variable_release(var);
  return BOOLEAN_TRUE;
}

static boolean_t jal_string_global_index_alloc(pfile_t *pf, const char *name,
    flag_t flags, variable_const_t init)
{
  variable_t var;
  variable_def_t def;
  result_t rc;

  var = pfile_variable_find(pf, PFILE_LOG_NONE, name, 0);
  if (var) {
    variable_sz_t want;

    want = jal_string_current_index_size_get(pf);
    if (variable_is_array(var)
        || (VARIABLE_DEF_TYPE_INTEGER != variable_type_get(var))
        || (want && (want != variable_sz_get(var)))) {
      pfile_log(pf, PFILE_LOG_ERR,
          "'%s' is reserved for the compiler (wrong type or width)", name);
      variable_release(var);
      return BOOLEAN_FALSE;
    }
    variable_release(var);
    return BOOLEAN_TRUE;
  }
  def = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER, flags,
      jal_string_current_index_size_get(pf));
  if (!def) {
    pfile_log_syserr(pf, ENOMEM);
    return BOOLEAN_FALSE;
  }
  var = VARIABLE_NONE;
  rc = pfile_variable_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL, name, def,
      VARIABLE_NONE, &var);
  if (RESULT_OK != rc) {
    pfile_log_syserr(pf, rc);
    return BOOLEAN_FALSE;
  }
  variable_const_set(var, def, 0, init);
  variable_release(var);
  return BOOLEAN_TRUE;
}

static boolean_t jal_string_global_const_alloc(pfile_t *pf, const char *name,
    variable_const_t init)
{
  return jal_string_global_byte_alloc(pf, name, VARIABLE_DEF_FLAG_CONST, init);
}

/* Emit initial single free list node at heap[0] (runtime state). */
static void jal_string_runtime_heap_fresh_bootstrap_emit(pfile_t *pf,
    variable_const_t heap_sz, variable_sz_t index_sz, variable_sz_t header_sz,
    variable_const_t free_none)
{
  value_t ofs;
  value_t val;

  ofs = jal_string_const_get(pf, 0);
  val = jal_string_index_const_get(pf, free_none);
  jal_string_heap_index_set(pf, ofs, val);
  value_release(val);
  value_release(ofs);

  ofs = jal_string_const_get(pf, index_sz);
  val = jal_string_index_const_get(pf, heap_sz - header_sz);
  jal_string_heap_index_set(pf, ofs, val);
  value_release(val);
  value_release(ofs);

  ofs = jal_string_const_get(pf, 2 * index_sz);
  val = jal_string_const_get(pf, 0);
  jal_string_heap_index_set(pf, ofs, val);
  value_release(val);
  value_release(ofs);

  ofs = jal_string_named_value_get(pf, _STRING_FREE_HEAD_NAME);
  val = jal_string_const_get(pf, 0);
  jal_string_assign_value(pf, ofs, val);
  value_release(val);
  value_release(ofs);

  ofs = jal_string_named_value_get(pf, _STRING_ERROR_NAME);
  val = jal_string_const_get(pf, _STRING_ERROR_NONE);
  jal_string_assign_value(pf, ofs, val);
  value_release(val);
  value_release(ofs);
}

boolean_t jal_string_runtime_ensure(pfile_t *pf)
{
  value_t heap_sz_val;
  variable_const_t heap_sz;
  variable_sz_t index_sz;
  variable_sz_t header_sz;
  variable_const_t free_none;
  variable_t heap;
  variable_def_t byte_def;
  variable_def_t heap_def;
  result_t rc;

  jal_string_core_gate(pf);
  if (jal_string_state.core_is_12bit) {
    /* the core limitation is the whole story: a missing/!constant
     * _string_heap_size complaint here would just be noise */
    return BOOLEAN_FALSE;
  }
  if (jal_string_state.heap_size_invalid) {
    /* the declaration-time check already explained the problem */
    return BOOLEAN_FALSE;
  }
  heap = pfile_variable_find(pf, PFILE_LOG_NONE, _STRING_HEAP_NAME, 0);
  if (heap) {
    if (!variable_is_array(heap)) {
      pfile_log(pf, PFILE_LOG_ERR,
          "'%s' is reserved for the compiler", _STRING_HEAP_NAME);
      variable_release(heap);
      return BOOLEAN_FALSE;
    }
    variable_release(heap);
    return BOOLEAN_TRUE;
  }

  heap_sz_val = pfile_value_find(pf, PFILE_LOG_NONE, "_string_heap_size");
  if (!heap_sz_val) {
    if (!jal_string_state.heap_size_reported) {
      jal_string_state.heap_size_reported = BOOLEAN_TRUE;
      pfile_log(pf, PFILE_LOG_ERR,
          "dynamic string storage requires `pragma target string_heap_size <bytes>`");
    }
    /* Error recovery: build the smallest valid heap so the library's
     * `var string` formals and bodies still PARSE.  The error above keeps
     * codegen from running; without this the same omission buried the one
     * useful diagnostic under ~26 "not found" lines from strings_dynamic. */
    heap_sz = 4;
  } else if (!value_is_const(heap_sz_val)) {
    if (!jal_string_state.heap_size_reported) {
      jal_string_state.heap_size_reported = BOOLEAN_TRUE;
      pfile_log(pf, PFILE_LOG_ERR,
          "_string_heap_size must be a constant integer "
          "(set it with: pragma target string_heap_size <bytes>)");
    }
    value_release(heap_sz_val);
    return BOOLEAN_FALSE;
  } else {
    heap_sz = value_const_get(heap_sz_val);
    value_release(heap_sz_val);
  }
  index_sz = jal_string_index_size_get(pf, heap_sz);
  if (!index_sz) {
    return BOOLEAN_FALSE;
  }
  /* JAL string runtime uses at most word-sized heap indices; keep in sync
   * with `jal_string_index_max(_STRING_INDEX_WORD)`. */
  if (heap_sz > 65535U) {
    pfile_log(pf, PFILE_LOG_ERR,
        "dynamic string heap is currently limited to 65535 bytes");
    return BOOLEAN_FALSE;
  }
  header_sz = (variable_sz_t) (3 * index_sz);
  if (heap_sz < (variable_const_t) header_sz + 1) {
    pfile_log(pf, PFILE_LOG_ERR,
        "_string_heap_size must reserve at least one payload byte after heap headers");
    return BOOLEAN_FALSE;
  }
  free_none = jal_string_index_max(index_sz);

  byte_def = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  heap_def = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_NONE, 0);
  if (!byte_def || !heap_def
      || (RESULT_OK != variable_def_member_add(heap_def, 0, byte_def,
          (variable_ct_t) heap_sz))) {
    pfile_log_syserr(pf, ENOMEM);
    return BOOLEAN_FALSE;
  }
  heap = VARIABLE_NONE;
  rc = pfile_variable_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL,
      _STRING_HEAP_NAME, heap_def, VARIABLE_NONE, &heap);
  if (RESULT_OK != rc) {
    pfile_log_syserr(pf, rc);
    return BOOLEAN_FALSE;
  }
  variable_release(heap);

  if (!jal_string_global_index_alloc(pf, _STRING_FREE_HEAD_NAME,
      VARIABLE_DEF_FLAG_NONE, 0)
      || !jal_string_global_byte_alloc(pf, _STRING_CPT_N_NAME,
        VARIABLE_DEF_FLAG_NONE, 0)
      || !jal_string_global_byte_alloc(pf, _STRING_ERROR_NAME,
        VARIABLE_DEF_FLAG_NONE, _STRING_ERROR_NONE)
      || !jal_string_global_const_alloc(pf, "_string_error_none",
        _STRING_ERROR_NONE)
      || !jal_string_global_const_alloc(pf, "_string_error_heap_full",
        _STRING_ERROR_HEAP_FULL)
      || !jal_string_global_const_alloc(pf, "_string_error_overflow",
        _STRING_ERROR_OVERFLOW)
      || !jal_string_global_const_alloc(pf, "_string_error_invalid",
        _STRING_ERROR_INVALID)) {
    return BOOLEAN_FALSE;
  }
  jal_string_runtime_heap_fresh_bootstrap_emit(pf, heap_sz, index_sz, header_sz,
      free_none);
  return BOOLEAN_TRUE;
}

/* A runtime-indexed const table read is a lookup value; the branch lowering
 * does not materialize it, so copy it to a RAM temp before a relation. */
static value_t jal_string_lookup_temp_get(pfile_t *pf, value_t v)
{
  value_t tmp;

  if (!v || !value_is_lookup(v)) {
    return VALUE_NONE;
  }
  tmp = pfile_value_temp_get_from_def(pf, value_def_get(v));
  if (tmp) {
    pfile_cmd_op_add_assign(pf, OPERATOR_ASSIGN, &tmp, v);
  }
  return tmp;
}

static void jal_string_branch_if_const_cmp(pfile_t *pf, operator_t op,
    value_t val, variable_const_t n, cmd_branchcond_t cond, label_t lbl)
{
  value_t c;
  value_t test;
  value_t ltmp;

  ltmp = jal_string_lookup_temp_get(pf, val);
  if (ltmp) {
    val = ltmp;
  }
  c = jal_string_index_const_get(pf, n);
  /* compiler-generated relation: fold quietly (a heap-size cap vs an
   * index-typed length is provably dead at cap == index max, e.g.) */
  pfile_relation_warning_hold(pf);
  test = jal_string_binary_emit(pf, op, val, c);
  pfile_relation_warning_release(pf);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, cond, lbl, test,
      VALUE_NONE, 0);
  value_release(test);
  value_release(c);
  if (ltmp) {
    value_release(ltmp);
  }
}

static void jal_string_branch_if_value_cmp(pfile_t *pf, operator_t op,
    value_t a, value_t b, cmd_branchcond_t cond, label_t lbl)
{
  value_t test;
  value_t lta;
  value_t ltb;

  lta = jal_string_lookup_temp_get(pf, a);
  if (lta) {
    a = lta;
  }
  ltb = jal_string_lookup_temp_get(pf, b);
  if (ltb) {
    b = ltb;
  }
  pfile_relation_warning_hold(pf);
  test = jal_string_binary_emit(pf, op, a, b);
  pfile_relation_warning_release(pf);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, cond, lbl, test,
      VALUE_NONE, 0);
  value_release(test);
  if (lta) {
    value_release(lta);
  }
  if (ltb) {
    value_release(ltb);
  }
}

/* 12-bit unrolled code reuses one boolean temp for every comparison branch,
 * so the packed bit pool grows with the number of operations, not with the
 * string capacity.  (`jal_string_branch_if_value_cmp` allocates a fresh
 * relation temp per call.) */
static void jal_string_12bit_branch_if_cmp(pfile_t *pf, operator_t op,
    value_t a, value_t b, label_t lbl, value_t test)
{
  value_t t;
  value_t lta;
  value_t ltb;
  variable_const_t av;
  variable_const_t bv;
  boolean_t known;
  boolean_t truth;

  /* A branch whose operands are both constant must not consume a relation
   * temp: the p-code optimizer otherwise fuses it with the previous status
   * producer.  Carry the decision into the branch itself. */
  if (value_is_const(a) && value_is_const(b)) {
    av = value_const_get(a);
    bv = value_const_get(b);
    known = BOOLEAN_TRUE;
    truth = BOOLEAN_FALSE;
    switch (op) {
      case OPERATOR_EQ:
        truth = (av == bv) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
        break;
      case OPERATOR_NE:
        truth = (av != bv) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
        break;
      case OPERATOR_LT:
        truth = (av < bv) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
        break;
      case OPERATOR_LE:
        truth = (av <= bv) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
        break;
      case OPERATOR_GT:
        truth = (av > bv) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
        break;
      case OPERATOR_GE:
        truth = (av >= bv) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
        break;
      default:
        known = BOOLEAN_FALSE;
        break;
    }
    if (known) {
      if (truth) {
        pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO,
            CMD_BRANCHCOND_NONE, lbl, VALUE_NONE, VALUE_NONE, 0);
      }
      return;
    }
  }

  lta = jal_string_lookup_temp_get(pf, a);
  if (lta) {
    a = lta;
  }
  ltb = jal_string_lookup_temp_get(pf, b);
  if (ltb) {
    b = ltb;
  }
  t = value_clone(test);
  if (!t) {
    pfile_log_syserr(pf, ENOMEM);
    value_release(lta);
    value_release(ltb);
    return;
  }
  pfile_relation_warning_hold(pf);
  pfile_cmd_op_add(pf, op, &t, a, b);
  pfile_relation_warning_release(pf);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_TRUE, lbl,
      t, VALUE_NONE, 0);
  value_release(t);
  value_release(lta);
  value_release(ltb);
}

static value_t jal_string_source_byte_get(pfile_t *pf, value_t src,
    value_t idx)
{
  value_t src_byte;

  if (!src
      || (!jal_string_is_dynamic(src) && !jal_string_pointer_is(src)
        && !value_is_array(src) && !value_is_pointer(src)
        && !value_flag_test(src, VALUE_FLAG_POINTER))) {
    pfile_log(pf, PFILE_LOG_ERR, "string value expected");
    return jal_string_const_get(pf, 0);
  }
  if (jal_string_is_dynamic(src) || jal_string_pointer_is(src)) {
    value_t src_off;
    value_t src_payload;

    src_off = jal_string_handle_index_get(pf, src, _STRING_FIELD_OFFSET);
    src_payload = jal_string_add_const(pf, src_off,
        jal_string_header_size_get(pf));
    value_release(src_off);
    {
      value_t tmp;

      tmp = jal_string_binary_emit(pf, OPERATOR_ADD, src_payload, idx);
      value_release(src_payload);
      src_payload = tmp;
    }
    src_byte = jal_string_heap_elem_get(pf, src_payload);
    value_release(src_payload);
  } else {
    src_byte = jal_string_array_elem_get(pf, src, idx);
  }
  return src_byte;
}

static void jal_string_copy_at_emit(pfile_t *pf, value_t dst, value_t src,
    value_t len, value_t dst_start)
{
  label_t loop_lbl;
  label_t done_lbl;
  value_t idx;
  value_t dst_off;
  value_t dst_payload;
  value_t src_byte;
  value_t dst_byte;
  value_t one;

  loop_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);
  idx = jal_string_temp_index_get(pf);
  one = jal_string_const_get(pf, 1);
  src_byte = VALUE_NONE;
  dst_byte = VALUE_NONE;
  dst_payload = VALUE_NONE;
  dst_off = jal_string_handle_index_get(pf, dst, _STRING_FIELD_OFFSET);

  {
    value_t zero;

    zero = jal_string_const_get(pf, 0);
    jal_string_assign_value(pf, idx, zero);
    value_release(zero);
  }
  pfile_cmd_label_add(pf, loop_lbl);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, idx, len,
      CMD_BRANCHCOND_TRUE, done_lbl);

  dst_payload = jal_string_add_const(pf, dst_off,
      jal_string_header_size_get(pf));
  {
    value_t tmp;
    value_t dst_idx;

    dst_idx = jal_string_binary_emit(pf, OPERATOR_ADD, dst_start, idx);
    tmp = jal_string_binary_emit(pf, OPERATOR_ADD, dst_payload, dst_idx);
    value_release(dst_idx);
    value_release(dst_payload);
    dst_payload = tmp;
  }
  dst_byte = jal_string_heap_elem_get(pf, dst_payload);

  src_byte = jal_string_source_byte_get(pf, src, idx);
  jal_string_assign_value(pf, dst_byte, src_byte);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &idx, idx, one);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      loop_lbl, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, done_lbl);

  value_release(dst_byte);
  value_release(src_byte);
  value_release(dst_payload);
  value_release(dst_off);
  value_release(idx);
  value_release(one);
  label_release(done_lbl);
  label_release(loop_lbl);
}

static value_t jal_string_bool_result_get(pfile_t *pf, boolean_t init)
{
  value_t result;
  value_t val;

  result = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1);
  val = jal_string_const_get(pf, init ? 1 : 0);
  jal_string_assign_value(pf, result, val);
  value_release(val);
  return result;
}

static void jal_string_bool_assign(pfile_t *pf, value_t dst, boolean_t val)
{
  value_t cval;

  cval = jal_string_const_get(pf, val ? 1 : 0);
  jal_string_assign_value(pf, dst, cval);
  value_release(cval);
}

static value_t jal_string_heap_payload_byte_get(pfile_t *pf, value_t off,
    value_t idx)
{
  value_t payload;
  value_t src_byte;
  value_t tmp;

  payload = jal_string_add_const(pf, off, jal_string_header_size_get(pf));
  tmp = jal_string_binary_emit(pf, OPERATOR_ADD, payload, idx);
  value_release(payload);
  payload = tmp;
  src_byte = jal_string_heap_elem_get(pf, payload);
  value_release(payload);
  return src_byte;
}

/* --- heap-string subscripts (str[i]: read/write the i-th character) ---
 * A subscripted dynamic string parses to the normal element view (byte
 * def, the string variable, baseofs = the UNSCALED index -- string
 * elements are bytes so the MUL-by-esz path is skipped). That view on a
 * heap string would read the HANDLE's storage, so rvalue uses are
 * replaced at parse time with this emitted payload load, and the
 * assignment path routes the element view to the payload store below.
 * Unchecked, exactly like array subscripts: an index at or past the
 * effective length reads/writes whatever shares the block, and a write
 * past the block capacity corrupts the next header. */

boolean_t jal_string_fixed_index_p(value_t val)
{
  return (val && value_flag_test(val, VALUE_FLAG_STRING_FIXED_INDEX)
      && (VALUE_NONE != value_baseofs2_get(val))) ? BOOLEAN_TRUE
    : BOOLEAN_FALSE;
}

boolean_t jal_string_subscript_value_is(value_t val)
{
  variable_t var;

  if (!val) {
    return BOOLEAN_FALSE;
  }
  if (jal_string_fixed_index_p(val)) {
    return BOOLEAN_TRUE;
  }
  if ((VALUE_NONE != value_baseofs2_get(val))
      && jal_string_is_dynamic(val)) {
    return BOOLEAN_TRUE;
  }
  if (VALUE_NONE == value_baseofs_get(val)) {
    return BOOLEAN_FALSE;
  }
  var = value_variable_get(val);
  if (var && (VARIABLE_NONE != var)
      && variable_def_flag_test(variable_def_get(var),
           VARIABLE_DEF_FLAG_OPENARRAY)) {
    /* an open-array formal of strings: `a[i]` is the element (a handle),
     * not a character subscript of a pointer string */
    return BOOLEAN_FALSE;
  }
  if (var && (VARIABLE_NONE != var)
      && variable_def_flag_test(variable_def_get(var),
           VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
    return BOOLEAN_TRUE;
  }
  return jal_string_pointer_is(val);
}

/* base string value of a subscripted element view (drops the index,
 * restores the STRING def so the handle machinery sees a dynamic
 * string) plus a locked clone of the index itself */
static boolean_t jal_string_subscript_split(pfile_t *pf, value_t elem,
    value_t *pbase, value_t *pidx)
{
  variable_t var;
  value_t    base;
  value_t    idx;

  UNUSED(pf);
  var = value_variable_get(elem);
  if (!var || (VARIABLE_NONE == var)) {
    return BOOLEAN_FALSE;
  }
  base = value_clone(elem);
  if (!base) {
    return BOOLEAN_FALSE;
  }
  value_flag_clr(base, VALUE_FLAG_STRING_FIXED_INDEX);
  if (VALUE_NONE != value_baseofs2_get(elem)) {
    /* heap-string character subscript: baseofs2 carries the character
     * index, baseofs (if any) is the element offset of the handle */
    idx = value_clone(value_baseofs2_get(elem));
    value_baseofs2_set(base, VALUE_NONE);
  } else {
    idx = value_clone(value_baseofs_get(elem));
    value_baseofs_set(base, VALUE_NONE);
    value_def_set(base, variable_def_get(var));
  }
  if (!idx) {
    value_release(base);
    return BOOLEAN_FALSE;
  }
  value_lock(idx);
  *pbase = base;
  *pidx  = idx;
  return BOOLEAN_TRUE;
}

/* expose the base/index split to the front-end semantic layer */
boolean_t jal_string_subscript_split_public(pfile_t *pf, value_t elem,
    value_t *pbase, value_t *pidx)
{
  return jal_string_subscript_split(pf, elem, pbase, pidx);
}

/* record that PROC may grow VAR (VARIABLE_NONE = an unnamed string); the
 * boolean flag stays the cheap "grows something" summary */
static void jal_string_grow_add(pfile_proc_t *proc, variable_t var)
{
  size_t ii;

  for (ii = 0; ii < jal_string_state.grow_used; ii++) {
    if ((jal_string_state.grow[ii].proc == proc)
        && (jal_string_state.grow[ii].var == var)) {
      return;
    }
  }
  if (jal_string_state.grow_used == jal_string_state.grow_alloc) {
    size_t                 resize;
    jal_string_grow_ent_t *tmp;

    resize = jal_string_state.grow_alloc
      ? 2 * jal_string_state.grow_alloc : 16;
    tmp = realloc(jal_string_state.grow, resize * sizeof(*tmp));
    if (!tmp) {
      return;   /* the flag below keeps the conservative behaviour */
    }
    jal_string_state.grow       = tmp;
    jal_string_state.grow_alloc = resize;
  }
  jal_string_state.grow[jal_string_state.grow_used].proc = proc;
  jal_string_state.grow[jal_string_state.grow_used].var  = var;
  jal_string_state.grow_used++;
  if (!pfile_proc_flag_test(proc, PFILE_PROC_FLAG_STRING_REALLOC)) {
    pfile_proc_flag_set(proc, PFILE_PROC_FLAG_STRING_REALLOC);
  }
}

/* does VAR belong to one of PROC's own parameters? (a growth of a formal
 * moves whatever THIS call bound to it) */
static boolean_t jal_string_var_is_formal(pfile_proc_t *proc, variable_t var)
{
  size_t ct;
  size_t ii;

  ct = pfile_proc_param_ct_get(proc);
  for (ii = 0; ii < ct; ii++) {
    value_t    pval;
    variable_t pv;

    pval = pfile_proc_param_get(proc, ii);
    pv   = pval ? value_variable_get(pval) : VARIABLE_NONE;
    if (pv && (VARIABLE_NONE != pv) && (pv == var)) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

void jal_string_note_realloc(pfile_t *pf)
{
  pfile_proc_t *proc;

  proc = pfile_proc_active_get(pf);
  if (proc && (PFILE_PROC_NONE != proc)) {
    jal_string_grow_add(proc, VARIABLE_NONE);
  }
}

/* the growth emitters that know their destination: a NAMED string
 * variable (user string, formal, or compiler cell) records that exact
 * identity; anything else -- a pointer's designated string, a value with
 * no variable -- records the unnamed catch-all */
void jal_string_note_realloc_dst(pfile_t *pf, value_t dst)
{
  pfile_proc_t *proc;
  variable_t    var;

  proc = pfile_proc_active_get(pf);
  if (!proc || (PFILE_PROC_NONE == proc)) {
    return;
  }
  var = VARIABLE_NONE;
  if (dst && !jal_string_pointer_is(dst)) {
    variable_t v;

    v = value_variable_get(dst);
    if (v && (VARIABLE_NONE != v)) {
      var = v;
    }
  }
  jal_string_grow_add(proc, var);
}

/* the callee's grow-set carried into the caller at a call site, with the
 * callee's FORMALS substituted by this call's actuals (a formal's growth
 * moves whatever was passed); unnamed and named-non-formal entries pass
 * through unchanged */
void jal_string_grow_propagate(pfile_t *pf, pfile_proc_t *caller,
    pfile_proc_t *callee, value_t *parms, size_t param_ct)
{
  size_t ii;

  if (!caller || (PFILE_PROC_NONE == caller)) {
    return;
  }
  if (!callee || (PFILE_PROC_NONE == callee)
      || pfile_proc_flag_test(callee, PFILE_PROC_FLAG_TASK)
      || pfile_proc_flag_test(callee, PFILE_PROC_FLAG_REENTRANT)
      || !label_flag_test(pfile_proc_label_get(callee),
           LABEL_FLAG_DEFINED)) {
    /* indirect, task, reentrant or unparsed: the growth target is not
     * nameable at this call site */
    jal_string_grow_add(caller, VARIABLE_NONE);
    if (!callee || (PFILE_PROC_NONE == callee)) {
      return;
    }
  }
  for (ii = 0; ii < jal_string_state.grow_used; ii++) {
    variable_t var;

    if (jal_string_state.grow[ii].proc != callee) {
      continue;
    }
    var = jal_string_state.grow[ii].var;
    if ((VARIABLE_NONE != var) && jal_string_var_is_formal(callee, var)) {
      value_t    actual;
      variable_t av;
      size_t     ct;
      size_t     pi;

      actual = VALUE_NONE;
      ct     = pfile_proc_param_ct_get(callee);
      for (pi = 0; pi < ct; pi++) {
        value_t    pval;
        variable_t pv;

        pval = pfile_proc_param_get(callee, pi);
        pv   = pval ? value_variable_get(pval) : VARIABLE_NONE;
        if (pv && (VARIABLE_NONE != pv) && (pv == var)) {
          actual = (parms && (pi < param_ct)) ? parms[pi] : VALUE_NONE;
          break;
        }
      }
      av = VARIABLE_NONE;
      if (actual && !jal_string_pointer_is(actual)) {
        variable_t v;

        v = value_variable_get(actual);
        if (v && (VARIABLE_NONE != v)) {
          av = v;
        }
      }
      jal_string_grow_add(caller, av);
    } else {
      jal_string_grow_add(caller, var);
    }
  }
  (void) pf;
}

/* note (or query) that the ACTIVE procedure's body assigns through the
 * open-array formal whose variable is VAR -- read-only formals keep the
 * payload view; only storing formals need the string clone */
void jal_string_formal_store_note(pfile_t *pf, variable_t var)
{
  pfile_proc_t *proc;
  size_t        ii;

  proc = pfile_proc_active_get(pf);
  if (!proc || (PFILE_PROC_NONE == proc) || !var
      || (VARIABLE_NONE == var)) {
    return;
  }
  for (ii = 0; ii < jal_string_state.formal_store_used; ii++) {
    if ((jal_string_state.formal_store[ii].proc == proc)
        && (jal_string_state.formal_store[ii].var == var)) {
      return;
    }
  }
  if (jal_string_state.formal_store_used
      == jal_string_state.formal_store_alloc) {
    size_t                 resize;
    jal_string_grow_ent_t *tmp;

    resize = jal_string_state.formal_store_alloc
      ? 2 * jal_string_state.formal_store_alloc : 16;
    tmp = realloc(jal_string_state.formal_store, resize * sizeof(*tmp));
    if (!tmp) {
      return;
    }
    jal_string_state.formal_store       = tmp;
    jal_string_state.formal_store_alloc = resize;
  }
  jal_string_state.formal_store[jal_string_state.formal_store_used].proc
    = proc;
  jal_string_state.formal_store[jal_string_state.formal_store_used].var
    = var;
  jal_string_state.formal_store_used++;
}

boolean_t jal_string_formal_stored_get(pfile_proc_t *proc, variable_t var)
{
  size_t ii;

  for (ii = 0; ii < jal_string_state.formal_store_used; ii++) {
    if ((jal_string_state.formal_store[ii].proc == proc)
        && (jal_string_state.formal_store[ii].var == var)) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* note (or query) that the ACTIVE procedure's body reads a character/element
 * through the open-array formal whose variable is VAR.  This is separate from
 * a body store; a COUNT-only formal has neither note. */
void jal_string_formal_subscript_note(pfile_t *pf, variable_t var)
{
  pfile_proc_t *proc;
  size_t        ii;

  proc = pfile_proc_active_get(pf);
  if (!proc || (PFILE_PROC_NONE == proc) || !var
      || (VARIABLE_NONE == var)) {
    return;
  }
  for (ii = 0; ii < jal_string_state.formal_subscript_used; ii++) {
    if ((jal_string_state.formal_subscript[ii].proc == proc)
        && (jal_string_state.formal_subscript[ii].var == var)) {
      return;
    }
  }
  if (jal_string_state.formal_subscript_used
      == jal_string_state.formal_subscript_alloc) {
    size_t                 resize;
    jal_string_grow_ent_t *tmp;

    resize = jal_string_state.formal_subscript_alloc
      ? 2 * jal_string_state.formal_subscript_alloc : 16;
    tmp = realloc(jal_string_state.formal_subscript, resize * sizeof(*tmp));
    if (!tmp) {
      return;
    }
    jal_string_state.formal_subscript       = tmp;
    jal_string_state.formal_subscript_alloc = resize;
  }
  jal_string_state.formal_subscript[jal_string_state.formal_subscript_used].proc
    = proc;
  jal_string_state.formal_subscript[jal_string_state.formal_subscript_used].var
    = var;
  jal_string_state.formal_subscript_used++;
}

boolean_t jal_string_formal_subscripted_get(pfile_proc_t *proc, variable_t var)
{
  size_t ii;

  for (ii = 0; ii < jal_string_state.formal_subscript_used; ii++) {
    if ((jal_string_state.formal_subscript[ii].proc == proc)
        && (jal_string_state.formal_subscript[ii].var == var)) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* may the CALLEE reallocate the string behind ACTUAL?  FALSE = provably
 * not, so the payload view is sound; TRUE = keep the snapshot (or, for
 * the out direction, the refusal).  Clean callees answer FALSE without
 * touching the set at all. */
boolean_t jal_string_grow_aliases(pfile_proc_t *callee, value_t actual)
{
  size_t ii;

  if (!callee || (PFILE_PROC_NONE == callee)) {
    return BOOLEAN_TRUE;   /* indirect: unknown target */
  }
  if (!pfile_proc_flag_test(callee, PFILE_PROC_FLAG_STRING_REALLOC)) {
    return BOOLEAN_FALSE;
  }
  if (!actual || jal_string_pointer_is(actual)) {
    /* the view source is whatever a pointer designates: any growth could
     * be moving it (pointer binds are runtime data) */
    return BOOLEAN_TRUE;
  } else {
    variable_t av;

    av = value_variable_get(actual);
    if (!av || (VARIABLE_NONE == av)) {
      return BOOLEAN_TRUE;
    }
    for (ii = 0; ii < jal_string_state.grow_used; ii++) {
      variable_t var;

      if (jal_string_state.grow[ii].proc != callee) {
        continue;
      }
      var = jal_string_state.grow[ii].var;
      if ((VARIABLE_NONE == var) || (var == av)
          || jal_string_var_is_formal(callee, var)) {
        return BOOLEAN_TRUE;
      }
    }
  }
  return BOOLEAN_FALSE;
}

boolean_t jal_string_grow_aliases_other(pfile_proc_t *callee,
    variable_t formal, value_t actual)
{
  variable_t av;
  size_t ii;

  if (!callee || (PFILE_PROC_NONE == callee)) {
    return BOOLEAN_TRUE;
  }
  if (!pfile_proc_flag_test(callee, PFILE_PROC_FLAG_STRING_REALLOC)) {
    return BOOLEAN_FALSE;
  }
  if (!actual || jal_string_pointer_is(actual)) {
    /* a pointer actual designates its string at run time: any growth in
     * the callee could move it (same conservatism as the view gate) */
    return BOOLEAN_TRUE;
  }
  av = value_variable_get(actual);
  if (!av || (VARIABLE_NONE == av)) {
    return BOOLEAN_TRUE;
  }
  for (ii = 0; ii < jal_string_state.grow_used; ii++) {
    variable_t var;

    if (jal_string_state.grow[ii].proc != callee) {
      continue;
    }
    var = jal_string_state.grow[ii].var;
    if ((VARIABLE_NONE == var) || (var == av)) {
      /* unnamed (pointer/indexed) growth, or growth of the very variable
       * passed here -- the clone's handle copy cannot see it */
      return BOOLEAN_TRUE;
    }
    if ((var != formal) && jal_string_var_is_formal(callee, var)) {
      /* growth of ANOTHER formal: it may be the same string re-passed */
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

value_t jal_string_arg_payload_ptr(pfile_t *pf, value_t str, value_t *len_out)
{
  static unsigned ptr_no;
  char             name[32];
  variable_def_t   byte_def;
  variable_def_t   ptr_def;
  variable_t       var;
  value_t          off;
  value_t          payload;
  value_t          elem;
  value_t          ptr_val;

  if (!str || !jal_string_runtime_ensure(pf)) {
    return VALUE_NONE;
  }
  off = jal_string_handle_index_get(pf, str, _STRING_FIELD_OFFSET);
  if (!off) {
    return VALUE_NONE;
  }
  payload = jal_string_add_const(pf, off, jal_string_header_size_get(pf));
  value_release(off);
  if (!payload) {
    return VALUE_NONE;
  }
  elem = jal_string_heap_elem_get(pf, payload);
  value_release(payload);
  if (!elem) {
    return VALUE_NONE;
  }
  byte_def = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  ptr_def  = variable_def_alloc(0, VARIABLE_DEF_TYPE_POINTER,
      VARIABLE_DEF_FLAG_NONE, pfile_pointer_width_get(pf));
  if (byte_def && ptr_def) {
    variable_def_member_add(ptr_def, 0, byte_def, 1);
  }
  var = VARIABLE_NONE;
  sprintf(name, "_string_argptr%u", ptr_no);
  ptr_no++;
  if (!byte_def || !ptr_def
      || (RESULT_OK != pfile_variable_alloc(pf,
            PFILE_VARIABLE_ALLOC_GLOBAL, name, ptr_def, VARIABLE_NONE,
            &var))
      || (VARIABLE_NONE == var)) {
    if (byte_def) { variable_def_free(byte_def); }
    if (ptr_def)  { variable_def_free(ptr_def);  }
    value_release(elem);
    return VALUE_NONE;
  }
  ptr_val = value_alloc(var);
  variable_pointer_bound_ct_bump(var);
  /* the pointer's only READER may be the call emission itself (an OUT
   * actual is a write target at parse time, so the p-code never sees a
   * read): without a use count the variable-reduce pass drops the cell and
   * the callee receives a null payload pointer (found on the PIC32 view) */
  variable_use_ct_bump(var, CTR_BUMP_INCR);
  variable_release(var);
  if (!ptr_val) {
    value_release(elem);
    return VALUE_NONE;
  }
  pfile_cmd_op_add(pf, OPERATOR_POINTER_ASSIGN, &ptr_val, elem, VALUE_NONE);
  value_release(elem);
  if (len_out) {
    *len_out = jal_string_length_value_get(pf, str);
  }
  return ptr_val;
}

/*
 * A string payload handed to an open-array formal as a VIEW (docs/fixes/
 * fix_string_arg_view.md): the actual becomes the HEAP ARRAY value, the
 * payload's base offset (handle.OFFSET + header) is staged into a
 * compiler-owned word at the call site, and the back end installs the
 * heap's chunk layout plus that base word into the formal's runtime map
 * (pic_var_strview_site_record keys the staging global to this actual
 * value, which survives to call emission through the cmd params).  The
 * callee reads and writes the payload in place, count-bounded by COUNT(s)
 * -- the length never changes through the view.
 */
value_t jal_string_arg_payload_view(pfile_t *pf, value_t str, value_t *len_out)
{
  static unsigned base_no;
  char             name[32];
  variable_def_t   wdef;
  variable_t       var;
  value_t          off;
  value_t          payload;
  value_t          bval;
  value_t          heap;

  if (!str || !jal_string_runtime_ensure(pf)) {
    return VALUE_NONE;
  }
  /* FLAT targets (PIC32/ESP32: 4-byte pointers) have no bank chunks and no
   * runtime map machinery -- the view is the by-ref payload POINTER, and a
   * write through an open-array formal is a plain indirect store there.
   * The banked cores take the map path below (an FSR0 core walks its
   * runtime map; a CLASSIC 14-bit core walks the BAKED copy of the heap's
   * chunk map with the base riding a per-formal cell). */
  if (pfile_pointer_width_get(pf) >= 4) {
    return jal_string_arg_payload_ptr(pf, str, len_out);
  }
  off = jal_string_handle_index_get(pf, str, _STRING_FIELD_OFFSET);
  if (!off) {
    return VALUE_NONE;
  }
  payload = jal_string_add_const(pf, off, jal_string_header_size_get(pf));
  value_release(off);
  if (!payload) {
    return VALUE_NONE;
  }
  /* the staging global is always a 2-byte word: the map's base word is two
   * bytes and the call-site fill copies both (an index-sized global would
   * make that copy read adjacent RAM on a small heap) */
  wdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
      VARIABLE_DEF_FLAG_NONE, 2);
  var = VARIABLE_NONE;
  sprintf(name, "_string_argbase%u", base_no);
  base_no++;
  if (!wdef
      || (RESULT_OK != pfile_variable_alloc(pf,
            PFILE_VARIABLE_ALLOC_GLOBAL, name, wdef, VARIABLE_NONE, &var))
      || (VARIABLE_NONE == var)) {
    if (wdef) {
      variable_def_free(wdef);
    }
    value_release(payload);
    return VALUE_NONE;
  }
  bval = value_alloc(var);
  /* the only READER of this cell is the call-site map fill, emitted as raw
   * instructions the p-code optimizer never sees -- without a use count
   * the store looks dead, the cell goes unplaced and the fill reads
   * address 0 (found on the first 16F1825 probe) */
  variable_use_ct_bump(var, CTR_BUMP_INCR);
  variable_release(var);
  if (!bval) {
    value_release(payload);
    return VALUE_NONE;
  }
  pfile_cmd_op_add(pf, OPERATOR_ASSIGN, &bval, payload, VALUE_NONE);
  value_release(payload);
  heap = jal_string_named_value_get(pf, _STRING_HEAP_NAME);
  if (!heap) {
    value_release(bval);
    return VALUE_NONE;
  }
  pic_var_strview_site_record(heap, var);
  if (len_out) {
    *len_out = jal_string_length_value_get(pf, str);
  }
  return heap;
}

value_t jal_string_subscript_read_emit(pfile_t *pf, value_t elem)
{
  value_t base;
  value_t idx;
  value_t off;
  value_t byte;

  if (jal_string_fixed_index_p(elem)) {
    return jal_string_12bit_fixed_index_read_emit(pf, elem);
  }
  if (!jal_string_runtime_ensure(pf)
      || !jal_string_subscript_split(pf, elem, &base, &idx)) {
    return VALUE_NONE;
  }
  off = jal_string_handle_index_get(pf, base, _STRING_FIELD_OFFSET);
  byte = jal_string_heap_payload_byte_get(pf, off, idx);
  value_release(off);
  value_release(idx);
  value_release(base);
  return byte;
}

/* the grow helpers below are defined later in this file; the element store is
 * their only forward user */
static void jal_string_copy_heap_at_emit(pfile_t *pf, value_t dst,
    value_t src_off, value_t len, value_t dst_start);
static void jal_string_free_old_block_emit(pfile_t *pf, value_t old_off,
    value_t old_cap);
static void jal_string_allocate_emit_ex(pfile_t *pf, value_t dst, value_t len,
    label_t fail_lbl, label_t have_storage_lbl, boolean_t free_old,
    value_t *old_off_keep, value_t *old_cap_keep);

/*
 * str[i] = c on a heap string -- direct `s[i]` or through a string pointer:
 *   i <  COUNT(s)   store in place; COUNT unchanged
 *   i == COUNT(s)   APPEND: grow the block by one and store the character
 *   i >  COUNT(s)   refused: COUNT unchanged, `_string_error = range`
 * The append is the same grow the `&` operator uses (allocate the new block
 * while the old one is still live, copy, free), so its peak heap use is
 * old + new; an allocation failure leaves the string untouched and reports
 * `_string_error_heap_full`.  No gap is ever filled: only the end grows.
 */
boolean_t jal_string_subscript_write_emit(pfile_t *pf, value_t dst,
    value_t src)
{
  value_t   base;
  value_t   idx;
  value_t   off;
  value_t   ofs;
  value_t   hdr;
  value_t   len;
  value_t   cap;
  value_t   one;
  value_t   need;
  value_t   need2;
  value_t   max_cap;
  value_t   zero;
  value_t   old_off;
  value_t   old_cap;
  value_t   tried;
  value_t   cpt_res;
  label_t   fast_lbl;
  label_t   append_lbl;
  label_t   grow_lbl;
  label_t   retry_lbl;
  label_t   have_lbl;
  label_t   alloc_fail_lbl;
  label_t   heap_full_lbl;
  label_t   done_lbl;

  if (getenv("JALV2_DBG_OL") && jal_string_subscript_value_is(dst)) {
    pfile_proc_t *dbg_proc = pfile_proc_active_get(pf);

    fprintf(stderr, "OL inline_string_store proc=%s\n",
        (dbg_proc && pfile_proc_tag_get(dbg_proc))
          ? pfile_proc_tag_get(dbg_proc) : "?");
  }
  if (!src || !jal_string_subscript_value_is(dst)
      || value_is_bit(src)
      || (value_is_string(src) && !value_is_const(src))) {
    return BOOLEAN_FALSE;
  }
  if (jal_string_fixed_index_p(dst)) {
    return jal_string_12bit_fixed_index_write_emit(pf, dst, src);
  }
  jal_string_note_realloc_dst(pf, dst);
  if (!jal_string_runtime_ensure(pf)
      || !jal_string_subscript_split(pf, dst, &base, &idx)) {
    return BOOLEAN_FALSE;
  }
  if (1 != value_byte_sz_get(src)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "string element assignment requires a byte value");
  } else {
    jal_string_error_clear_emit(pf);
    len  = jal_string_handle_index_get(pf, base, _STRING_FIELD_LENGTH);
    cap  = jal_string_handle_index_get(pf, base, _STRING_FIELD_CAP);
    one  = jal_string_const_get(pf, 1);
    fast_lbl = pfile_label_alloc(pf, 0);
    append_lbl = pfile_label_alloc(pf, 0);
    grow_lbl = pfile_label_alloc(pf, 0);
    retry_lbl = pfile_label_alloc(pf, 0);
    have_lbl = pfile_label_alloc(pf, 0);
    alloc_fail_lbl = pfile_label_alloc(pf, 0);
    heap_full_lbl = pfile_label_alloc(pf, 0);
    done_lbl = pfile_label_alloc(pf, 0);
    tried = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1);
    if (VALUE_NONE == tried) {
      pfile_log_syserr(pf, ENOMEM);
      tried = VALUE_NONE;
    } else {
      jal_string_assign_value(pf, tried, jal_string_const_get(pf, 0));
    }

    off = jal_string_handle_index_get(pf, base, _STRING_FIELD_OFFSET);
    hdr = jal_string_add_const(pf, off, jal_string_header_size_get(pf));
    value_release(off);
    ofs = jal_string_binary_emit(pf, OPERATOR_ADD, hdr, idx);
    value_release(hdr);

    jal_string_branch_if_value_cmp(pf, OPERATOR_LT, idx, len,
        CMD_BRANCHCOND_TRUE, fast_lbl);
    jal_string_branch_if_value_cmp(pf, OPERATOR_EQ, idx, len,
        CMD_BRANCHCOND_TRUE, append_lbl);
    /* past the end (but not at it): refused, the text is unchanged */
    jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
        _STRING_ERROR_RANGE);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        done_lbl, VALUE_NONE, VALUE_NONE, 0);

    pfile_cmd_label_add(pf, fast_lbl);
    jal_string_heap_index_set(pf, ofs, src);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        done_lbl, VALUE_NONE, VALUE_NONE, 0);
    value_release(ofs);

    /* append: one more byte at the end (COUNT(s) itself) */
    pfile_cmd_label_add(pf, append_lbl);
    need = jal_string_binary_emit(pf, OPERATOR_ADD, len, one);
    /* G3 heap fix: the handle's CAPACITY is the spare room the old exact-size
     * realloc threw away.  While len < cap the byte fits in place (no
     * allocation, no copy, no free), and a growth request is GEOMETRIC so
     * the next appends land in the spare capacity instead of fragmenting
     * the heap by one byte per append (the append stalled at len 64 on a
     * 200-byte chunked heap: a 65-byte payload needs a 68-byte block and
     * both free runs were one byte short). */
    jal_string_branch_if_value_cmp(pf, OPERATOR_LT, len, cap,
        CMD_BRANCHCOND_TRUE, grow_lbl);
    need2 = jal_string_binary_emit(pf, OPERATOR_ADD, need, cap);
    max_cap = VALUE_NONE;
    {
      value_t heap_sz_val;

      heap_sz_val = pfile_value_find(pf, PFILE_LOG_NONE, "_string_heap_size");
      if (heap_sz_val) {
        variable_const_t heap_sz;
        variable_const_t max_payload;

        heap_sz = value_const_get(heap_sz_val);
        value_release(heap_sz_val);
        max_payload = (heap_sz > jal_string_header_size_get(pf))
          ? (variable_const_t) (heap_sz - jal_string_header_size_get(pf))
          : 0;
        if (max_payload > 0) {
          max_cap = jal_string_const_get(pf, max_payload);
          /* clamp the geometric request to what a fresh heap can hold */
          if (max_cap) {
            label_t clamp_lbl;
            label_t after_lbl;

            clamp_lbl = pfile_label_alloc(pf, 0);
            after_lbl = pfile_label_alloc(pf, 0);
            jal_string_branch_if_value_cmp(pf, OPERATOR_GT, need2, max_cap,
                CMD_BRANCHCOND_TRUE, clamp_lbl);
            pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO,
                CMD_BRANCHCOND_NONE, after_lbl, VALUE_NONE, VALUE_NONE, 0);
            pfile_cmd_label_add(pf, clamp_lbl);
            jal_string_assign_value(pf, need2, max_cap);
            pfile_cmd_label_add(pf, after_lbl);
            label_release(after_lbl);
            label_release(clamp_lbl);
          }
        }
      }
    }
    pfile_cmd_label_add(pf, retry_lbl);
    zero = jal_string_const_get(pf, 0);
    old_off = VALUE_NONE;
    old_cap = VALUE_NONE;
    jal_string_allocate_emit_ex(pf, base, need2, alloc_fail_lbl, have_lbl,
        BOOLEAN_FALSE, &old_off, &old_cap);
    pfile_cmd_label_add(pf, have_lbl);
    jal_string_handle_index_set(pf, base, _STRING_FIELD_LENGTH, need);
    jal_string_copy_heap_at_emit(pf, base, old_off, len, zero);
    jal_string_free_old_block_emit(pf, old_off, old_cap);
    value_release(old_cap);
    value_release(old_off);
    value_release(zero);
    /* the block may have moved: re-read the handle's offset */
    off = jal_string_handle_index_get(pf, base, _STRING_FIELD_OFFSET);
    hdr = jal_string_add_const(pf, off, jal_string_header_size_get(pf));
    value_release(off);
    ofs = jal_string_binary_emit(pf, OPERATOR_ADD, hdr, idx);
    value_release(hdr);
    jal_string_heap_index_set(pf, ofs, src);
    value_release(ofs);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        done_lbl, VALUE_NONE, VALUE_NONE, 0);

    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        done_lbl, VALUE_NONE, VALUE_NONE, 0);

    /* spare capacity: append in place */
    pfile_cmd_label_add(pf, grow_lbl);
    off = jal_string_handle_index_get(pf, base, _STRING_FIELD_OFFSET);
    hdr = jal_string_add_const(pf, off, jal_string_header_size_get(pf));
    value_release(off);
    ofs = jal_string_binary_emit(pf, OPERATOR_ADD, hdr, idx);
    value_release(hdr);
    jal_string_heap_index_set(pf, ofs, src);
    value_release(ofs);
    jal_string_handle_index_set(pf, base, _STRING_FIELD_LENGTH, need);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        done_lbl, VALUE_NONE, VALUE_NONE, 0);

    pfile_cmd_label_add(pf, alloc_fail_lbl);
    /* G3 heap fix: the first allocation failure compacts the heap ONCE and
     * retries.  The compact MUST happen here, at the append site, not inside
     * the allocator: compaction moves the append's live old block, and the
     * allocator's old-offset capture would otherwise be stale (the retry
     * re-reads the handle).  The compact is the outlined library call, so
     * the body is not duplicated per append site. */
    if (VALUE_NONE != tried) {
      jal_string_branch_if_const_cmp(pf, OPERATOR_NE, tried, 0,
          CMD_BRANCHCOND_TRUE, heap_full_lbl);
      jal_string_bool_assign(pf, tried, BOOLEAN_TRUE);
      cpt_res = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1U);
      if (VALUE_NONE != cpt_res) {
        cmd_t nopc;

        /* the compact is DEFERRED: at parse time the library's
         * string_heap_compact procedure is not visible yet.  Expansion picks
         * the outlined CALL when the procedure exists, else inlines. */
        nopc = cmd_alloc(CMD_TYPE_NOP, 0U);
        if (CMD_NONE == nopc) {
          pfile_log_syserr(pf, ENOMEM);
          pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO,
              CMD_BRANCHCOND_NONE, heap_full_lbl, VALUE_NONE, VALUE_NONE, 0);
        } else {
          pfile_cmd_add(pf, nopc);
          pfile_str_heap_defer_add_handle(pf, nopc, cpt_res, base,
              BOOLEAN_TRUE);
          jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, cpt_res, 0,
              CMD_BRANCHCOND_TRUE, heap_full_lbl);
          pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO,
              CMD_BRANCHCOND_NONE, retry_lbl, VALUE_NONE, VALUE_NONE, 0);
        }
      } else {
        pfile_log_syserr(pf, ENOMEM);
        pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO,
            CMD_BRANCHCOND_NONE, heap_full_lbl, VALUE_NONE, VALUE_NONE, 0);
      }
    } else {
      pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
          heap_full_lbl, VALUE_NONE, VALUE_NONE, 0);
    }

    pfile_cmd_label_add(pf, heap_full_lbl);
    jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
        _STRING_ERROR_HEAP_FULL);

    pfile_cmd_label_add(pf, done_lbl);
    label_release(done_lbl);
    label_release(alloc_fail_lbl);
    label_release(heap_full_lbl);
    label_release(retry_lbl);
    label_release(grow_lbl);
    label_release(have_lbl);
    label_release(append_lbl);
    label_release(fast_lbl);
    if (VALUE_NONE != max_cap) {
      value_release(max_cap);
    }
    if (VALUE_NONE != tried) {
      value_release(tried);
    }
    value_release(need2);
    value_release(cap);
    value_release(one);
    value_release(need);
    value_release(len);
  }
  value_release(idx);
  value_release(base);
  return BOOLEAN_TRUE;
}

static void jal_string_copy_heap_at_emit(pfile_t *pf, value_t dst,
    value_t src_off, value_t len, value_t dst_start)
{
  label_t loop_lbl;
  label_t done_lbl;
  value_t idx;
  value_t dst_off;
  value_t dst_payload;
  value_t src_byte;
  value_t dst_byte;
  value_t one;
  value_t zero;

  loop_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);
  idx = jal_string_temp_index_get(pf);
  one = jal_string_const_get(pf, 1);
  zero = jal_string_const_get(pf, 0);
  dst_off = jal_string_handle_index_get(pf, dst, _STRING_FIELD_OFFSET);
  src_byte = VALUE_NONE;
  dst_byte = VALUE_NONE;
  dst_payload = VALUE_NONE;

  jal_string_assign_value(pf, idx, zero);
  pfile_cmd_label_add(pf, loop_lbl);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, idx, len,
      CMD_BRANCHCOND_TRUE, done_lbl);

  dst_payload = jal_string_add_const(pf, dst_off,
      jal_string_header_size_get(pf));
  {
    value_t tmp;
    value_t dst_idx;

    dst_idx = jal_string_binary_emit(pf, OPERATOR_ADD, dst_start, idx);
    tmp = jal_string_binary_emit(pf, OPERATOR_ADD, dst_payload, dst_idx);
    value_release(dst_idx);
    value_release(dst_payload);
    dst_payload = tmp;
  }
  dst_byte = jal_string_heap_elem_get(pf, dst_payload);
  src_byte = jal_string_heap_payload_byte_get(pf, src_off, idx);
  jal_string_assign_value(pf, dst_byte, src_byte);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &idx, idx, one);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      loop_lbl, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, done_lbl);

  value_release(dst_byte);
  value_release(src_byte);
  value_release(dst_payload);
  value_release(dst_off);
  value_release(zero);
  value_release(one);
  value_release(idx);
  label_release(done_lbl);
  label_release(loop_lbl);
}

static void jal_string_copy_emit(pfile_t *pf, value_t dst, value_t src,
    value_t len)
{
  value_t zero;

  zero = jal_string_const_get(pf, 0);
  jal_string_copy_at_emit(pf, dst, src, len, zero);
  value_release(zero);
}

static void jal_string_copy_to_array_emit(pfile_t *pf, value_t dst,
    value_t src, value_t len)
{
  label_t loop_lbl;
  label_t done_lbl;
  value_t idx;
  value_t src_byte;
  value_t dst_byte;
  value_t one;
  value_t zero;

  loop_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);
  idx = jal_string_temp_index_get(pf);
  one = jal_string_const_get(pf, 1);
  zero = jal_string_const_get(pf, 0);
  src_byte = VALUE_NONE;
  dst_byte = VALUE_NONE;

  jal_string_assign_value(pf, idx, zero);
  pfile_cmd_label_add(pf, loop_lbl);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, idx, len,
      CMD_BRANCHCOND_TRUE, done_lbl);
  dst_byte = jal_string_array_elem_get(pf, dst, idx);
  src_byte = jal_string_source_byte_get(pf, src, idx);
  jal_string_assign_value(pf, dst_byte, src_byte);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &idx, idx, one);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      loop_lbl, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, done_lbl);

  value_release(dst_byte);
  value_release(src_byte);
  value_release(zero);
  value_release(one);
  value_release(idx);
  label_release(done_lbl);
  label_release(loop_lbl);
}

static void jal_string_assign_min_emit(pfile_t *pf, value_t dst,
    value_t candidate)
{
  label_t done_lbl;

  done_lbl = pfile_label_alloc(pf, 0);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, candidate, dst,
      CMD_BRANCHCOND_TRUE, done_lbl);
  jal_string_assign_value(pf, dst, candidate);
  pfile_cmd_label_add(pf, done_lbl);
  label_release(done_lbl);
}

static void jal_string_free_old_block_emit(pfile_t *pf, value_t old_off,
    value_t old_cap)
{
  label_t done_lbl;
  label_t find_lbl;
  label_t insert_lbl;
  label_t insert_head_lbl;
  label_t inserted_lbl;
  label_t no_next_merge_lbl;
  label_t no_prev_merge_lbl;
  value_t free_head;
  value_t old_cap_ofs;
  value_t old_len_ofs;
  value_t old_end;
  value_t old_next;
  value_t prev;
  value_t prev_cap;
  value_t prev_cap_ofs;
  value_t prev_end;
  value_t cur;
  value_t cur_next;
  value_t cur_cap;
  value_t cur_cap_ofs;
  value_t free_none;
  value_t zero;
  value_t tmp;

  done_lbl = pfile_label_alloc(pf, 0);
  find_lbl = pfile_label_alloc(pf, 0);
  insert_lbl = pfile_label_alloc(pf, 0);
  insert_head_lbl = pfile_label_alloc(pf, 0);
  inserted_lbl = pfile_label_alloc(pf, 0);
  no_next_merge_lbl = pfile_label_alloc(pf, 0);
  no_prev_merge_lbl = pfile_label_alloc(pf, 0);
  jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, old_cap, 0,
      CMD_BRANCHCOND_TRUE, done_lbl);

  free_head = jal_string_named_value_get(pf, _STRING_FREE_HEAD_NAME);
  prev = jal_string_temp_index_get(pf);
  cur = jal_string_temp_index_get(pf);
  cur_next = jal_string_temp_index_get(pf);
  cur_cap = jal_string_temp_index_get(pf);
  prev_cap = jal_string_temp_index_get(pf);
  old_next = jal_string_temp_index_get(pf);
  old_end = jal_string_temp_index_get(pf);
  prev_end = jal_string_temp_index_get(pf);
  free_none = jal_string_index_const_get(pf,
      jal_string_index_max(jal_string_current_index_size_get(pf)));
  zero = jal_string_const_get(pf, 0);

  jal_string_assign_value(pf, prev, free_none);
  jal_string_assign_value(pf, cur, free_head);

  pfile_cmd_label_add(pf, find_lbl);
  jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, cur,
      jal_string_index_max(jal_string_current_index_size_get(pf)),
      CMD_BRANCHCOND_TRUE, insert_lbl);
  jal_string_branch_if_value_cmp(pf, OPERATOR_LT, old_off, cur,
      CMD_BRANCHCOND_TRUE, insert_lbl);
  tmp = jal_string_heap_index_get(pf, cur);
  jal_string_assign_value(pf, cur_next, tmp);
  value_release(tmp);
  jal_string_assign_value(pf, prev, cur);
  jal_string_assign_value(pf, cur, cur_next);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      find_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, insert_lbl);
  old_cap_ofs = jal_string_add_const(pf, old_off,
      jal_string_current_index_size_get(pf));
  old_len_ofs = jal_string_add_const(pf, old_off,
      2 * jal_string_current_index_size_get(pf));
  jal_string_heap_index_set(pf, old_cap_ofs, old_cap);
  jal_string_heap_index_set(pf, old_len_ofs, zero);
  jal_string_heap_index_set(pf, old_off, cur);
  jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, prev,
      jal_string_index_max(jal_string_current_index_size_get(pf)),
      CMD_BRANCHCOND_TRUE, insert_head_lbl);
  jal_string_heap_index_set(pf, prev, old_off);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      inserted_lbl, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, insert_head_lbl);
  jal_string_assign_value(pf, free_head, old_off);

  pfile_cmd_label_add(pf, inserted_lbl);
  jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, cur,
      jal_string_index_max(jal_string_current_index_size_get(pf)),
      CMD_BRANCHCOND_TRUE, no_next_merge_lbl);
  cur_cap_ofs = jal_string_add_const(pf, cur,
      jal_string_current_index_size_get(pf));
  tmp = jal_string_heap_index_get(pf, cur_cap_ofs);
  jal_string_assign_value(pf, cur_cap, tmp);
  value_release(tmp);
  tmp = jal_string_add_const(pf, old_off, jal_string_header_size_get(pf));
  jal_string_assign_value(pf, old_end, tmp);
  value_release(tmp);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &old_end, old_end, old_cap);
  jal_string_branch_if_value_cmp(pf, OPERATOR_NE, old_end, cur,
      CMD_BRANCHCOND_TRUE, no_next_merge_lbl);
  tmp = jal_string_heap_index_get(pf, cur);
  jal_string_assign_value(pf, cur_next, tmp);
  value_release(tmp);
  tmp = jal_string_add_const(pf, old_cap, jal_string_header_size_get(pf));
  jal_string_assign_value(pf, old_cap, tmp);
  value_release(tmp);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &old_cap, old_cap, cur_cap);
  jal_string_heap_index_set(pf, old_off, cur_next);
  jal_string_heap_index_set(pf, old_cap_ofs, old_cap);
  value_release(cur_cap_ofs);

  pfile_cmd_label_add(pf, no_next_merge_lbl);
  jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, prev,
      jal_string_index_max(jal_string_current_index_size_get(pf)),
      CMD_BRANCHCOND_TRUE, no_prev_merge_lbl);
  prev_cap_ofs = jal_string_add_const(pf, prev,
      jal_string_current_index_size_get(pf));
  tmp = jal_string_heap_index_get(pf, prev_cap_ofs);
  jal_string_assign_value(pf, prev_cap, tmp);
  value_release(tmp);
  tmp = jal_string_add_const(pf, prev, jal_string_header_size_get(pf));
  jal_string_assign_value(pf, prev_end, tmp);
  value_release(tmp);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &prev_end, prev_end, prev_cap);
  jal_string_branch_if_value_cmp(pf, OPERATOR_NE, prev_end, old_off,
      CMD_BRANCHCOND_TRUE, no_prev_merge_lbl);
  tmp = jal_string_heap_index_get(pf, old_off);
  jal_string_assign_value(pf, old_next, tmp);
  value_release(tmp);
  tmp = jal_string_add_const(pf, prev_cap, jal_string_header_size_get(pf));
  jal_string_assign_value(pf, prev_cap, tmp);
  value_release(tmp);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &prev_cap, prev_cap, old_cap);
  jal_string_heap_index_set(pf, prev, old_next);
  jal_string_heap_index_set(pf, prev_cap_ofs, prev_cap);
  value_release(prev_cap_ofs);

  pfile_cmd_label_add(pf, no_prev_merge_lbl);

  value_release(zero);
  value_release(free_none);
  value_release(prev_end);
  value_release(old_end);
  value_release(old_next);
  value_release(prev_cap);
  value_release(cur_cap);
  value_release(cur_next);
  value_release(cur);
  value_release(prev);
  value_release(old_len_ofs);
  value_release(old_cap_ofs);
  value_release(free_head);
  pfile_cmd_label_add(pf, done_lbl);
  label_release(no_prev_merge_lbl);
  label_release(no_next_merge_lbl);
  label_release(inserted_lbl);
  label_release(insert_head_lbl);
  label_release(insert_lbl);
  label_release(find_lbl);
  label_release(done_lbl);
}

static void jal_string_clear_emit(pfile_t *pf, value_t dst)
{
  value_t old_off;
  value_t old_cap;
  value_t old_off_lval;
  value_t old_cap_lval;
  value_t zero;

  old_off = jal_string_temp_index_get(pf);
  old_cap = jal_string_temp_index_get(pf);
  old_off_lval = jal_string_handle_index_get(pf, dst,
      _STRING_FIELD_OFFSET);
  old_cap_lval = jal_string_handle_index_get(pf, dst,
      _STRING_FIELD_CAP);
  zero = jal_string_const_get(pf, 0);

  jal_string_assign_value(pf, old_off, old_off_lval);
  jal_string_assign_value(pf, old_cap, old_cap_lval);
  jal_string_free_old_block_emit(pf, old_off, old_cap);
  jal_string_handle_index_set(pf, dst, _STRING_FIELD_OFFSET, zero);
  jal_string_handle_index_set(pf, dst, _STRING_FIELD_LENGTH, zero);
  jal_string_handle_index_set(pf, dst, _STRING_FIELD_CAP, zero);

  value_release(zero);
  value_release(old_cap_lval);
  value_release(old_off_lval);
  value_release(old_cap);
  value_release(old_off);
}

/*
 * NAME
 *   jal_string_heap_fit_check
 *
 * DESCRIPTION
 *   A compile-time-constant request that cannot fit even in a FRESH heap
 *   (header + payload > _string_heap_size) can never succeed: compaction
 *   and retry only reclaim, they cannot grow the heap.  Diagnose it instead
 *   of leaving it to the runtime `_string_error` path (the string stays
 *   silently empty).  Runtime-length requests keep the runtime contract
 *   (check `_string_error` after the assign).
 *
 * PARAMETERS
 *   pf : pfile handle
 *   n  : requested payload bytes (known at compile time)
 *
 * NOTES
 *   Shared with the ROM (A) literal-call lowering, which never reaches the
 *   allocator at the call site (the shared body sees a runtime length).
 */
static void jal_string_heap_fit_check(pfile_t *pf, variable_const_t n)
{
  value_t          heap_sz_val;
  variable_const_t heap_sz;

  heap_sz_val = pfile_value_find(pf, PFILE_LOG_NONE, "_string_heap_size");
  if (!heap_sz_val) {
    return;
  }
  heap_sz = value_const_get(heap_sz_val);
  value_release(heap_sz_val);
  if ((variable_const_t) jal_string_header_size_get(pf) + n > heap_sz) {
    pfile_log(pf, PFILE_LOG_ERR,
        "string needs %lu heap bytes (%lu header + %lu payload)"
        " but _string_heap_size is %lu",
        (unsigned long) (jal_string_header_size_get(pf) + n),
        (unsigned long) jal_string_header_size_get(pf),
        (unsigned long) n,
        (unsigned long) heap_sz);
  }
}

static void jal_string_allocate_emit_ex(pfile_t *pf, value_t dst, value_t len,
    label_t fail_lbl, label_t have_storage_lbl, boolean_t free_old,
    value_t *old_off_keep, value_t *old_cap_keep)
{
  label_t loop_lbl;
  label_t best_loop_lbl;
  label_t take_best_lbl;
  label_t skip_best_lbl;
  label_t after_best_walk_lbl;
  label_t found_lbl;
  label_t no_split_lbl;
  label_t unlink_lbl;
  label_t scan_fail_lbl;
  label_t compact_fail_lbl;
  value_t free_head;
  value_t prev;
  value_t cur;
  value_t old_next;
  value_t free_cap;
  value_t leftover;
  value_t replacement;
  value_t alloc_cap;
  value_t cur_next_ofs;
  value_t cur_cap_ofs;
  value_t cur_cap_slot;
  value_t old_off;
  value_t old_off_lval;
  value_t old_cap;
  value_t old_cap_lval;
  value_t dst_off;
  value_t dst_cap;
  value_t split_ofs;
  value_t split_next;
  value_t split_cap;
  value_t split_len;
  value_t tmp;
  value_t zero;
  value_t free_nonev;
  variable_const_t idx_max;
  boolean_t best_fit;
  boolean_t use_retry;
  value_t tried;
  value_t best_prev;
  value_t best_cur;
  value_t best_cap;
  value_t cpt_res;

  tried = VALUE_NONE;
  best_prev = VALUE_NONE;
  best_cur = VALUE_NONE;
  best_cap = VALUE_NONE;
  cpt_res = VALUE_NONE;
  best_fit = (0U != pf->jal_str_heap_alloc_policy);
  use_retry = (0U != pf->jal_str_heap_alloc_retry);

  if (value_is_const(len)) {
    jal_string_heap_fit_check(pf, value_const_get(len));
  }

  idx_max = jal_string_index_max(jal_string_current_index_size_get(pf));

  loop_lbl = pfile_label_alloc(pf, 0);
  best_loop_lbl = pfile_label_alloc(pf, 0);
  take_best_lbl = pfile_label_alloc(pf, 0);
  skip_best_lbl = pfile_label_alloc(pf, 0);
  after_best_walk_lbl = pfile_label_alloc(pf, 0);
  found_lbl = pfile_label_alloc(pf, 0);
  no_split_lbl = pfile_label_alloc(pf, 0);
  unlink_lbl = pfile_label_alloc(pf, 0);
  scan_fail_lbl = pfile_label_alloc(pf, 0);
  compact_fail_lbl = pfile_label_alloc(pf, 0);
  free_head = jal_string_named_value_get(pf, _STRING_FREE_HEAD_NAME);
  prev = jal_string_temp_index_get(pf);
  cur = jal_string_temp_index_get(pf);
  old_next = jal_string_temp_index_get(pf);
  free_cap = jal_string_temp_index_get(pf);
  leftover = jal_string_temp_index_get(pf);
  replacement = jal_string_temp_index_get(pf);
  alloc_cap = jal_string_temp_index_get(pf);
  zero = jal_string_const_get(pf, 0);

  old_off = jal_string_temp_index_get(pf);
  old_cap = jal_string_temp_index_get(pf);
  old_off_lval = jal_string_handle_index_get(pf, dst,
      _STRING_FIELD_OFFSET);
  old_cap_lval = jal_string_handle_index_get(pf, dst,
      _STRING_FIELD_CAP);
  jal_string_assign_value(pf, old_off, old_off_lval);
  jal_string_assign_value(pf, old_cap, old_cap_lval);
  value_release(old_cap_lval);
  value_release(old_off_lval);

  free_nonev = jal_string_index_const_get(pf, idx_max);
  jal_string_assign_value(pf, prev, free_nonev);
  jal_string_assign_value(pf, cur, free_head);
  if (use_retry) {
    tried = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1);
    if (VALUE_NONE != tried) {
      jal_string_assign_value(pf, tried, zero);
    }
  }
  if (best_fit) {
    best_prev = jal_string_temp_index_get(pf);
    best_cur = jal_string_temp_index_get(pf);
    best_cap = jal_string_temp_index_get(pf);
    jal_string_assign_value(pf, best_prev, free_nonev);
    jal_string_assign_value(pf, best_cur, free_nonev);
    pfile_cmd_label_add(pf, best_loop_lbl);
    jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, cur, idx_max,
        CMD_BRANCHCOND_TRUE, after_best_walk_lbl);
    cur_cap_ofs = jal_string_add_const(pf, cur,
        jal_string_current_index_size_get(pf));
    cur_cap_slot = jal_string_heap_index_get(pf, cur_cap_ofs);
    jal_string_assign_value(pf, free_cap, cur_cap_slot);
    jal_string_branch_if_value_cmp(pf, OPERATOR_LT, free_cap, len,
        CMD_BRANCHCOND_TRUE, skip_best_lbl);
    jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, best_cur, idx_max,
        CMD_BRANCHCOND_TRUE, take_best_lbl);
    jal_string_branch_if_value_cmp(pf, OPERATOR_LT, free_cap, best_cap,
        CMD_BRANCHCOND_TRUE, take_best_lbl);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        skip_best_lbl, VALUE_NONE, VALUE_NONE, 0);
    pfile_cmd_label_add(pf, take_best_lbl);
    jal_string_assign_value(pf, best_prev, prev);
    jal_string_assign_value(pf, best_cur, cur);
    jal_string_assign_value(pf, best_cap, free_cap);
    pfile_cmd_label_add(pf, skip_best_lbl);
    cur_next_ofs = jal_string_heap_index_get(pf, cur);
    jal_string_assign_value(pf, prev, cur);
    jal_string_assign_value(pf, cur, cur_next_ofs);
    value_release(cur_next_ofs);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        best_loop_lbl, VALUE_NONE, VALUE_NONE, 0);
    pfile_cmd_label_add(pf, after_best_walk_lbl);
    jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, best_cur, idx_max,
        CMD_BRANCHCOND_TRUE, scan_fail_lbl);
    jal_string_assign_value(pf, prev, best_prev);
    jal_string_assign_value(pf, cur, best_cur);
    jal_string_assign_value(pf, free_cap, best_cap);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        found_lbl, VALUE_NONE, VALUE_NONE, 0);
  } else {
    pfile_cmd_label_add(pf, loop_lbl);
    jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, cur, idx_max,
        CMD_BRANCHCOND_TRUE, scan_fail_lbl);
    cur_cap_ofs = jal_string_add_const(pf, cur,
        jal_string_current_index_size_get(pf));
    cur_cap_slot = jal_string_heap_index_get(pf, cur_cap_ofs);
    jal_string_assign_value(pf, free_cap, cur_cap_slot);
    jal_string_branch_if_value_cmp(pf, OPERATOR_GE, free_cap, len,
        CMD_BRANCHCOND_TRUE, found_lbl);
    cur_next_ofs = jal_string_heap_index_get(pf, cur);
    jal_string_assign_value(pf, prev, cur);
    jal_string_assign_value(pf, cur, cur_next_ofs);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        loop_lbl, VALUE_NONE, VALUE_NONE, 0);
  }

  pfile_cmd_label_add(pf, scan_fail_lbl);
  if (use_retry && (VALUE_NONE != tried)) {
    jal_string_branch_if_const_cmp(pf, OPERATOR_NE, tried, 0,
        CMD_BRANCHCOND_TRUE, fail_lbl);
    jal_string_bool_assign(pf, tried, BOOLEAN_TRUE);
    cpt_res = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1U);
    if (VALUE_NONE == cpt_res) {
      pfile_log_syserr(pf, ENOMEM);
      pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
          fail_lbl, VALUE_NONE, VALUE_NONE, 0);
    } else {
      jal_string_heap_compact_fill_bld(pf, cpt_res);
      jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, cpt_res, 0,
          CMD_BRANCHCOND_TRUE, compact_fail_lbl);
      value_release(cpt_res);
      cpt_res = VALUE_NONE;
      jal_string_assign_value(pf, prev, free_nonev);
      jal_string_assign_value(pf, cur, free_head);
      if (best_fit) {
        jal_string_assign_value(pf, best_prev, free_nonev);
        jal_string_assign_value(pf, best_cur, free_nonev);
        pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
            best_loop_lbl, VALUE_NONE, VALUE_NONE, 0);
      } else {
        pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
            loop_lbl, VALUE_NONE, VALUE_NONE, 0);
      }
      pfile_cmd_label_add(pf, compact_fail_lbl);
      value_release(cpt_res);
      pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
          fail_lbl, VALUE_NONE, VALUE_NONE, 0);
    }
  } else {
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        fail_lbl, VALUE_NONE, VALUE_NONE, 0);
  }

  pfile_cmd_label_add(pf, found_lbl);
  cur_next_ofs = jal_string_heap_index_get(pf, cur);
  jal_string_assign_value(pf, old_next, cur_next_ofs);
  tmp = jal_string_binary_emit(pf, OPERATOR_SUB, free_cap, len);
  jal_string_assign_value(pf, leftover, tmp);
  value_release(tmp);
  jal_string_branch_if_const_cmp(pf, OPERATOR_LT, leftover,
      jal_string_header_size_get(pf) + 1,
      CMD_BRANCHCOND_TRUE, no_split_lbl);

  split_ofs = jal_string_add_const(pf, cur, jal_string_header_size_get(pf));
  tmp = jal_string_binary_emit(pf, OPERATOR_ADD, split_ofs, len);
  value_release(split_ofs);
  split_ofs = tmp;
  split_next = jal_string_heap_elem_get(pf, split_ofs);
  tmp = jal_string_add_const(pf, split_ofs,
      jal_string_current_index_size_get(pf));
  split_cap = tmp;
  tmp = jal_string_add_const(pf, split_ofs,
      2 * jal_string_current_index_size_get(pf));
  split_len = tmp;
  jal_string_heap_index_set(pf, split_ofs, old_next);
  {
    value_t header_sz;

    header_sz = jal_string_index_const_get(pf, jal_string_header_size_get(pf));
    tmp = jal_string_binary_emit(pf, OPERATOR_SUB, leftover, header_sz);
    value_release(header_sz);
    jal_string_heap_index_set(pf, split_cap, tmp);
    value_release(tmp);
  }
  jal_string_heap_index_set(pf, split_len, zero);
  jal_string_assign_value(pf, replacement, split_ofs);
  jal_string_assign_value(pf, alloc_cap, len);
  value_release(split_len);
  value_release(split_cap);
  value_release(split_next);
  value_release(split_ofs);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      unlink_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, no_split_lbl);
  jal_string_assign_value(pf, replacement, old_next);
  jal_string_assign_value(pf, alloc_cap, free_cap);

  pfile_cmd_label_add(pf, unlink_lbl);
  {
    label_t prev_is_head_lbl;
    label_t after_unlink_lbl;
    value_t prev_next;

    prev_is_head_lbl = pfile_label_alloc(pf, 0);
    after_unlink_lbl = pfile_label_alloc(pf, 0);
    jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, prev,
        jal_string_index_max(jal_string_current_index_size_get(pf)),
        CMD_BRANCHCOND_TRUE, prev_is_head_lbl);
    prev_next = jal_string_heap_index_get(pf, prev);
    jal_string_heap_index_set(pf, prev, replacement);
    value_release(prev_next);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        after_unlink_lbl, VALUE_NONE, VALUE_NONE, 0);
    pfile_cmd_label_add(pf, prev_is_head_lbl);
    jal_string_assign_value(pf, free_head, replacement);
    pfile_cmd_label_add(pf, after_unlink_lbl);
    label_release(after_unlink_lbl);
    label_release(prev_is_head_lbl);
  }

  dst_off = jal_string_handle_field_ofs_get(pf, _STRING_FIELD_OFFSET);
  dst_cap = jal_string_handle_field_ofs_get(pf, _STRING_FIELD_CAP);
  jal_string_handle_index_set(pf, dst, _STRING_FIELD_OFFSET, cur);
  jal_string_handle_index_set(pf, dst, _STRING_FIELD_CAP, alloc_cap);
  if (free_old) {
    jal_string_free_old_block_emit(pf, old_off, old_cap);
  } else {
    if (old_off_keep) {
      value_lock(old_off);
      *old_off_keep = old_off;
    }
    if (old_cap_keep) {
      value_lock(old_cap);
      *old_cap_keep = old_cap;
    }
  }
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      have_storage_lbl, VALUE_NONE, VALUE_NONE, 0);

  value_release(dst_cap);
  value_release(dst_off);
  value_release(old_cap);
  value_release(old_off);
  value_release(zero);
  value_release(cur_cap_slot);
  value_release(cur_cap_ofs);
  value_release(alloc_cap);
  value_release(replacement);
  value_release(leftover);
  value_release(free_cap);
  value_release(old_next);
  value_release(cur);
  value_release(prev);
  value_release(free_head);
  value_release(free_nonev);
  if (VALUE_NONE != tried) {
    value_release(tried);
  }
  if (best_fit) {
    value_release(best_cap);
    value_release(best_cur);
    value_release(best_prev);
  }
  label_release(unlink_lbl);
  label_release(no_split_lbl);
  label_release(found_lbl);
  label_release(compact_fail_lbl);
  label_release(scan_fail_lbl);
  label_release(after_best_walk_lbl);
  label_release(skip_best_lbl);
  label_release(take_best_lbl);
  label_release(best_loop_lbl);
  label_release(loop_lbl);
}

static void jal_string_allocate_emit(pfile_t *pf, value_t dst, value_t len,
    label_t fail_lbl, label_t have_storage_lbl)
{
  jal_string_allocate_emit_ex(pf, dst, len, fail_lbl, have_storage_lbl,
      BOOLEAN_TRUE, 0, 0);
}

/* Text length of a compile-time string source: the index of the first zero
 * byte within its array count.  A literal is tight (count == text length),
 * and a constant is too, but a fixed-capacity variable (`var string*N`) is
 * zero padded, and the padding is not text.  No data (a synthesized value)
 * falls back to the count. */
static variable_ct_t jal_string_const_text_len_get(value_t src)
{
  variable_t      var;
  const unsigned char *data;
  variable_ct_t   ct;
  variable_ct_t   ii;
  size_t          ofs;

  ct  = value_ct_get(src);
  ofs = 0;
  if (value_baseofs_get(src)) {
    if (!value_is_const(value_baseofs_get(src))) {
      return ct;
    }
    ofs = (size_t) value_const_get(value_baseofs_get(src));
  }
  var = value_variable_get(src);
  data = var ? (const unsigned char *) variable_data_get(var) : 0;
  if (!data) {
    return ct;
  }
  data += ofs;
  for (ii = 0; ii < ct; ii++) {
    if (0 == data[ii]) {
      return ii;
    }
  }
  return ct;
}

static value_t jal_string_source_length_snapshot_get(pfile_t *pf, value_t src)
{
  value_t len;
  value_t snap;

  len = jal_string_text_len_emit(pf, src);
  if (!len) {
    return len;
  }
  if (!jal_string_is_dynamic(src) && !jal_string_pointer_is(src)) {
    /* const text count / fixed runtime scan: already a frozen value */
    return len;
  }
  /* dynamic: freeze the handle's length field before a reallocation */
  snap = jal_string_temp_index_get(pf);
  jal_string_assign_value(pf, snap, len);
  value_release(len);
  return snap;
}

/* One byte of a direct fixed string: the constant zero when the position is
 * past the capacity.  The caller owns the returned value. */
static value_t jal_string_12bit_direct_byte_get(pfile_t *pf, value_t src,
    size_t pos)
{
  value_t idx;
  value_t byte;

  if (pos >= (size_t) value_ct_get(src)) {
    return jal_string_const_get(pf, 0);
  }
  idx = jal_string_const_get(pf, (variable_const_t) pos);
  byte = jal_string_array_elem_get(pf, src, idx);
  value_release(idx);
  return byte;
}

/* A byte-sized constant (so compiler-internal byte stores do not trip the
 * user-facing "assignment to smaller type" warning). */
static value_t jal_string_byte_const_get(pfile_t *pf, variable_const_t n)
{
  variable_def_t bdef;

  bdef = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_CONST);
  if (!bdef) {
    pfile_log_syserr(pf, ENOMEM);
    return VALUE_NONE;
  }
  return pfile_constant_get(pf, n, bdef);
}

/* A byte temp for the runtime index dispatch (the result, or a widened bit
 * index). */
static value_t jal_string_byte_temp_get(pfile_t *pf)
{
  variable_def_t bdef;

  bdef = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  if (!bdef) {
    pfile_log_syserr(pf, ENOMEM);
    return VALUE_NONE;
  }
  return pfile_value_temp_get_from_def(pf, bdef);
}

/* A dispatch-position constant sized to the runtime index itself.  Comparing
 * a byte index with a wider constant trips the p-code truncation warning (and
 * is wrong for positions the index cannot represent), so the constant follows
 * the index width. */
static value_t jal_string_fixed_index_const_get(pfile_t *pf,
    variable_sz_t sz, variable_const_t n)
{
  variable_def_t def;

  def = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
      VARIABLE_DEF_FLAG_CONST, sz);
  if (!def) {
    pfile_log_syserr(pf, ENOMEM);
    return VALUE_NONE;
  }
  return pfile_constant_get(pf, n, def);
}

/* 12-bit runtime character read of a direct fixed string.  Every position is
 * a constant-address load; the runtime index selects one by a branch chain.
 * An index outside the capacity is guarded (result 0, _string_error range). */
value_t jal_string_12bit_fixed_index_read_emit(pfile_t *pf, value_t elem)
{
  value_t          base;
  value_t          idx;
  value_t          result;
  value_t          zero;
  value_t          test;
  value_t          pos;
  value_t          src;
  variable_def_t   bdef;
  variable_const_t cap;
  variable_sz_t    idx_sz;
  size_t           ct;
  size_t           ii;
  label_t          done_lbl;
  label_t         *found;

  base = VALUE_NONE;
  idx = VALUE_NONE;
  result = VALUE_NONE;
  zero = VALUE_NONE;
  test = VALUE_NONE;
  pos = VALUE_NONE;
  src = VALUE_NONE;
  found = 0;
  done_lbl = LABEL_NONE;
  if (!jal_string_fixed_index_p(elem)
      || !jal_string_subscript_split(pf, elem, &base, &idx)) {
    value_release(base);
    value_release(idx);
    return VALUE_NONE;
  }
  if (!jal_string_12bit_fixed_runtime_base_p(pf, base)
      || value_is_float(idx)
      || !jal_string_fixed_runtime_ensure_direct(pf)) {
    value_release(idx);
    value_release(base);
    return VALUE_NONE;
  }
  jal_string_error_clear_emit(pf);
  if (value_is_bit(idx)) {
    value_t byte_idx;

    byte_idx = jal_string_byte_temp_get(pf);
    if (!byte_idx) {
      value_release(idx);
      value_release(base);
      return VALUE_NONE;
    }
    jal_string_assign_value(pf, byte_idx, idx);
    value_release(idx);
    idx = byte_idx;
    idx_sz = 1;
  } else {
    idx_sz = value_sz_get(idx);
    if ((idx_sz < 1) || (idx_sz > 2)) {
      value_release(idx);
      value_release(base);
      return VALUE_NONE;
    }
  }
  bdef = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  result = bdef ? pfile_value_temp_get_from_def(pf, bdef) : VALUE_NONE;
  if (!result) {
    value_release(idx);
    value_release(base);
    return VALUE_NONE;
  }
  zero = jal_string_byte_const_get(pf, 0);
  if (zero) {
    jal_string_assign_value(pf, result, zero);
  }
  cap = (variable_const_t) value_ct_get(base);
  ct = (size_t) cap;
  if ((1 == idx_sz) && (ct > 256U)) {
    ct = 256U;
  } else if ((2 == idx_sz) && (ct > 65536U)) {
    ct = 65536U;
  }
  done_lbl = pfile_label_alloc(pf, 0);
  test = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1);
  if (!test) {
    if (zero) {
      value_release(zero);
    }
    label_release(done_lbl);
    value_release(idx);
    value_release(base);
    return result;
  }
  if (ct) {
    found = MALLOC(ct * sizeof(*found));
    if (!found) {
      pfile_log_syserr(pf, ENOMEM);
    }
  }
  if (ct && !found) {
    value_release(test);
    if (zero) {
      value_release(zero);
    }
    label_release(done_lbl);
    value_release(idx);
    value_release(base);
    return result;
  }
  for (ii = 0; ii < ct; ii++) {
    found[ii] = pfile_label_alloc(pf, 0);
  }
  for (ii = 0; ii < ct; ii++) {
    pos = jal_string_fixed_index_const_get(pf, idx_sz,
        (variable_const_t) ii);
    if (pos) {
      jal_string_12bit_branch_if_cmp(pf, OPERATOR_EQ, idx, pos,
          found[ii], test);
      value_release(pos);
    }
  }
  jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
      _STRING_ERROR_RANGE);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);
  for (ii = 0; ii < ct; ii++) {
    pfile_cmd_label_add(pf, found[ii]);
    src = jal_string_12bit_direct_byte_get(pf, base, ii);
    if (src) {
      jal_string_assign_value(pf, result, src);
    }
    value_release(src);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        done_lbl, VALUE_NONE, VALUE_NONE, 0);
  }
  pfile_cmd_label_add(pf, done_lbl);
  for (ii = 0; ii < ct; ii++) {
    label_release(found[ii]);
  }
  if (found) {
    FREE(found);
  }
  value_release(test);
  if (zero) {
    value_release(zero);
  }
  label_release(done_lbl);
  value_release(idx);
  value_release(base);
  return result;
}

/* 12-bit runtime character write into a direct fixed string, with the same
 * constant-position dispatch and out-of-range guard. */
boolean_t jal_string_12bit_fixed_index_write_emit(pfile_t *pf, value_t dst,
    value_t src)
{
  value_t          base;
  value_t          idx;
  value_t          test;
  value_t          pos;
  value_t          dstval;
  variable_const_t cap;
  variable_sz_t    idx_sz;
  size_t           ct;
  size_t           ii;
  label_t          done_lbl;
  label_t         *found;

  base = VALUE_NONE;
  idx = VALUE_NONE;
  test = VALUE_NONE;
  pos = VALUE_NONE;
  dstval = VALUE_NONE;
  found = 0;
  done_lbl = LABEL_NONE;
  if (!jal_string_fixed_index_p(dst)
      || !jal_string_subscript_split(pf, dst, &base, &idx)) {
    value_release(base);
    value_release(idx);
    return BOOLEAN_FALSE;
  }
  if (!jal_string_12bit_fixed_runtime_base_p(pf, base)
      || value_is_float(idx)) {
    value_release(idx);
    value_release(base);
    return BOOLEAN_FALSE;
  }
  if (value_is_bit(idx)) {
    value_t byte_idx;

    byte_idx = jal_string_byte_temp_get(pf);
    if (!byte_idx) {
      value_release(idx);
      value_release(base);
      return BOOLEAN_FALSE;
    }
    jal_string_assign_value(pf, byte_idx, idx);
    value_release(idx);
    idx = byte_idx;
    idx_sz = 1;
  } else {
    idx_sz = value_sz_get(idx);
    if ((idx_sz < 1) || (idx_sz > 2)) {
      value_release(idx);
      value_release(base);
      return BOOLEAN_FALSE;
    }
  }
  if (!jal_string_12bit_direct_fixed_p(base, BOOLEAN_TRUE)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "cannot assign to a const fixed string");
    value_release(idx);
    value_release(base);
    return BOOLEAN_TRUE;
  }
  if (!src || value_is_bit(src)
      || (value_is_string(src) && !value_is_const(src))
      || (1 != value_byte_sz_get(src))) {
    pfile_log(pf, PFILE_LOG_ERR,
        "string element assignment requires a byte value");
    value_release(idx);
    value_release(base);
    return BOOLEAN_TRUE;
  }
  if (!jal_string_fixed_runtime_ensure_direct(pf)) {
    value_release(idx);
    value_release(base);
    return BOOLEAN_TRUE;
  }
  jal_string_error_clear_emit(pf);
  cap = (variable_const_t) value_ct_get(base);
  ct = (size_t) cap;
  if ((1 == idx_sz) && (ct > 256U)) {
    ct = 256U;
  } else if ((2 == idx_sz) && (ct > 65536U)) {
    ct = 65536U;
  }
  done_lbl = pfile_label_alloc(pf, 0);
  test = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1);
  if (!test) {
    label_release(done_lbl);
    value_release(idx);
    value_release(base);
    return BOOLEAN_TRUE;
  }
  if (ct) {
    found = MALLOC(ct * sizeof(*found));
    if (!found) {
      pfile_log_syserr(pf, ENOMEM);
    }
  }
  if (ct && !found) {
    value_release(test);
    label_release(done_lbl);
    value_release(idx);
    value_release(base);
    return BOOLEAN_TRUE;
  }
  for (ii = 0; ii < ct; ii++) {
    found[ii] = pfile_label_alloc(pf, 0);
  }
  for (ii = 0; ii < ct; ii++) {
    pos = jal_string_fixed_index_const_get(pf, idx_sz,
        (variable_const_t) ii);
    if (pos) {
      jal_string_12bit_branch_if_cmp(pf, OPERATOR_EQ, idx, pos,
          found[ii], test);
      value_release(pos);
    }
  }
  jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
      _STRING_ERROR_RANGE);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);
  for (ii = 0; ii < ct; ii++) {
    pfile_cmd_label_add(pf, found[ii]);
    dstval = jal_string_12bit_direct_byte_get(pf, base, ii);
    if (dstval) {
      jal_string_assign_value(pf, dstval, src);
    }
    value_release(dstval);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        done_lbl, VALUE_NONE, VALUE_NONE, 0);
  }
  pfile_cmd_label_add(pf, done_lbl);
  for (ii = 0; ii < ct; ii++) {
    label_release(found[ii]);
  }
  if (found) {
    FREE(found);
  }
  value_release(test);
  label_release(done_lbl);
  value_release(idx);
  value_release(base);
  return BOOLEAN_TRUE;
}

/* base/index entry for the semantic lowering of a specialized fixed formal:
 * the generic body keeps the base and index separately, so build the same
 * view the source parser builds and reuse the constant-position dispatch. */
value_t jal_string_12bit_fixed_index_read_pair_emit(pfile_t *pf,
    value_t base, value_t idx)
{
  value_t view;
  value_t result;

  if (!base || !idx) {
    return VALUE_NONE;
  }
  view = value_clone(base);
  if (!view) {
    return VALUE_NONE;
  }
  value_baseofs2_set(view, idx);
  value_flag_set(view, VALUE_FLAG_STRING_FIXED_INDEX);
  result = jal_string_12bit_fixed_index_read_emit(pf, view);
  value_release(view);
  return result;
}

boolean_t jal_string_12bit_fixed_index_write_pair_emit(pfile_t *pf,
    value_t base, value_t idx, value_t src)
{
  value_t   view;
  boolean_t ok;

  if (!base || !idx) {
    return BOOLEAN_FALSE;
  }
  view = value_clone(base);
  if (!view) {
    return BOOLEAN_FALSE;
  }
  value_baseofs2_set(view, idx);
  value_flag_set(view, VALUE_FLAG_STRING_FIXED_INDEX);
  ok = jal_string_12bit_fixed_index_write_emit(pf, view, src);
  value_release(view);
  return ok;
}

/* A constant boolean value for a folded relation.  The expression parser's
 * constant condition handling requires the value itself to be constant, not
 * a boolean temp that merely receives a constant. */
static value_t jal_string_boolean_const_get(pfile_t *pf, boolean_t truth)
{
  variable_def_t def;

  def = variable_def_alloc(0, VARIABLE_DEF_TYPE_BOOLEAN, 0, 1);
  if (!def) {
    pfile_log_syserr(pf, ENOMEM);
    return VALUE_NONE;
  }
  return pfile_constant_get(pf, truth ? 1 : 0, def);
}

/* 12-bit fixed-string equality/inequality.  Both operands are direct fixed
 * strings (constant addresses); the comparison walks the two texts without
 * any runtime index.  Trailing zero padding is ignored, so a shorter padded
 * value equals the tight text. */
static value_t jal_string_12bit_relation_emit_dst(pfile_t *pf, value_t dst,
    value_t left, value_t right, operator_t op)
{
  variable_const_t left_cap;
  variable_const_t right_cap;
  variable_const_t max_cap;
  size_t           max_ct;
  size_t           ii;
  boolean_t        both_const;
  boolean_t        truth;
  value_t          result;
  value_t          zero;
  value_t          one;
  value_t          test;
  value_t          left_byte;
  value_t          right_byte;
  variable_const_t lb;
  variable_const_t rb;
  label_t          mismatch_lbl;
  label_t          done_lbl;
  label_t         *pieces;
  label_t          l_nonzero;
  label_t          l_both;

  left_cap = (variable_const_t) value_ct_get(left);
  right_cap = (variable_const_t) value_ct_get(right);
  max_cap = (left_cap > right_cap) ? left_cap : right_cap;
  max_ct = (size_t) max_cap;
  truth = BOOLEAN_FALSE;
  both_const = value_is_const(left) && value_is_const(right);
  if (both_const) {
    truth = BOOLEAN_TRUE;
    for (ii = 0; ii < max_ct; ii++) {
      left_byte = jal_string_12bit_direct_byte_get(pf, left, ii);
      right_byte = jal_string_12bit_direct_byte_get(pf, right, ii);
      if (!left_byte || !right_byte
          || !value_is_const(left_byte) || !value_is_const(right_byte)) {
        truth = BOOLEAN_FALSE;
        value_release(left_byte);
        value_release(right_byte);
        break;
      }
      lb = value_const_get(left_byte);
      rb = value_const_get(right_byte);
      if ((0 == lb) || (0 == rb)) {
        truth = (lb == rb) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
        value_release(right_byte);
        value_release(left_byte);
        break;
      }
      if (lb != rb) {
        truth = BOOLEAN_FALSE;
        value_release(right_byte);
        value_release(left_byte);
        break;
      }
      value_release(right_byte);
      value_release(left_byte);
    }
    if (OPERATOR_NE == op) {
      truth = truth ? BOOLEAN_FALSE : BOOLEAN_TRUE;
    }
    if (dst) {
      zero = jal_string_const_get(pf, 0);
      one = jal_string_const_get(pf, 1);
      if (!zero || !one) {
        value_release(zero);
        value_release(one);
        value_release(right);
        return VALUE_NONE;
      }
      jal_string_assign_value(pf, dst, truth ? one : zero);
      value_release(zero);
      value_release(one);
      value_release(right);
      return dst;
    }
    result = jal_string_boolean_const_get(pf, truth);
    value_release(right);
    return result;
  }

  result = dst ? dst : pfile_value_temp_get(pf,
      VARIABLE_DEF_TYPE_BOOLEAN, 1);
  zero = jal_string_const_get(pf, 0);
  one = jal_string_const_get(pf, 1);
  jal_string_assign_value(pf, result,
      (OPERATOR_EQ == op) ? one : zero);
  test = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1);
  if (!test) {
    if (zero) {
      value_release(zero);
    }
    if (one) {
      value_release(one);
    }
    value_release(right);
    return result;
  }
  pieces = 0;
  if (max_ct) {
    pieces = MALLOC(2U * max_ct * sizeof(*pieces));
    if (!pieces) {
      pfile_log_syserr(pf, ENOMEM);
    }
  }
  if (max_ct && !pieces) {
    value_release(test);
    if (zero) {
      value_release(zero);
    }
    if (one) {
      value_release(one);
    }
    value_release(right);
    return result;
  }
  mismatch_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);
  for (ii = 0; ii < max_ct; ii++) {
    left_byte = jal_string_12bit_direct_byte_get(pf, left, ii);
    right_byte = jal_string_12bit_direct_byte_get(pf, right, ii);
    l_nonzero = pfile_label_alloc(pf, 0);
    l_both = pfile_label_alloc(pf, 0);
    pieces[ii * 2U] = l_nonzero;
    pieces[ii * 2U + 1U] = l_both;
    jal_string_12bit_branch_if_cmp(pf, OPERATOR_NE, left_byte, zero,
        l_nonzero, test);
    jal_string_12bit_branch_if_cmp(pf, OPERATOR_EQ, right_byte, zero,
        done_lbl, test);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        mismatch_lbl, VALUE_NONE, VALUE_NONE, 0);
    pfile_cmd_label_add(pf, l_nonzero);
    jal_string_12bit_branch_if_cmp(pf, OPERATOR_NE, right_byte, zero,
        l_both, test);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        mismatch_lbl, VALUE_NONE, VALUE_NONE, 0);
    pfile_cmd_label_add(pf, l_both);
    jal_string_12bit_branch_if_cmp(pf, OPERATOR_NE, left_byte, right_byte,
        mismatch_lbl, test);
    value_release(right_byte);
    value_release(left_byte);
  }
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, mismatch_lbl);
  jal_string_assign_value(pf, result,
      (OPERATOR_EQ == op) ? zero : one);
  pfile_cmd_label_add(pf, done_lbl);
  for (ii = 0; ii < max_ct; ii++) {
    label_release(pieces[ii * 2U]);
    label_release(pieces[ii * 2U + 1U]);
  }
  if (pieces) {
    FREE(pieces);
  }
  label_release(done_lbl);
  label_release(mismatch_lbl);
  value_release(test);
  if (zero) {
    value_release(zero);
  }
  if (one) {
    value_release(one);
  }
  value_release(right);
  return result;
}

/* DST == VALUE_NONE allocates the result temp (the parse-time caller owns
 * it); a caller that already owns the destination -- the semantic lowering
 * of a deferred relation node -- passes it, so the emitted assignments write
 * it directly and no `dst = temp` copy is needed (a copy would hide the
 * value from the back end's test/branch fusion: the fused branch needs the
 * RELATION to be the command before it). */
static value_t jal_string_relation_emit_dst(pfile_t *pf, value_t dst,
    value_t left, value_t right, operator_t op)
{
  value_t left_len;
  value_t right_len;
  value_t result;
  value_t idx;
  value_t one;
  value_t zero;
  label_t mismatch_lbl;
  label_t done_lbl;
  label_t loop_lbl;

  if (!left || !right) {
    return VALUE_NONE;
  }
  if (jal_string_ragged_array_p(left) || jal_string_ragged_array_p(right)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "a ragged constant string array cannot be used as a whole; "
        "index one element");
    value_release(right);
    return VALUE_NONE;
  }
  /* A one-character literal is a char code in a numeric comparison:
   * `"a" == c` must keep working (and must not reach the byte walker).
   * When the other operand IS a string source the literal is treated as
   * a string and the normal string comparison below runs. */
  if (jal_string_char_literal_is(left) && jal_string_is_numeric_value(right)) {
    value_t cval;
    value_t cmp_result;

    cval = value_clone(left);
    cmp_result = dst;
    if (cval && pfile_expr_string_fix(pf, cval)) {
      pfile_cmd_op_add(pf, op, &cmp_result, cval, right);
      value_release(cval);
      value_release(right);
      return cmp_result;
    }
    value_release(cval);
    value_release(right);
    return VALUE_NONE;
  }
  if (jal_string_core_is_12bit(pf)
      && ((OPERATOR_EQ == op) || (OPERATOR_NE == op))
      && jal_string_12bit_direct_fixed_p(left, BOOLEAN_FALSE)
      && jal_string_12bit_direct_fixed_p(right, BOOLEAN_FALSE)) {
    return jal_string_12bit_relation_emit_dst(pf, dst, left, right, op);
  }
  jal_string_core_op_gate(pf);
  /* `parse_operand` also accepts numeric values because `&` chains render
   * them (stage 2a/2b).  A RELATION has no such coercion: `s == 5` used to
   * reach the byte walker with a scalar and assert in value_dereference.
   * Byte arrays are still valid string sources; scalar numbers are not. */
  if (!jal_string_is_source(right) && !jal_string_pointer_is(right)
      && !value_is_array(right)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "cannot compare a string with a non-string value");
    value_release(right);
    return VALUE_NONE;
  }
  left_len = jal_string_source_length_snapshot_get(pf, left);
  right_len = jal_string_source_length_snapshot_get(pf, right);
  result = dst ? dst : pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1);
  idx = jal_string_temp_index_get(pf);
  one = jal_string_const_get(pf, 1);
  zero = jal_string_const_get(pf, 0);
  mismatch_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);
  loop_lbl = pfile_label_alloc(pf, 0);

  jal_string_assign_value(pf, result,
      (OPERATOR_EQ == op) ? one : zero);
  jal_string_branch_if_value_cmp(pf, OPERATOR_NE, left_len, right_len,
      CMD_BRANCHCOND_TRUE, mismatch_lbl);
  jal_string_assign_value(pf, idx, zero);

  pfile_cmd_label_add(pf, loop_lbl);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, idx, left_len,
      CMD_BRANCHCOND_TRUE, done_lbl);
  {
    value_t left_byte;
    value_t right_byte;

    left_byte = jal_string_source_byte_get(pf, left, idx);
    right_byte = jal_string_source_byte_get(pf, right, idx);
    jal_string_branch_if_value_cmp(pf, OPERATOR_NE, left_byte, right_byte,
        CMD_BRANCHCOND_TRUE, mismatch_lbl);
    value_release(right_byte);
    value_release(left_byte);
  }
  pfile_cmd_op_add(pf, OPERATOR_ADD, &idx, idx, one);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      loop_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, mismatch_lbl);
  jal_string_assign_value(pf, result,
      (OPERATOR_EQ == op) ? zero : one);
  pfile_cmd_label_add(pf, done_lbl);

  label_release(loop_lbl);
  label_release(done_lbl);
  label_release(mismatch_lbl);
  value_release(zero);
  value_release(one);
  value_release(idx);
  value_release(right_len);
  value_release(left_len);
  value_release(right);
  return result;
}

value_t jal_string_relation_emit(pfile_t *pf, value_t left, value_t right,
    operator_t op)
{
  return jal_string_relation_emit_dst(pf, VALUE_NONE, left, right, op);
}

/* emit the comparison INTO an existing destination; TRUE when it was a
 * string comparison (the caller already owns DST) */
boolean_t jal_string_relation_emit_into(pfile_t *pf, value_t dst,
    value_t left, value_t right, operator_t op)
{
  value_t result;

  if (!dst) {
    return BOOLEAN_FALSE;
  }
  /* the worker CONSUMES its right operand; this caller keeps it */
  value_lock(right);
  result = jal_string_relation_emit_dst(pf, dst, left, right, op);
  if (result) {
    if (result != dst) {
      value_release(result);
    }
    return BOOLEAN_TRUE;
  }
  return BOOLEAN_FALSE;
}

value_t jal_string_relation_operand_parse(pfile_t *pf)
{
  /* The relation emitter decides whether a 12-bit operand can be compared
   * with direct addresses; taking the gate here would also reject the
   * direct fixed-string form and the one-character numeric literal case. */
  return jal_string_parse_operand(pf);
}

static boolean_t jal_string_value_const_baseofs_get(value_t val,
    variable_const_t *baseofs_out)
{
  value_t baseofs;

  if (!val || !baseofs_out) {
    return BOOLEAN_FALSE;
  }
  baseofs = value_baseofs_get(val);
  if (!baseofs) {
    *baseofs_out = 0;
    return BOOLEAN_TRUE;
  }
  if (!value_is_const(baseofs)) {
    return BOOLEAN_FALSE;
  }
  *baseofs_out = value_const_get(baseofs);
  return BOOLEAN_TRUE;
}

/*
 * True when `pvar` is a pointer (or array-of-pointer slots) whose last
 * compatible `is` binding targets the same `var string` backing as `heap_var`,
 * using `p_side_val` for constant slot index when `pvar` is an array.
 */
static boolean_t jal_string_pointer_bind_targets_var(variable_t pvar,
    variable_t heap_var, value_t p_side_val)
{
  value_t          wt;
  variable_const_t slot_ofs;

  if (!pvar || !heap_var) {
    return BOOLEAN_FALSE;
  }
  if (variable_is_pointer(pvar)) {
    wt = variable_pointer_whereis_target_get(pvar);
    return wt && value_variable_get(wt) == heap_var;
  }
  if (variable_is_array(pvar)
      && jal_string_value_const_baseofs_get(p_side_val, &slot_ofs)) {
    wt = variable_pointer_whereis_slot_target_get(pvar, slot_ofs);
    return wt && value_variable_get(wt) == heap_var;
  }
  return BOOLEAN_FALSE;
}

/* Same heap `var string` backing: direct `a == a`, or `*p` vs `a` after `p is a`. */
static boolean_t jal_string_same_dynamic_storage(value_t dst, value_t src)
{
  variable_t dv;
  variable_t sv;

  if (!jal_string_is_dynamic(dst) || !jal_string_is_dynamic(src)) {
    return BOOLEAN_FALSE;
  }
  dv = value_variable_get(dst);
  sv = value_variable_get(src);
  if (!dv || !sv) {
    return BOOLEAN_FALSE;
  }
  if (dv == sv) {
    return BOOLEAN_TRUE;
  }
  if (jal_string_pointer_bind_targets_var(dv, sv, dst)) {
    return BOOLEAN_TRUE;
  }
  if (jal_string_pointer_bind_targets_var(sv, dv, src)) {
    return BOOLEAN_TRUE;
  }
  return BOOLEAN_FALSE;
}

/* True while the p-code being emitted is the body of the named forwarder.
 * A forwarder body spells its operation in source (`dst = a & b`), so the
 * outline hook must not fire there (it would call the body from inside
 * itself) and the heap-sizing note must not be recorded against the
 * formals. */
static boolean_t jal_string_forwarder_body_p(pfile_t *pf, const char *tag)
{
  pfile_proc_t *proc;
  const char   *ptag;

  proc = pfile_proc_active_get(pf);
  ptag = proc ? pfile_proc_tag_get(proc) : 0;
  return (ptag && tag && (0 == strcmp(ptag, tag))) ? BOOLEAN_TRUE
    : BOOLEAN_FALSE;
}

/* Option A heap-sizing diagnostic for a concat site: recover each operand's
 * static length (const len value, const source count, or a dynamic source's
 * propagated table bound).  Any operand without one skips the report; the
 * outlined site has no runtime total of its own (the shared body carries it),
 * so it sets the same skip flag the inline path's runtime total would. */
static void jal_string_concat_heap_note(pfile_t *pf, value_t dst,
    value_t *items, value_t *lens, size_t item_ct, value_t total_len)
{
  variable_const_t static_total;
  boolean_t        all_const;
  size_t           ii;

  all_const = (item_ct > 0);
  static_total = 0;
  for (ii = 0; ii < item_ct; ii++) {
    if (value_is_const(lens[ii])) {
      static_total += value_const_get(lens[ii]);
    } else if (value_is_const(items[ii]) && value_is_array(items[ii])) {
      /* const source (literal, const number render): exact static count --
       * a NON-const non-dynamic array is runtime scratch (rendered number
       * buffer) whose capacity is not a length */
      static_total += value_ct_get(items[ii]);
    } else {
      variable_t ivar;
      size_t     jj;

      ivar = value_variable_get(items[ii]);
      for (jj = 0; ivar && (jj < jal_string_state.heap_use_used); jj++) {
        if (jal_string_state.heap_use[jj].var == ivar) {
          static_total += jal_string_state.heap_use[jj].max_len;
          break;
        }
      }
      if (jj == jal_string_state.heap_use_used) {
        all_const = BOOLEAN_FALSE;
        break;
      }
    }
  }
  if (all_const) {
    value_t cv;

    cv = jal_string_const_get(pf, static_total);
    jal_string_heap_use_note(dst, cv);
    value_release(cv);
  } else if (VALUE_NONE != total_len) {
    jal_string_heap_use_note(dst, total_len);
  } else {
    jal_string_state.heap_use_runtime = BOOLEAN_TRUE;
  }
}

static void jal_string_concat_emit(pfile_t *pf, value_t dst,
    value_t *items, value_t *lens, size_t item_ct)
{
  label_t fail_lbl;
  label_t copy_lbl;
  label_t clear_lbl;
  label_t done_lbl;
  value_t total_len;
  value_t offset;
  value_t err;
  value_t zero;
  value_t heap_full;
  value_t old_off;
  value_t old_cap;
  size_t ii;

  jal_string_dynamic_dst_through_pointer_maybe(dst);
  jal_string_note_realloc_dst(pf, dst);
  if (!jal_string_runtime_ensure(pf)) {
    return;
  }
  fail_lbl = pfile_label_alloc(pf, 0);
  copy_lbl = pfile_label_alloc(pf, 0);
  clear_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);
  total_len = jal_string_temp_index_get(pf);
  offset = jal_string_temp_index_get(pf);
  err = jal_string_named_value_get(pf, _STRING_ERROR_NAME);
  zero = jal_string_const_get(pf, _STRING_ERROR_NONE);
  heap_full = jal_string_const_get(pf, _STRING_ERROR_HEAP_FULL);
  old_off = VALUE_NONE;
  old_cap = VALUE_NONE;

  jal_string_assign_value(pf, err, zero);
  jal_string_assign_value(pf, total_len, zero);
  for (ii = 0; ii < item_ct; ii++) {
    pfile_cmd_op_add(pf, OPERATOR_ADD, &total_len, total_len, lens[ii]);
  }

  if (!jal_string_forwarder_body_p(pf, "string_concat")) {
    jal_string_concat_heap_note(pf, dst, items, lens, item_ct, total_len);
  }

  jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, total_len, 0,
      CMD_BRANCHCOND_TRUE, clear_lbl);
  jal_string_allocate_emit_ex(pf, dst, total_len, fail_lbl, copy_lbl,
      BOOLEAN_FALSE, &old_off, &old_cap);

  pfile_cmd_label_add(pf, copy_lbl);
  {
    value_t len_store;
    size_t  jj;

    len_store = jal_string_temp_index_get(pf);
    jal_string_assign_value(pf, len_store, zero);
    for (jj = 0; jj < item_ct; jj++) {
      pfile_cmd_op_add(pf, OPERATOR_ADD, &len_store, len_store, lens[jj]);
    }
    jal_string_handle_index_set(pf, dst, _STRING_FIELD_LENGTH, len_store);
    value_release(len_store);
  }
  jal_string_assign_value(pf, offset, zero);
  for (ii = 0; ii < item_ct; ii++) {
    /* After allocate, dst's handle points at new storage; an operand that is
     * the same heap string (e.g. `p = p & "c"` after `p is a`) must be read
     * from old_off, not via jal_string_source_byte_get (which would use the
     * new handle). Same idea as src_is_dst in jal_string_append_truncate_emit.
     */
    if (jal_string_same_dynamic_storage(dst, items[ii])) {
      jal_string_copy_heap_at_emit(pf, dst, old_off, lens[ii], offset);
    } else {
      jal_string_copy_at_emit(pf, dst, items[ii], lens[ii], offset);
    }
    pfile_cmd_op_add(pf, OPERATOR_ADD, &offset, offset, lens[ii]);
  }
  if (old_off && old_cap) {
    jal_string_free_old_block_emit(pf, old_off, old_cap);
  }
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, clear_lbl);
  jal_string_clear_emit(pf, dst);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, fail_lbl);
  jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
      _STRING_ERROR_HEAP_FULL);
  pfile_cmd_label_add(pf, done_lbl);

  value_release(old_cap);
  value_release(old_off);
  value_release(heap_full);
  value_release(zero);
  value_release(err);
  value_release(offset);
  value_release(total_len);
  label_release(done_lbl);
  label_release(clear_lbl);
  label_release(copy_lbl);
  label_release(fail_lbl);
}

static value_t jal_string_parse_operand_log(pfile_t *pf, pfile_log_t plog)
{
  value_t   val;
  boolean_t neg_lit;

  neg_lit = BOOLEAN_FALSE;
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "(")) {
    /* A parenthesized expression as a chain/assignment operand:
     * `s = (5 & "a")`, `s = 5 & (t)`, `s == (5 & "a")`.  The
     * expression parser consumes the whole `( ... )` and stops there. */
    val = jal_parse_expr(pf);
  } else if (jal_token_is_identifier(pf)) {
    val = jal_parse_value(pf, JAL_PARSE_VALUE_TYPE_RVALUE);
  } else {
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "-")) {
      neg_lit = BOOLEAN_TRUE;
      pf_token_get(pf, PF_TOKEN_NEXT);
    }
    if (neg_lit) {
      /* negative literal: fold the minus onto the constant at parse
       * time (a runtime SUB op would not be const when the resolver
       * runs) -- a SIGNED UNIVERSAL constant renders "-N" */
      variable_def_t sdef;
      variable_const_t n;

      val = jal_token_to_constant(pf, plog);
      if (val) {
        pf_token_get(pf, PF_TOKEN_NEXT);
        if (VARIABLE_DEF_TYPE_FLOAT == value_type_get(val)) {
          /* negative float literal: negate the float constant */
          float           nf;
          variable_def_t  fdef;

          nf = -value_const_float_get(val);
          /* the def must be read BEFORE the release: this used to be
           * value_def_get(val) after value_release(val), i.e. a read of a
           * released value (it worked only because freed cache elements
           * still held the old bytes; the value-use detector caught it) */
          fdef = value_def_get(val);
          value_release(val);
          val = pfile_constant_float_get(pf, nf, fdef);
          if (!val) {
            pfile_log_syserr(pf, ENOMEM);
          }
        } else {
          n = value_const_get(val);
          n = (~n) + 1U;
          value_release(val);
          sdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
              VARIABLE_DEF_FLAG_UNIVERSAL | VARIABLE_DEF_FLAG_CONST
                | VARIABLE_DEF_FLAG_SIGNED,
              16);
          val = sdef ? pfile_constant_get(pf, n, sdef) : VALUE_NONE;
          if (!val) {
            pfile_log_syserr(pf, ENOMEM);
          }
        }
      }
    } else {
      val = jal_token_to_constant(pf, plog);
      if (val) {
        pf_token_get(pf, PF_TOKEN_NEXT);
      }
    }
  }
  if (val && jal_string_ragged_array_p(val)
      && (PFILE_LOG_ERR == plog)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "a ragged constant string array cannot be used as a whole; "
        "index one element");
    value_release(val);
    val = VALUE_NONE;
  }
  /* arrays (bare or string-flagged) pass to the chain resolver: byte
   * arrays become verbatim sources there, other element types get the
   * explanatory error */
  if (val && !jal_string_is_source(val)
      && !jal_string_is_numeric_value(val)
      && !value_is_array(val)) {
    pfile_log(pf, plog, "string value expected");
    value_release(val);
    val = VALUE_NONE;
  }
  return val;
}

static value_t jal_string_parse_operand(pfile_t *pf)
{
  return jal_string_parse_operand_log(pf, PFILE_LOG_ERR);
}

/* Speculative relation operand: the same capture as the relation-operand
 * parse but SILENT, and it refuses (without consuming) the shapes it cannot
 * take in one value -- the caller then lets the ordinary expression
 * machinery build the relation instead of deferring it. */
value_t jal_string_relation_operand_probe(pfile_t *pf)
{
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "-")) {
    return VALUE_NONE;   /* a unary minus needs the expression path */
  }
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "(")) {
    return VALUE_NONE;   /* a parenthesized expression is not one value
                          * for the deferral; the ordinary expression
                          * machinery handles it */
  }
  return jal_string_parse_operand_log(pf, PFILE_LOG_NONE);
}

/* Integer scalars/constants (stage 2a/2b: byte..oword, signed and
 * unsigned).  Bits, arrays and floats are not numeric operands here
 * (floats arrive with stage 2d). */
static boolean_t jal_string_is_numeric_value(value_t val)
{
  variable_def_t def;

  if (!val || value_is_bit(val)) {
    return BOOLEAN_FALSE;
  }
  def = value_def_get(val);
  return (def
      && ((VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(def))
        || (VARIABLE_DEF_TYPE_FLOAT == variable_def_type_get(def))))
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

static value_t jal_string_number_source_emit_ex(pfile_t *pf, value_t v,
    value_t *len_out, unsigned base, unsigned pad);
static value_t jal_string_text_const(pfile_t *pf, const char *pfx,
    const char *txt, unsigned len);
static value_t jal_string_const_int_text(pfile_t *pf, variable_const_t cn,
    unsigned neg, variable_sz_t sz, unsigned base, unsigned width);
static value_t jal_string_jal_proc_call_value_get(pfile_t *pf,
    const char *tag);
#define _STRING_FLTBUF_NAME_SZ 24

/* stage 2d v2: runtime float operand -> CALL _string_float_str(f, buf)
 * (strings_dynamic' battery-validated renderer). Mirrors
 * jal_parse_call's conventions exactly: parms[0] is the OUT-only
 * return temp (the rendered text length), parms[1] the float IN
 * actual, parms[2] a persistent 48-byte compiler buffer bound to the
 * fixed-size OUT array formal (the call marshalling copies the bytes
 * back). The chain item is the buffer; len_out is the return temp --
 * the same (array, runtime length) shape the number machinery
 * produces. The parms array is owned by the emitted cmd. */
static value_t jal_string_float_runtime_source_emit(pfile_t *pf,
    value_t *len_out, value_t v)
{
  static unsigned  flt_no;
  char             name[_STRING_FLTBUF_NAME_SZ];
  variable_def_t   byte_def;
  variable_def_t   arr_def;
  variable_t       scratch_var;
  value_t         *parms;
  value_t          call_val;
  value_t          scratch;

  if (!jal_string_runtime_ensure(pf)) {
    return VALUE_NONE;
  }
  sprintf(name, "_string_flt%u", flt_no);
  flt_no++;
  byte_def = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  arr_def = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_NONE, 0);
  scratch = VALUE_NONE;
  if (!byte_def || !arr_def) {
    if (byte_def) {
      variable_def_free(byte_def);
    }
    if (arr_def) {
      variable_def_free(arr_def);
    }
    return VALUE_NONE;
  }
  if ((RESULT_OK != variable_def_member_add(arr_def, 0, byte_def, 48U))
      || (RESULT_OK != pfile_variable_alloc(pf,
          PFILE_VARIABLE_ALLOC_GLOBAL, name, arr_def, VARIABLE_NONE,
          &scratch_var))) {
    variable_def_free(arr_def);
    return VALUE_NONE;
  }
  scratch = value_alloc(scratch_var);
  variable_release(scratch_var);
  call_val = jal_string_jal_proc_call_value_get(pf, "_string_float_str");
  if (!call_val || !scratch) {
    if (!call_val) {
      pfile_log(pf, PFILE_LOG_ERR,
          "float renderer _string_float_str not found "
          "(include strings_dynamic)");
    }
    value_release(scratch);
    return VALUE_NONE;
  }
  parms = CALLOC(3U, sizeof(*parms));
  if (!parms) {
    pfile_log_syserr(pf, ENOMEM);
    value_release(scratch);
    return VALUE_NONE;
  }
  parms[0] = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_INTEGER, 1);
  /* the emitted cmd consumes one reference per parm value (ROM-A
   * convention): lock ours so the caller's release stays balanced */
  value_lock(v);
  parms[1] = v;
  value_lock(scratch);
  parms[2] = scratch;
  if (!parms[0]) {
    FREE(parms);
    value_release(scratch);
    value_release(v);
    return VALUE_NONE;
  }
  /* the emitted cmd owns parms (jal_parse_call's convention) */
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_CALL, CMD_BRANCHCOND_NONE,
      LABEL_NONE, VALUE_NONE, call_val, parms);
  *len_out = parms[0];
  value_lock(parms[0]);
  return scratch;
}

static value_t jal_string_number_source_emit(pfile_t *pf, value_t v,
    value_t *len_out)
{
  return jal_string_number_source_emit_ex(pf, v, len_out, 10U, 0U);
}

/* Bare byte-array chain operand (2026-10-06): `s & arr` concatenates the
 * array's bytes verbatim -- the same semantics as string(arr) and
 * string_from_array.  Const arrays fold to a flash string; runtime arrays
 * become one chain source by STRING-flagging a dup of the array def
 * (length = element count, a constant).  BYTE elements only; other
 * element types keep the explicit string()/per-element forms. */
/* value consumes: item */
static value_t jal_string_array_chain_source(pfile_t *pf, value_t item,
    value_t *len)
{
  variable_def_t        odef;
  variable_def_member_t mbr;
  variable_def_t        inner;

  *len = VALUE_NONE;
  odef = value_def_get(item);
  mbr  = variable_def_member_get(odef);
  inner = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  if (!inner
      || (VARIABLE_DEF_TYPE_INTEGER != variable_def_type_get(inner))
      || (1 != variable_def_sz_get(inner))
      || variable_def_flag_test(inner, VARIABLE_DEF_FLAG_BIT)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "byte array expected -- `&` concatenates BYTE arrays verbatim;"
        " use string() or a per-element render for other element types");
    value_release(item);
    return VALUE_NONE;
  }
  if (value_is_const(item)) {
    variable_t   ovar;
    const char  *data;
    variable_ct_t ct;
    value_t      rc;

    ovar = value_variable_get(item);
    data = ovar ? variable_data_get(ovar) : 0;
    ct   = mbr ? variable_def_member_ct_get(mbr) : 0;
    if (!data || !ct || (ct > 64U)) {
      pfile_log(pf, PFILE_LOG_ERR,
          "const array chain operand too large (limit 64 elements)");
      value_release(item);
      return VALUE_NONE;
    }
    rc = jal_string_text_const(pf, "arrchain", data, (unsigned) ct);
    value_release(item);
    item = rc;
  } else {
    variable_def_t sdef;

    sdef = variable_def_dup(odef);
    if (sdef) {
      sdef = variable_def_flags_change(sdef,
          variable_def_flags_get_all(sdef) | VARIABLE_DEF_FLAG_STRING);
    }
    if (!sdef) {
      pfile_log_syserr(pf, ENOMEM);
      value_release(item);
      return VALUE_NONE;
    }
    value_def_set(item, sdef);
  }
  if (!item) {
    return VALUE_NONE;
  }
  *len = jal_string_source_length_snapshot_get(pf, item);
  return item;
}

/* Stage 2a/2b resolve: a chain item that parsed as a numeric scalar is
 * converted to a string source (compile-time for constants).  Takes
 * ownership of `item`, returns the resolved item and sets `len`. */
static value_t jal_string_chain_item_resolve(pfile_t *pf, value_t item,
    value_t *len)
{
  value_t conv;
  value_t nlen;

  if (item && !jal_string_is_source(item)) {
    if (value_is_array(item)) {
      item = jal_string_array_chain_source(pf, item, len);
      return item;
    }
    nlen = VALUE_NONE;
    conv = jal_string_number_source_emit(pf, item, &nlen);
    value_release(item);
    if (!conv) {
      pfile_log(pf, PFILE_LOG_ERR, "string value expected");
      return VALUE_NONE;
    }
    item = conv;
    if (nlen) {
      *len = nlen;
      return item;
    }
  }
  *len = jal_string_source_length_snapshot_get(pf, item);
  return item;
}

#define _STRING_CHAIN_NAME_SZ 24

/* One compiler-generated heap-string cell per chain site (`_string_chainN`,
 * like `_cstrN`): the chain result must keep its STRING def flags (the
 * proc-temp machinery strips them) and must not alias other live chains
 * within the same statement.  Statement-atomic evaluation makes a global
 * cell safe with tasks (no `suspend` inside an expression). */
static value_t jal_string_chain_var_get(pfile_t *pf)
{
  static unsigned chain_no;
  char            name[_STRING_CHAIN_NAME_SZ];
  variable_def_t  vdef;
  variable_t      var;
  value_t         val;

  val = VALUE_NONE;
  do {
    if (val) {
      value_release(val);
      val = VALUE_NONE;
    }
    sprintf(name, "_string_chain%u", chain_no);
    chain_no++;
    val = pfile_value_find(pf, PFILE_LOG_NONE, name);
    if (val && jal_string_is_dynamic(val)) {
      return val;
    }
    /* a non-dynamic symbol with this suffix (const chain text or a stale
     * name) must not be used as a mutable handle; try the next number */
  } while (val);
  vdef = jal_string_dynamic_def_alloc(pf);
  if (!vdef) {
    return VALUE_NONE;
  }
  /* pfile_variable_alloc takes ownership of the def on success */
  if (RESULT_OK != pfile_variable_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL,
      name, vdef, VARIABLE_NONE, &var)) {
    variable_def_free(vdef);
    return VALUE_NONE;
  }
  val = value_alloc(var);
  variable_release(var);
  return val;
}

/* ---- stage 2a/2b: integer operands in `&` chains -------------------- */

#define _STRING_NUMBUF_NAME_SZ 24

/* worst-case decimal digits (3/byte covers byte..oword) + sign + slack */
static unsigned jal_string_num_dig_max(variable_sz_t sz)
{
  return (unsigned) sz * 3U + 2U;
}

/* Render a UNIVERSAL constant as decimal text (compile time); `neg`
 * prepends '-' for negative signed constants. */

static value_t jal_string_number_const_source_emit(pfile_t *pf,
    variable_const_t cn, unsigned neg)
{
  char            name[_STRING_NUMBUF_NAME_SZ];
  char            digits[44];
  unsigned        ndig;
  unsigned        ii;
  variable_def_t  byte_def;
  variable_def_t  arr_def;
  variable_t      var;
  value_t         val;

  ndig = 0;
  do {
    digits[ndig++] = (char) ('0' + (int) (cn % 10U));
    cn /= 10U;
  } while (cn != 0);
  if (neg) {
    digits[ndig++] = '-';
  }
  /* digits (and any '-') were collected LSB-first: always reverse */
  for (ii = 0; ii < (ndig / 2U); ii++) {
    char tmpc = digits[ii];
    digits[ii] = digits[ndig - 1U - ii];
    digits[ndig - 1U - ii] = tmpc;
  }
  sprintf(name, "_string_dec%u", jal_string_state.dec_no_shared);
  jal_string_state.dec_no_shared++;
  byte_def = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_CONST);
  arr_def = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_CONST | VARIABLE_DEF_FLAG_STRING, 0);
  val = VALUE_NONE;
  if (!byte_def || !arr_def) {
    if (byte_def) {
      variable_def_free(byte_def);
    }
    if (arr_def) {
      variable_def_free(arr_def);
    }
    return VALUE_NONE;
  }
  if ((RESULT_OK != variable_def_member_add(arr_def, 0, byte_def,
          (variable_ct_t) ndig))
      || (RESULT_OK != pfile_variable_alloc(pf,
          PFILE_VARIABLE_ALLOC_GLOBAL, name, arr_def, VARIABLE_NONE,
          &var))) {
    variable_def_free(arr_def);
    return VALUE_NONE;
  }
  /* pfile_variable_alloc took ownership of arr_def */
  for (ii = 0; ii < ndig; ii++) {
    variable_const_set(var, arr_def, ii,
        (variable_const_t) (unsigned char) digits[ii]);
  }
  val = value_alloc(var);
  variable_release(var);
  return val;
}

/* Render a float constant as shortest-round-trip decimal text (compile
 * time): the shortest %.<p>g spelling that reads back to the same
 * IEEE754 binary32 value (<= 9 significant digits always suffices).
 * Stage 2d v1 covers CONSTANTS; runtime float variables are a clean
 * compile error until the runtime renderer lands. */
static value_t jal_string_float_const_source_emit(pfile_t *pf, float f)
{
  char            buf[40];
  char            digits[40];
  const char     *txt;
  unsigned        len;
  unsigned        ii;
  int             prec;
  boolean_t       neg;
  variable_def_t  byte_def;
  variable_def_t  arr_def;
  variable_t      var;
  value_t         val;

  txt = buf;
  if (f != f) {
    txt = "nan";
  } else if ((f > 3.402823466e+38f) || (f < -3.402823466e+38f)) {
    neg = (f < 0.0f) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
    txt = neg ? "-inf" : "inf";
  } else {
    char *ep;

    for (prec = 1; prec <= 9; prec++) {
      sprintf(buf, "%.*g", prec, (double) f);
      if ((float) atof(buf) == f) {
        break;
      }
    }
    if (prec > 9) {
      /* cannot happen for binary32, but stay safe */
      sprintf(buf, "%.9g", (double) f);
    }
    /* prefer plain decimal text when the %g form went exponential:
     * re-render with fixed decimals (e.g. 100 -> "1e+02" -> "100",
     * 1e-8 -> "1e-08" -> "0.00000001"), trimmed of trailing zeros */
    ep = strchr(buf, 'e');
    if (ep) {
      long e10;
      long frac;
      char fix[44];
      char *dot;

      e10 = atol(ep + 1);
      frac = (long) prec - 1 - e10;
      if (frac < 0) {
        frac = 0;
      }
      if (frac <= 17) {
        sprintf(fix, "%.*f", (int) frac, (double) f);
        if ((float) atof(fix) == f) {
          dot = strchr(fix, '.');
          if (dot) {
            while ((dot < fix + strlen(fix) - 1)
                && ('0' == fix[strlen(fix) - 1])) {
              fix[strlen(fix) - 1] = 0;
            }
            if (dot == fix + strlen(fix) - 1) {
              fix[strlen(fix) - 1] = 0;
            }
          }
          if (strlen(fix) < sizeof(buf)) {
            strcpy(buf, fix);
          }
        }
      }
    }
  }
  len = (unsigned) strlen(txt);
  if (!len || (len >= sizeof(digits))) {
    return VALUE_NONE;
  }
  for (ii = 0; ii < len; ii++) {
    digits[ii] = txt[ii];
  }

  sprintf(buf, "_string_dec%u", jal_string_state.dec_no_shared++);
  byte_def = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_CONST);
  arr_def = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_CONST | VARIABLE_DEF_FLAG_STRING, 0);
  val = VALUE_NONE;
  if (!byte_def || !arr_def) {
    if (byte_def) {
      variable_def_free(byte_def);
    }
    if (arr_def) {
      variable_def_free(arr_def);
    }
    return VALUE_NONE;
  }
  if ((RESULT_OK != variable_def_member_add(arr_def, 0, byte_def,
          (variable_ct_t) len))
      || (RESULT_OK != pfile_variable_alloc(pf,
          PFILE_VARIABLE_ALLOC_GLOBAL, buf, arr_def, VARIABLE_NONE,
          &var))) {
    variable_def_free(arr_def);
    return VALUE_NONE;
  }
  for (ii = 0; ii < len; ii++) {
    variable_const_set(var, arr_def, ii,
        (variable_const_t) (unsigned char) digits[ii]);
  }
  val = value_alloc(var);
  variable_release(var);
  return val;
}

/* `value_t` for a JAL procedure/function symbol (used only as CALL target). */
static pfile_proc_t *jal_string_proc_find_deep(pfile_proc_t *root,
    const char *tag)
{
  pfile_proc_t *proc;
  pfile_proc_t *found;

  for (proc = pfile_proc_child_get(root); proc;
      proc = pfile_proc_sibbling_get(proc)) {
    if (!strcmp(pfile_proc_tag_get(proc), tag)) {
      return proc;
    }
    found = jal_string_proc_find_deep(proc, tag);
    if (found) {
      return found;
    }
  }
  return 0;
}

static value_t jal_string_jal_proc_call_value_get(pfile_t *pf, const char *tag)
{
  pfile_proc_t  *proc;
  pfile_block_t *blk;
  variable_t     func_var;
  value_t        val;
  result_t       rc;

  proc = pfile_proc_find(pf, PFILE_LOG_NONE, tag);
  if (!proc) {
    /* pfile_proc_find walks from the ACTIVE proc up; at file scope
     * (chain parse in the main block) nothing is active -- search the
     * whole tree from the root instead */
    proc = jal_string_proc_find_deep(pf->proc_root, tag);
  }
  if (!proc) {
    return VALUE_NONE;
  }
  blk = pfile_proc_block_active_get(pfile_proc_active_get(pf));
  if (!blk) {
    return VALUE_NONE;
  }
  /* one proc-binding variable per tag: re-allocation on a second call
   * returns RESULT_EXISTS */
  func_var = pfile_variable_find(pf, PFILE_LOG_NONE, tag, 0);
  if (!func_var) {
    rc = pfile_block_variable_alloc(blk, pfile_tag_alloc(pf, tag),
        pfile_proc_def_get(proc), VARIABLE_NONE, pf, &func_var);
    if (RESULT_OK != rc || !func_var) {
      return VALUE_NONE;
    }
  } else {
    variable_lock(func_var);
  }
  variable_proc_set(func_var, proc);
  val = value_alloc(func_var);
  variable_release(func_var);
  return val;
}

/*
 * NAME
 *   jal_string_concat_outline_emit
 *
 * DESCRIPTION
 *   Lower a two-operand dynamic concat (`dst = a & b`) to one CALL of the
 *   outlined `string_concat` forwarder, so the concat copy path is emitted
 *   once instead of at every site.
 *
 * PARAMETERS
 *   pf      : pfile handle
 *   dst     : destination (already parsed)
 *   items   : operand values
 *   lens    : operand lengths (parallel to items)
 *   item_ct : operand count
 *
 * RETURN
 *   TRUE when the call was emitted; FALSE when the site must stay inline
 *   (longer chain, fixed/literal/pointer operand, operand aliasing dst, no
 *   forwarder, forwarder body itself).
 */
static boolean_t jal_string_concat_outline_emit(pfile_t *pf, value_t dst,
    value_t *items, value_t *lens, size_t item_ct)
{
  pfile_proc_t          *proc;
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        rdef;
  variable_def_t        ddef;
  size_t                param_ct;
  size_t                ii;
  value_t              *parms;
  value_t               call_val;
  value_t               result;

  if ((2U != item_ct) || !dst) {
    return BOOLEAN_FALSE;
  }
  if (jal_string_forwarder_body_p(pf, "string_concat")) {
    return BOOLEAN_FALSE;
  }
  if (!jal_string_is_dynamic(dst) || jal_string_pointer_is(dst)) {
    return BOOLEAN_FALSE;
  }
  for (ii = 0; ii < item_ct; ii++) {
    if (!jal_string_is_dynamic(items[ii]) || jal_string_pointer_is(items[ii])
        || jal_string_same_dynamic_storage(dst, items[ii])) {
      return BOOLEAN_FALSE;
    }
  }
  jal_string_note_realloc_dst(pf, dst);
  proc = pfile_proc_find(pf, PFILE_LOG_NONE, "string_concat");
  if (!proc) {
    proc = jal_string_proc_find_deep(pf->proc_root, "string_concat");
  }
  if (!proc) {
    return BOOLEAN_FALSE;
  }
  def = pfile_proc_def_get(proc);
  param_ct = 0;
  for (mbr = variable_def_member_get(def); mbr;
       mbr = variable_def_member_link_get(mbr)) {
    param_ct++;
  }
  if (4U != param_ct) {
    return BOOLEAN_FALSE;
  }
  mbr = variable_def_member_get(def);
  rdef = variable_def_member_def_get(mbr);
  mbr = mbr ? variable_def_member_link_get(mbr) : 0;
  ddef = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  if (!rdef || !variable_def_flag_test(rdef, VARIABLE_DEF_FLAG_OUT)
      || !ddef
      || !variable_def_flag_test(ddef,
           VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
    return BOOLEAN_FALSE;
  }
  parms = CALLOC(4U, sizeof(*parms));
  if (!parms) {
    pfile_log_syserr(pf, ENOMEM);
    return BOOLEAN_FALSE;
  }
  result = pfile_value_temp_get_from_def(pf, rdef);
  if (!result) {
    FREE(parms);
    return BOOLEAN_FALSE;
  }
  parms[0] = result;
  value_lock(dst);
  parms[1] = dst;
  value_lock(items[0]);
  parms[2] = items[0];
  value_lock(items[1]);
  parms[3] = items[1];

  /* the note belongs to the call site: the shared body only sees formals */
  jal_string_concat_heap_note(pf, dst, items, lens, item_ct, VALUE_NONE);

  call_val = jal_string_jal_proc_call_value_get(pf, "string_concat");
  if (!call_val) {
    value_release(items[1]);
    value_release(items[0]);
    value_release(dst);
    value_release(result);
    FREE(parms);
    return BOOLEAN_FALSE;
  }
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_CALL, CMD_BRANCHCOND_NONE,
      LABEL_NONE, VALUE_NONE, call_val, parms);
  return BOOLEAN_TRUE;
}



/*
 * NAME
 *   jal_string_assign_outline_emit
 *
 * DESCRIPTION
 *   Lower a dynamic `dst = src` (both plain heap strings) to one CALL of the
 *   outlined `string_assign` forwarder, so the assign path is emitted once
 *   instead of at every site.
 *
 * PARAMETERS
 *   pf  : pfile handle
 *   dst : destination (already parsed)
 *   src : source value
 *
 * RETURN
 *   TRUE when the call was emitted; FALSE when the site must stay inline
 *   (fixed/literal source, pointer destination or source, self assignment,
 *   no forwarder, forwarder body itself).
 */
static boolean_t jal_string_assign_outline_emit(pfile_t *pf, value_t dst,
    value_t src)
{
  pfile_proc_t          *proc;
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        rdef;
  variable_def_t        ddef;
  size_t                param_ct;
  value_t              *parms;
  value_t               call_val;
  value_t               result;

  if (!dst || !src) {
    return BOOLEAN_FALSE;
  }
  if (jal_string_forwarder_body_p(pf, "string_assign")) {
    return BOOLEAN_FALSE;
  }
  if (!jal_string_is_dynamic(dst) || jal_string_pointer_is(dst)
      || !jal_string_is_dynamic(src) || jal_string_pointer_is(src)
      || jal_string_same_dynamic_storage(dst, src)) {
    return BOOLEAN_FALSE;
  }
  jal_string_note_realloc_dst(pf, dst);
  proc = pfile_proc_find(pf, PFILE_LOG_NONE, "string_assign");
  if (!proc) {
    proc = jal_string_proc_find_deep(pf->proc_root, "string_assign");
  }
  if (!proc) {
    return BOOLEAN_FALSE;
  }
  def = pfile_proc_def_get(proc);
  param_ct = 0;
  for (mbr = variable_def_member_get(def); mbr;
       mbr = variable_def_member_link_get(mbr)) {
    param_ct++;
  }
  if (3U != param_ct) {
    return BOOLEAN_FALSE;
  }
  mbr = variable_def_member_get(def);
  rdef = variable_def_member_def_get(mbr);
  mbr = mbr ? variable_def_member_link_get(mbr) : 0;
  ddef = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  if (!rdef || !variable_def_flag_test(rdef, VARIABLE_DEF_FLAG_OUT)
      || !ddef
      || !variable_def_flag_test(ddef,
           VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
    return BOOLEAN_FALSE;
  }
  parms = CALLOC(3U, sizeof(*parms));
  if (!parms) {
    pfile_log_syserr(pf, ENOMEM);
    return BOOLEAN_FALSE;
  }
  result = pfile_value_temp_get_from_def(pf, rdef);
  if (!result) {
    FREE(parms);
    return BOOLEAN_FALSE;
  }
  parms[0] = result;
  value_lock(dst);
  parms[1] = dst;
  value_lock(src);
  parms[2] = src;

  /* the sizing note belongs to the call site: the body only sees formals */
  jal_string_heap_use_copy_note(pf, dst, src);

  call_val = jal_string_jal_proc_call_value_get(pf, "string_assign");
  if (!call_val) {
    value_release(src);
    value_release(dst);
    value_release(result);
    FREE(parms);
    return BOOLEAN_FALSE;
  }
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_CALL, CMD_BRANCHCOND_NONE,
      LABEL_NONE, VALUE_NONE, call_val, parms);
  return BOOLEAN_TRUE;
}


/*
 * The shared character-store body for a heap-string program that does not
 * include `strings_dynamic`: synthesize
 *
 *   function _string_put(string in out d, word in i, byte in c) return bit
 *      d[i] = c
 *      return TRUE
 *   end function
 *
 * once at FILE SCOPE on the first outlined store site.  It lowers to the same
 * `jal_string_subscript_write_emit` body the library forwarder's source
 * compiles to, so the synthesized body and the library body are the same
 * code; the call site passes the handle view (plain string or string pointer)
 * exactly as the library path does.  Created lazily, so a heap program that
 * never stores a character pays nothing for it.
 *
 * Returns the proc, or 0 when it cannot be created (the caller then keeps the
 * inline store).
 */
static pfile_proc_t *jal_string_shared_put_ensure(pfile_t *pf)
{
  pfile_proc_t   *proc;
  variable_def_t  def;
  variable_def_t  rdef;
  variable_def_t  ddef;
  variable_def_t  idef;
  variable_def_t  cdef;
  pfile_proc_t   *save_proc;
  pfile_block_t  *save_blk;
  pfile_proc_t   *root;
  pfile_block_t  *root_blk;
  value_t         dst;
  value_t         idx;
  value_t         ch;
  value_t         elem;
  value_t         ofs;
  value_t         ret;
  value_t         tval;
  boolean_t       entered;
  unsigned        save_bld;
  cmd_t           save_bld_head;
  cmd_t           save_bld_tail;

  proc = jal_string_proc_find_deep(pf->proc_root, "_string_put");
  if (proc) {
    return proc;
  }
  if (!pfile_value_find(pf, PFILE_LOG_NONE, "_string_heap_size")) {
    return 0; /* no heap declared: the store's own diagnostics spoke */
  }
  def  = variable_def_alloc(0, VARIABLE_DEF_TYPE_FUNCTION, 0, 0);
  rdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
      VARIABLE_DEF_FLAG_OUT, 1);
  ddef = jal_string_dynamic_def_alloc(pf);
  if (ddef) {
    ddef = variable_def_flags_change(ddef,
        variable_def_flags_get_all(ddef)
        | VARIABLE_DEF_FLAG_IN | VARIABLE_DEF_FLAG_OUT);
  }
  idef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
      VARIABLE_DEF_FLAG_IN, 2);
  cdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
      VARIABLE_DEF_FLAG_IN, 1);
  if (!def || !rdef || !ddef || !idef || !cdef) {
    if (def)  { variable_def_free(def);  }
    if (rdef) { variable_def_free(rdef); }
    if (ddef) { variable_def_free(ddef); }
    if (idef) { variable_def_free(idef); }
    if (cdef) { variable_def_free(cdef); }
    return 0;
  }
  variable_def_member_add(def, 0, rdef, 1);
  variable_def_member_add(def, "d", ddef, 1);
  variable_def_member_add(def, "i", idef, 1);
  variable_def_member_add(def, "c", cdef, 1);

  /* The body synthesis emits a whole PROCEDURE: its commands belong to the
   * main list even when an enclosing semantic lowering is building a chain.
   * A nested build is not supported (pfile_cmd_bld_start clears the outer
   * head/tail), and letting this land in that chain made the splice replace
   * the store node with a chain that ended before the call -- orphaning the
   * statement that followed it (`x[0] = v` inside a function clone lost the
   * `return`). */
  save_bld      = pf->cmd_bld;
  save_bld_head = pf->cmd_bld_head;
  save_bld_tail = pf->cmd_bld_tail;
  pf->cmd_bld      = 0;
  pf->cmd_bld_head = CMD_NONE;
  pf->cmd_bld_tail = CMD_NONE;

  /* Create it at FILE SCOPE: the call can come from any procedure, and the
   * body must be emitted in the root block (the accessor synthesis does the
   * same thing for a file-scope pseudo variable). */
  save_proc = pfile_proc_active_get(pf);
  save_blk  = pfile_proc_block_active_get(save_proc);
  root      = save_proc; /* emit the body HERE, before the call site */
  (void) root;
  root_blk  = save_blk;
  (void) root_blk;
  proc    = pfile_proc_create(pf, "_string_put", def);
  entered = BOOLEAN_FALSE;
  if (proc) {
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        pfile_proc_skip_label_get(proc), VALUE_NONE, VALUE_NONE, 0);
    entered = (boolean_t) (RESULT_OK
        == pfile_proc_enter(pf, pfile_proc_tag_get(proc)));
    if (entered) {
      pfile_block_enter(pf);
      pfile_proc_define(proc, def, pf);
      dst = pfile_proc_param_get(proc, 1);
      idx = pfile_proc_param_get(proc, 2);
      ch  = pfile_proc_param_get(proc, 3);
      elem = ((dst && idx) ? value_clone(dst) : VALUE_NONE);
      ofs  = (idx ? value_clone(idx) : VALUE_NONE);
      if (elem && ofs) {
        value_baseofs_set(elem, ofs);
        ofs = VALUE_NONE;
        (void) jal_string_subscript_write_emit(pf, elem, ch);
      }
      value_release(ofs);
      value_release(elem);
      ret  = pfile_proc_param_get(proc, 0);
      tval = jal_string_const_get(pf, 1);
      if (ret && tval) {
        pfile_cmd_op_add(pf, OPERATOR_ASSIGN, &ret, tval, VALUE_NONE);
      }
      value_release(tval);
      pfile_block_leave(pf);
      pfile_proc_leave(pf);
      /* the parsed-procedure path sets this after its body parses; the
       * synthesized body needs it too, or a CALL is reported as a call to
       * a proc "declared but not defined" at codegen */
      label_flag_set(pfile_proc_label_get(proc), LABEL_FLAG_DEFINED);
    } else {
      pfile_log(pf, PFILE_LOG_ERR,
          "cannot enter the shared string store body");
    }
    pfile_cmd_label_add(pf, pfile_proc_skip_label_get(proc));
    pfile_cmd_cursor_set(pf, CMD_NONE);
  }
  pfile_proc_active_set(pf, save_proc);
  pfile_proc_block_active_set(save_proc, save_blk);
  pf->cmd_bld      = save_bld;
  pf->cmd_bld_head = save_bld_head;
  pf->cmd_bld_tail = save_bld_tail;
  return entered ? proc : 0;
}


/*
 * NAME
 *   jal_string_store_outline_emit
 *
 * DESCRIPTION
 *   Lower a heap-string character store `dst[i] = ch` (plain string target,
 *   byte value) to one CALL of the outlined `string_put` forwarder, so the
 *   store/append path is emitted once instead of at every site.
 *
 * PARAMETERS
 *   pf  : pfile handle
 *   dst : the subscript lvalue (`s[i]`)
 *   src : the character value
 *
 * RETURN
 *   TRUE when the call was emitted; FALSE when the site must stay inline
 *   (not a heap-string subscript, non-byte value, no forwarder, forwarder
 *   body itself).  A string-POINTER target is passed as an indirect handle
 *   view, so the call's copy-in/out goes through the pointer.
 */
boolean_t jal_string_store_outline_emit(pfile_t *pf, value_t dst, value_t src)
{
  pfile_proc_t          *proc;
  variable_def_t        def;
  variable_def_t        rdef;
  variable_def_t        ddef;
  variable_def_member_t mbr;
  size_t                param_ct;
  value_t              *parms;
  value_t               call_val;
  value_t               result;
  value_t               base;
  value_t               idx;

  if (!dst || !src || !jal_string_subscript_value_is(dst)) {
    return BOOLEAN_FALSE;
  }
  if (value_is_bit(src) || (value_is_string(src) && !value_is_const(src))
      || (1 != value_byte_sz_get(src))) {
    return BOOLEAN_FALSE;
  }
  if (jal_string_forwarder_body_p(pf, "string_put")) {
    return BOOLEAN_FALSE;
  }
  if (!jal_string_subscript_split(pf, dst, &base, &idx)) {
    return BOOLEAN_FALSE;
  }
  if (!jal_string_is_dynamic(base) && !jal_string_pointer_is(base)) {
    value_release(idx);
    value_release(base);
    return BOOLEAN_FALSE;
  }
  if (jal_string_pointer_is(base)) {
    /* pointer target: pass the HANDLE VIEW (pointee def, pointer flag,
     * indirect) as the forwarder's `string in out` actual -- the IN copy then
     * reads the handle through the pointer and the OUT copy writes the
     * (possibly reallocated) handle back through it.  This is the same shape
     * a parsed call with a pointer actual gets in the parameter coercion. */
    value_dereference(base);
  }
  proc = pfile_proc_find(pf, PFILE_LOG_NONE, "string_put");
  if (!proc) {
    proc = jal_string_proc_find_deep(pf->proc_root, "string_put");
  }
  if (!proc) {
    /* no library forwarder: a heap-string program still gets the shared body,
     * synthesized by the compiler and created on this first store site */
    proc = jal_string_shared_put_ensure(pf);
  }
  if (!proc) {
    value_release(idx);
    value_release(base);
    return BOOLEAN_FALSE;
  }
  def = pfile_proc_def_get(proc);
  param_ct = 0;
  for (mbr = variable_def_member_get(def); mbr;
       mbr = variable_def_member_link_get(mbr)) {
    param_ct++;
  }
  if (4U != param_ct) {
    value_release(idx);
    value_release(base);
    return BOOLEAN_FALSE;
  }
  mbr = variable_def_member_get(def);
  rdef = variable_def_member_def_get(mbr);
  mbr = mbr ? variable_def_member_link_get(mbr) : 0;
  ddef = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  if (!rdef || !variable_def_flag_test(rdef, VARIABLE_DEF_FLAG_OUT)
      || !ddef
      || !variable_def_flag_test(ddef,
           VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
    value_release(idx);
    value_release(base);
    return BOOLEAN_FALSE;
  }
  parms = CALLOC(4U, sizeof(*parms));
  if (!parms) {
    pfile_log_syserr(pf, ENOMEM);
    value_release(idx);
    value_release(base);
    return BOOLEAN_FALSE;
  }
  result = pfile_value_temp_get_from_def(pf, rdef);
  if (!result) {
    FREE(parms);
    value_release(idx);
    value_release(base);
    return BOOLEAN_FALSE;
  }
  parms[0] = result;
  value_lock(base);
  parms[1] = base;
  value_lock(idx);
  parms[2] = idx;
  value_lock(src);
  parms[3] = src;

  call_val = jal_string_jal_proc_call_value_get(pf,
      pfile_proc_tag_get(proc));
  if (!call_val) {
    /* release both the call's locks and the split's own references */
    value_release(src);
    value_release(idx);
    value_release(idx);
    value_release(base);
    value_release(base);
    value_release(result);
    FREE(parms);
    return BOOLEAN_FALSE;
  }
  jal_string_note_realloc_dst(pf, base);   /* the append path grows the base */
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_CALL, CMD_BRANCHCOND_NONE,
      LABEL_NONE, VALUE_NONE, call_val, parms);
  value_release(idx);
  value_release(base);
  return BOOLEAN_TRUE;
}

/* unnamed byte-array scratch variable (`_string_numN`) */
static boolean_t jal_string_num_scratch_emit(pfile_t *pf, const char *name,
    variable_ct_t ct, value_t *val)
{
  variable_def_t  byte_def;
  variable_def_t  arr_def;
  variable_t      var;

  byte_def = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  arr_def = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_NONE, 0);
  if (!byte_def || !arr_def) {
    if (byte_def) {
      variable_def_free(byte_def);
    }
    if (arr_def) {
      variable_def_free(arr_def);
    }
    return BOOLEAN_FALSE;
  }
  if ((RESULT_OK != variable_def_member_add(arr_def, 0, byte_def, ct))
      || (RESULT_OK != pfile_variable_alloc(pf,
          PFILE_VARIABLE_ALLOC_GLOBAL, name, arr_def, VARIABLE_NONE,
          &var))) {
    variable_def_free(arr_def);
    return BOOLEAN_FALSE;
  }
  *val = value_alloc(var);
  variable_release(var);
  return BOOLEAN_TRUE;
}

/* Render an integer operand (any width, signed or unsigned) as decimal
 * digits.  Constants fold at compile time; runtime values use ONE
 * per-site scratch array whose loop state lives at fixed constant
 * offsets (proc-temp slots all alias one storage cell, so loop-carried
 * state must live in real variables):
 *
 *   [0 .. maxdig-1]            output: '-' at [0] when negative,
 *                              digits after it
 *   [maxdig .. 2*maxdig-1]     digits, extracted LSB-first
 *   [2*maxdig .. +sz-1]        magnitude working copy (UNSIGNED def --
 *                              a fresh def; flags_change on the live
 *                              operand def would hollow it)
 *   then len, j, k (index-size), d, ch, neg (1 byte each)
 *
 * Returns the scratch array as the chain item with its runtime length
 * in *len_out; VALUE_NONE for non-integer operands (floats: 2d). */
static value_t jal_string_number_source_emit_ex(pfile_t *pf, value_t v,
    value_t *len_out, unsigned base, unsigned pad)
{
  static unsigned   num_no;
  char              name[_STRING_NUMBUF_NAME_SZ];
  variable_def_t    def;
  variable_def_t    udef;
  variable_sz_t     sz;
  variable_sz_t     isz;
  unsigned          maxdig;
  unsigned          ofs_tmpv;
  unsigned          ofs_len;
  unsigned          ofs_j;
  unsigned          ofs_k;
  unsigned          ofs_d;
  unsigned          ofs_ch;
  unsigned          ofs_neg;
  unsigned          total;
  variable_const_t  cn;
  unsigned          neg;
  boolean_t         is_signed;
  value_t           scratch;
  value_t           tmpv;
  value_t           len_v;
  value_t           j_v;
  value_t           k_v;
  value_t           d_v;
  value_t           ch_v;
  value_t           neg_v;
  value_t           ten;
  value_t           one;
  value_t           c45;
  value_t           c48;
  value_t           zero;
  value_t           nine;
  value_t           c39;
  value_t           padv;
  label_t           lbl_dg;
  label_t           lbl_pad;
  label_t           lbl_padend;
  label_t           lbl1;
  label_t           lbl2;
  label_t           lbl_sgn;
  label_t           lbl_nm;
  value_t           elem;
  value_t           item;
  value_t           t;
  flag_t            warn_saved;

  warn_saved = 0;
  scratch = VALUE_NONE;
  tmpv = VALUE_NONE;
  len_v = VALUE_NONE;
  j_v = VALUE_NONE;
  k_v = VALUE_NONE;
  d_v = VALUE_NONE;
  ch_v = VALUE_NONE;
  neg_v = VALUE_NONE;
  nine = VALUE_NONE;
  c39 = VALUE_NONE;
  padv = VALUE_NONE;
  lbl_dg = LABEL_NONE;
  lbl_pad = LABEL_NONE;
  lbl_padend = LABEL_NONE;
  ten = VALUE_NONE;
  one = VALUE_NONE;
  c45 = VALUE_NONE;
  c48 = VALUE_NONE;
  zero = VALUE_NONE;
  lbl1 = LABEL_NONE;
  lbl2 = LABEL_NONE;
  lbl_sgn = LABEL_NONE;
  lbl_nm = LABEL_NONE;
  elem = VALUE_NONE;
  item = VALUE_NONE;
  t = VALUE_NONE;

  /* compile-time: constants render to a decimal const string */
  if (value_is_const(v)) {
    if (VARIABLE_DEF_TYPE_FLOAT == value_type_get(v)) {
      item = jal_string_float_const_source_emit(pf,
          value_const_float_get(v));
      if (item) {
        *len_out = VALUE_NONE;
      }
      return item;
    }
    cn = value_const_get(v);
    neg = 0U;
    if (value_is_signed(v)
        && (0 != (cn >> (VARIABLE_CONST_BIT_CT - 1)))) {
      cn = (~cn) + 1U;   /* magnitude of the two's-complement pattern */
      neg = 1U;
    }
    if ((10U != base) || pad) {
      variable_sz_t msz;
      value_t       mitem;

      msz = 1;
      while ((msz < 8U) && (0U != (cn >> (8U * (unsigned) msz)))) {
        msz++;
      }
      mitem = jal_string_const_int_text(pf, cn, neg, msz, base, pad);
      if (mitem) {
        *len_out = VALUE_NONE;
        return mitem;
      }
    }
    item = jal_string_number_const_source_emit(pf, cn, neg);
    if (item) {
      *len_out = VALUE_NONE;
    }
    return item;
  }

  def = value_def_get(v);
  if (def && (VARIABLE_DEF_TYPE_FLOAT == variable_def_type_get(def))) {
    return jal_string_float_runtime_source_emit(pf, len_out, v);
  }
  if (!def || (VARIABLE_DEF_TYPE_INTEGER != variable_def_type_get(def))
      || variable_def_flag_test(def, VARIABLE_DEF_FLAG_BIT)) {
    return VALUE_NONE;
  }
  sz = variable_def_sz_get(def);
  if ((sz < 1) || (sz > 16)) {
    return VALUE_NONE;
  }
  is_signed = variable_def_flag_test(def, VARIABLE_DEF_FLAG_SIGNED);
  maxdig = jal_string_num_dig_max(sz);
  isz = jal_string_current_index_size_get(pf);
  ofs_tmpv = 2 * maxdig;
  ofs_len = ofs_tmpv + sz;
  ofs_j = ofs_len + isz;
  ofs_k = ofs_j + isz;
  ofs_d = ofs_k + isz;
  ofs_ch = ofs_d + 1;
  ofs_neg = ofs_ch + 1;
  total = ofs_neg + 1;

  /* the reinterpret copy (unsigned tmpv = signed v) and the digit
   * clamps are compiler-internal lowering: suspend the conversion /
   * truncation warnings for this emitter and restore them after */
  warn_saved = pfile_flag_test(pf, PFILE_FLAG_WARN_CONVERSION)
    ? PFILE_FLAG_WARN_CONVERSION : 0UL;
  warn_saved |= pfile_flag_test(pf, PFILE_FLAG_WARN_TRUNCATE)
    ? PFILE_FLAG_WARN_TRUNCATE : 0UL;
  /* flag_change keeps bits in mask: clear = mask without the warn
   * bits, restore = OR the saved bits back over a keep-everything mask */
  pfile_flag_change(pf,
      ~(PFILE_FLAG_WARN_CONVERSION | PFILE_FLAG_WARN_TRUNCATE), 0);

  sprintf(name, "_string_num%u", num_no);
  num_no++;
  if (!jal_string_num_scratch_emit(pf, name, (variable_ct_t) total,
      &scratch)) {
    pfile_flag_change(pf, ~(flag_t) 0, warn_saved);
    return VALUE_NONE;
  }

  /* scalar slices at fixed constant offsets; tmpv is a FRESH unsigned
   * def of the same size (never the operand's def) */
  udef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
      VARIABLE_DEF_FLAG_NONE, sz);
  tmpv = value_clone(scratch);
  len_v = value_clone(scratch);
  j_v = value_clone(scratch);
  k_v = value_clone(scratch);
  d_v = value_clone(scratch);
  ch_v = value_clone(scratch);
  neg_v = value_clone(scratch);
  if (tmpv) {
    value_def_set(tmpv, udef);
    value_baseofs_set(tmpv, jal_string_index_const_get(pf, ofs_tmpv));
  }
  if (len_v) {
    value_def_set(len_v, jal_string_index_def_alloc(pf,
        VARIABLE_DEF_FLAG_NONE));
    value_baseofs_set(len_v, jal_string_index_const_get(pf, ofs_len));
  }
  if (j_v) {
    value_def_set(j_v, jal_string_index_def_alloc(pf,
        VARIABLE_DEF_FLAG_NONE));
    value_baseofs_set(j_v, jal_string_index_const_get(pf, ofs_j));
  }
  if (k_v) {
    value_def_set(k_v, jal_string_index_def_alloc(pf,
        VARIABLE_DEF_FLAG_NONE));
    value_baseofs_set(k_v, jal_string_index_const_get(pf, ofs_k));
  }
  if (d_v) {
    value_def_set(d_v, jal_string_byte_def_alloc(
        VARIABLE_DEF_FLAG_NONE));
    value_baseofs_set(d_v, jal_string_index_const_get(pf, ofs_d));
  }
  if (ch_v) {
    value_def_set(ch_v, jal_string_byte_def_alloc(
        VARIABLE_DEF_FLAG_NONE));
    value_baseofs_set(ch_v, jal_string_index_const_get(pf, ofs_ch));
  }
  if (neg_v) {
    value_def_set(neg_v, jal_string_byte_def_alloc(
        VARIABLE_DEF_FLAG_NONE));
    value_baseofs_set(neg_v, jal_string_index_const_get(pf, ofs_neg));
  }
  /* index-sized constants: UNIVERSAL (16-byte) consts would route the
   * loop arithmetic through the wide ALU, whose runtime-indexed
   * destinations the ESP32 back end rejects */
  ten = jal_string_index_const_get(pf, (10U == base) ? 10U : base);
  one = jal_string_index_const_get(pf, 1);
  c45 = jal_string_index_const_get(pf, '-');
  c48 = jal_string_index_const_get(pf, '0');
  zero = jal_string_index_const_get(pf, 0);
  if (16U == base) {
    nine = jal_string_index_const_get(pf, 9);
    c39 = jal_string_index_const_get(pf, 39);
    lbl_dg = pfile_label_alloc(pf, 0);
  }
  if (pad) {
    padv = jal_string_index_const_get(pf, pad);
    lbl_pad = pfile_label_alloc(pf, 0);
    lbl_padend = pfile_label_alloc(pf, 0);
  }
  lbl1 = pfile_label_alloc(pf, 0);
  lbl2 = pfile_label_alloc(pf, 0);
  lbl_sgn = pfile_label_alloc(pf, 0);
  lbl_nm = pfile_label_alloc(pf, 0);
  if (!udef || !tmpv || !len_v || !j_v || !k_v || !d_v || !ch_v
      || !neg_v || !ten || !one || !c45 || !c48 || !zero
      || ((16U == base) && (!nine || !c39 || (LABEL_NONE == lbl_dg)))
      || (pad && (!padv || (LABEL_NONE == lbl_pad)
          || (LABEL_NONE == lbl_padend)))
      || (LABEL_NONE == lbl1) || (LABEL_NONE == lbl2)
      || (LABEL_NONE == lbl_sgn) || (LABEL_NONE == lbl_nm)) {
    goto numfail;
  }

  /* neg = 0; tmpv = v (bit copy); if signed & v < 0:
   *     neg = 1; tmpv = 0 - tmpv (unsigned; INT_MIN exact) */
  jal_string_assign_value(pf, neg_v, zero);
  jal_string_assign_value(pf, tmpv, v);
  if (is_signed) {
    /* branch over the negate block when v >= 0; the zero matches v's
     * signedness so the compare does not warn */
    value_t zero_s;
    variable_def_t zdef;

    zdef = variable_def_dup(def);
    zero_s = zdef ? pfile_constant_get(pf, 0, zdef) : VALUE_NONE;
    if (!zero_s) {
      goto numfail;
    }
    jal_string_branch_if_value_cmp(pf, OPERATOR_LT, v, zero_s,
        CMD_BRANCHCOND_FALSE, lbl_sgn);
    value_release(zero_s);
    jal_string_assign_value(pf, neg_v, one);
    t = VALUE_NONE;
    pfile_cmd_op_add(pf, OPERATOR_SUB, &t, zero, tmpv);
    jal_string_assign_value(pf, tmpv, t);
    value_release(t);
    pfile_cmd_label_add(pf, lbl_sgn);
  }
  jal_string_assign_value(pf, len_v, zero);

  /* digit extraction, LSB-first into scratch[maxdig + len] */
  pfile_cmd_label_add(pf, lbl1);
  t = VALUE_NONE;
  pfile_cmd_op_add(pf, OPERATOR_MOD, &t, tmpv, ten);
  jal_string_assign_value(pf, d_v, t);      /* clamp to 1 byte */
  value_release(t);
  t = VALUE_NONE;
  pfile_cmd_op_add(pf, OPERATOR_DIV, &t, tmpv, ten);
  jal_string_assign_value(pf, tmpv, t);
  value_release(t);
  t = VALUE_NONE;
  pfile_cmd_op_add(pf, OPERATOR_ADD, &t, d_v, c48);
  jal_string_assign_value(pf, ch_v, t);     /* clamp to 1 byte */
  value_release(t);
  if (16U == base) {
    /* hex digit: d in 10..15 renders 'a'..'f' (ch += 39 when d > 9) */
    jal_string_branch_if_value_cmp(pf, OPERATOR_LE, d_v, nine,
        CMD_BRANCHCOND_TRUE, lbl_dg);
    t = VALUE_NONE;
    pfile_cmd_op_add(pf, OPERATOR_ADD, &t, ch_v, c39);
    jal_string_assign_value(pf, ch_v, t);
    value_release(t);
    pfile_cmd_label_add(pf, lbl_dg);
  }
  {
    value_t byte_ofs;

    byte_ofs = jal_string_add_const(pf, len_v, maxdig);
    elem = jal_string_index_byte_lvalue_get(pf, scratch, byte_ofs);
    value_release(byte_ofs);
    if (!elem) {
      goto numfail;
    }
    jal_string_assign_value(pf, elem, ch_v);
    value_release(elem);
    elem = VALUE_NONE;
  }
  t = VALUE_NONE;
  pfile_cmd_op_add(pf, OPERATOR_ADD, &t, len_v, one);
  jal_string_assign_value(pf, len_v, t);
  value_release(t);
  jal_string_branch_if_value_cmp(pf, OPERATOR_NE, tmpv, zero,
      CMD_BRANCHCOND_TRUE, lbl1);

  if (pad) {
    /* zero-fill to the pad minimum: while (len < pad) digit[len] = '0' */
    pfile_cmd_label_add(pf, lbl_pad);
    jal_string_branch_if_value_cmp(pf, OPERATOR_GE, len_v, padv,
        CMD_BRANCHCOND_TRUE, lbl_padend);
    {
      value_t byte_ofs;

      byte_ofs = jal_string_add_const(pf, len_v, maxdig);
      elem = jal_string_index_byte_lvalue_get(pf, scratch, byte_ofs);
      value_release(byte_ofs);
      if (!elem) {
        goto numfail;
      }
      jal_string_assign_value(pf, elem, c48);
      value_release(elem);
      elem = VALUE_NONE;
    }
    t = VALUE_NONE;
    pfile_cmd_op_add(pf, OPERATOR_ADD, &t, len_v, one);
    jal_string_assign_value(pf, len_v, t);
    value_release(t);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        lbl_pad, VALUE_NONE, VALUE_NONE, 0);
    pfile_cmd_label_add(pf, lbl_padend);
  }

  /* '-' at [0] when negative (digits land at [neg..]) */
  if (is_signed) {
    jal_string_branch_if_value_cmp(pf, OPERATOR_EQ, neg_v, zero,
        CMD_BRANCHCOND_TRUE, lbl_nm);
    elem = jal_string_index_byte_lvalue_get(pf, scratch, zero);
    if (!elem) {
      goto numfail;
    }
    jal_string_assign_value(pf, elem, c45);
    value_release(elem);
    elem = VALUE_NONE;
    pfile_cmd_label_add(pf, lbl_nm);
  }

  /* reverse scratch[maxdig + k] -> scratch[j + neg] */
  jal_string_assign_value(pf, j_v, zero);
  pfile_cmd_label_add(pf, lbl2);
  t = VALUE_NONE;
  pfile_cmd_op_add(pf, OPERATOR_SUB, &t, len_v, j_v);
  jal_string_assign_value(pf, k_v, t);
  value_release(t);
  t = VALUE_NONE;
  pfile_cmd_op_add(pf, OPERATOR_SUB, &t, k_v, one);
  jal_string_assign_value(pf, k_v, t);
  value_release(t);
  {
    value_t byte_ofs;
    value_t csrc;
    value_t dst_ofs;

    byte_ofs = jal_string_add_const(pf, k_v, maxdig);
    csrc = jal_string_source_byte_get(pf, scratch, byte_ofs);
    value_release(byte_ofs);
    dst_ofs = VALUE_NONE;
    pfile_cmd_op_add(pf, OPERATOR_ADD, &dst_ofs, j_v, neg_v);
    elem = jal_string_index_byte_lvalue_get(pf, scratch, dst_ofs);
    value_release(dst_ofs);
    if (!elem || !csrc) {
      if (csrc) {
        value_release(csrc);
      }
      goto numfail;
    }
    jal_string_assign_value(pf, elem, csrc);
    value_release(csrc);
    value_release(elem);
    elem = VALUE_NONE;
  }
  t = VALUE_NONE;
  pfile_cmd_op_add(pf, OPERATOR_ADD, &t, j_v, one);
  jal_string_assign_value(pf, j_v, t);
  value_release(t);
  jal_string_branch_if_value_cmp(pf, OPERATOR_LT, j_v, len_v,
      CMD_BRANCHCOND_TRUE, lbl2);

  /* len += neg; the item is the scratch array itself */
  if (is_signed) {
    t = VALUE_NONE;
    pfile_cmd_op_add(pf, OPERATOR_ADD, &t, len_v, neg_v);
    jal_string_assign_value(pf, len_v, t);
    value_release(t);
  }
  item = value_clone(scratch);
  *len_out = value_clone(len_v);
  value_release(scratch);
  value_release(tmpv);
  value_release(len_v);
  value_release(j_v);
  value_release(k_v);
  value_release(d_v);
  value_release(ch_v);
  value_release(neg_v);
  value_release(ten);
  value_release(one);
  value_release(c45);
  value_release(c48);
  value_release(zero);
  label_release(lbl1);
  label_release(lbl2);
  label_release(lbl_sgn);
  label_release(lbl_nm);
  if (LABEL_NONE != lbl_dg) {
    label_release(lbl_dg);
  }
  if (LABEL_NONE != lbl_pad) {
    label_release(lbl_pad);
  }
  if (LABEL_NONE != lbl_padend) {
    label_release(lbl_padend);
  }
  pfile_flag_change(pf, ~(flag_t) 0, warn_saved);
  return item;

numfail:
  if (scratch) {
    value_release(scratch);
  }
  if (tmpv) {
    value_release(tmpv);
  }
  if (len_v) {
    value_release(len_v);
  }
  if (j_v) {
    value_release(j_v);
  }
  if (k_v) {
    value_release(k_v);
  }
  if (d_v) {
    value_release(d_v);
  }
  if (ch_v) {
    value_release(ch_v);
  }
  if (neg_v) {
    value_release(neg_v);
  }
  if (ten) {
    value_release(ten);
  }
  if (one) {
    value_release(one);
  }
  if (c45) {
    value_release(c45);
  }
  if (c48) {
    value_release(c48);
  }
  if (zero) {
    value_release(zero);
  }
  if (nine) {
    value_release(nine);
  }
  if (c39) {
    value_release(c39);
  }
  if (padv) {
    value_release(padv);
  }
  if (LABEL_NONE != lbl_dg) {
    label_release(lbl_dg);
  }
  if (LABEL_NONE != lbl_pad) {
    label_release(lbl_pad);
  }
  if (LABEL_NONE != lbl_padend) {
    label_release(lbl_padend);
  }
  if (LABEL_NONE != lbl1) {
    label_release(lbl1);
  }
  if (LABEL_NONE != lbl2) {
    label_release(lbl2);
  }
  if (LABEL_NONE != lbl_sgn) {
    label_release(lbl_sgn);
  }
  if (LABEL_NONE != lbl_nm) {
    label_release(lbl_nm);
  }
  pfile_flag_change(pf, ~(flag_t) 0, warn_saved);
  return VALUE_NONE;
}

/* General expression position (stage 1 of the generalized `&` plan):
 * `first` is an already-parsed string source; consume further
 * `& operand` tokens and evaluate the whole chain.  An all-const chain
 * folds to one const text (no heap); otherwise the result is a
 * compiler-generated heap temp which behaves like any `var string`
 * value (comparison operands, procedure arguments, ...).  Takes
 * ownership of `first`; the caller must not release it.  Returns the
 * locked value, or VALUE_NONE on error. */

/* All-const chain: build one const text from the item bytes.  Returns a
 * value owned by the caller, or VALUE_NONE when any item is runtime (the
 * caller then uses the fixed/heap path).  Every const item is an array
 * with data; the length is the effective text count, so zero padding is
 * not copied. */
static value_t jal_string_chain_fold(pfile_t *pf, value_t *items,
    value_t *lens, size_t item_ct)
{
  char    *buf;
  size_t   total;
  size_t   ofs;
  size_t   ii;
  value_t  folded;

  total = 0;
  for (ii = 0; ii < item_ct; ii++) {
    if (!value_is_const(items[ii]) || !value_is_const(lens[ii])) {
      return VALUE_NONE;
    }
    total += (size_t) value_const_get(lens[ii]);
  }
  buf = MALLOC(total ? total : 1U);
  if (!buf) {
    pfile_log_syserr(pf, ENOMEM);
    return VALUE_NONE;
  }
  ofs = 0;
  for (ii = 0; ii < item_ct; ii++) {
    variable_t           var;
    const unsigned char *data;
    size_t               len;
    size_t               ct;

    len = (size_t) value_const_get(lens[ii]);
    var = value_variable_get(items[ii]);
    data = var ? (const unsigned char *) variable_data_get(var) : 0;
    ct = (size_t) value_ct_get(items[ii]);
    if (!data || (len > ct)) {
      FREE(buf);
      return VALUE_NONE;
    }
    memcpy(buf + ofs, data, len);
    ofs += len;
  }
  folded = jal_string_text_const(pf, "chain", buf, (unsigned) total);
  FREE(buf);
  return folded;
}

/* The result kind promotion for a concatenation (the design's §5):
 *   all const                -> one const text (fold)
 *   any dynamic/pointer item -> dynamic heap cell
 *   otherwise                -> fixed cell, capacity = sum of the operands'
 * Returns a value owned by the caller, or VALUE_NONE on allocation
 * failure.  `lens` are the effective text lengths (used by the heap copy). */
static value_t jal_string_concat_values_emit(pfile_t *pf, value_t *items,
    value_t *lens, size_t item_ct)
{
  value_t        result;
  variable_sz_t  cap;
  boolean_t      dynamic;
  size_t         ii;

  result = jal_string_chain_fold(pf, items, lens, item_ct);
  if (result) {
    return result;
  }
  dynamic = BOOLEAN_FALSE;
  cap = 0;
  for (ii = 0; ii < item_ct; ii++) {
    if (jal_string_is_dynamic(items[ii]) || jal_string_pointer_is(items[ii])) {
      dynamic = BOOLEAN_TRUE;
    } else if (value_is_const(items[ii])) {
      cap += (variable_sz_t) jal_string_const_text_len_get(items[ii]);
    } else {
      cap += (variable_sz_t) value_ct_get(items[ii]);
    }
  }
  if (!dynamic && (cap <= 255U)) {
    result = jal_string_fixed_cell_get(pf, cap ? cap : 1U, "cat");
    if (result) {
      jal_string_fixed_concat_emit(pf, result, items, item_ct);
      return result;
    }
    return VALUE_NONE;
  }
  result = jal_string_chain_var_get(pf);
  if (result) {
    jal_string_concat_emit(pf, result, items, lens, item_ct);
  }
  return result;
}

value_t jal_string_concat_chain_emit(pfile_t *pf, value_t first)
{
  value_t  *items;
  value_t  *lens;
  size_t    item_ct;
  size_t    item_alloc;
  value_t   temp;
  boolean_t ok;

  /* Do not take the run-time-string gate up front: an all-constant chain
   * folds to a const text below and is legal on the 12-bit core.  A chain
   * that does not fold reaches the fixed/dynamic concat path, which takes
   * the gate. */
  items = 0;
  lens = 0;
  item_ct = 0;
  item_alloc = 0;
  temp = VALUE_NONE;
  ok = BOOLEAN_TRUE;
  do {
    value_t item;
    value_t len;

    if (0 == item_ct) {
      item = first;
    } else {
      item = jal_string_parse_operand(pf);
      if (!item) {
        ok = BOOLEAN_FALSE;
        break;
      }
    }
    jal_string_dynamic_dst_through_pointer_maybe(item);
    if (item_ct == item_alloc) {
      size_t new_alloc;
      value_t *new_items;
      value_t *new_lens;

      new_alloc = item_alloc ? item_alloc * 2 : 4;
      new_items = MALLOC(new_alloc * sizeof(*items));
      new_lens = MALLOC(new_alloc * sizeof(*lens));
      if (!new_items || !new_lens) {
        pfile_log_syserr(pf, ENOMEM);
        FREE(new_items);
        FREE(new_lens);
        if (0 == item_ct) {
          value_release(item);
        }
        ok = BOOLEAN_FALSE;
        break;
      }
      if (item_ct) {
        memcpy(new_items, items, item_ct * sizeof(*items));
        memcpy(new_lens, lens, item_ct * sizeof(*lens));
      }
      FREE(items);
      FREE(lens);
      items = new_items;
      lens = new_lens;
      item_alloc = new_alloc;
    }
    item = jal_string_chain_item_resolve(pf, item, &len);
    if (!item) {
      ok = BOOLEAN_FALSE;
      break;
    }
    items[item_ct] = item;
    lens[item_ct] = len;
    item_ct++;
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "&")) {
      pf_token_get(pf, PF_TOKEN_NEXT);
    } else {
      break;
    }
  } while (BOOLEAN_TRUE);

  if (ok && item_ct) {
    temp = jal_string_concat_values_emit(pf, items, lens, item_ct);
    if (temp) {
      value_lock(temp);
    } else {
      pfile_log_syserr(pf, ENOMEM);
      ok = BOOLEAN_FALSE;
    }
  }
  while (item_ct) {
    item_ct--;
    value_release(lens[item_ct]);
    value_release(items[item_ct]);
  }
  FREE(lens);
  FREE(items);
  if (!ok) {
    temp = VALUE_NONE;
  }
  return temp;
}

/* Operator-time `&` (pfile_cmd_op_add): the parser reaches here when the
 * left operand did not start an eager chain, i.e. a numeric first operand
 * (`5 & s`).  If either operand is a string the operator is a
 * concatenation; otherwise return VALUE_NONE and the numeric AND runs.
 * Returns a value owned by the caller. */
value_t jal_string_expr_concat_emit(pfile_t *pf, value_t left, value_t right)
{
  value_t items[2];
  value_t lens[2];
  value_t result;
  value_t clone;
  size_t  ii;

  if (!jal_string_is_source(left) && !jal_string_is_source(right)) {
    return VALUE_NONE;
  }
  items[0] = VALUE_NONE;
  items[1] = VALUE_NONE;
  lens[0] = VALUE_NONE;
  lens[1] = VALUE_NONE;
  clone = value_clone(left);
  if (clone) {
    items[0] = jal_string_chain_item_resolve(pf, clone, &lens[0]);
  }
  clone = value_clone(right);
  if (clone) {
    items[1] = jal_string_chain_item_resolve(pf, clone, &lens[1]);
  }
  result = VALUE_NONE;
  if (items[0] && items[1]) {
    result = jal_string_concat_values_emit(pf, items, lens, 2);
  }
  for (ii = 0; ii < 2; ii++) {
    value_release(lens[ii]);
    value_release(items[ii]);
  }
  return result;
}

/* Effective text length of one string source as a value:
 *   heap dynamic / string pointer -> handle length field (runtime);
 *   const text                   -> first zero within the array (compile time);
 *   fixed variable               -> runtime scan to the first zero byte,
 *                                   capped at the capacity.
 * This is the one length rule for chains, relations and both concat
 * destinations; using the array count for the const/fixed kinds copies the
 * zero padding as if it were text (the D1-D3 defects in
 * docs/designs/string_promotion_20261210.md). */
/* 12-bit direct fixed string: the effective text length is the first zero
 * byte, or the capacity.  There is no indirect addressing, so the scan is
 * emitted as one check per constant position. */
static value_t jal_string_12bit_fixed_text_len_emit(pfile_t *pf,
    value_t src)
{
  variable_const_t cap;
  size_t           ct;
  size_t           ii;
  label_t          done_lbl;
  label_t         *found;
  value_t          len;
  value_t          capv;
  value_t          zero;
  value_t          pos;
  value_t          byte;
  value_t          test;

  cap = (variable_const_t) value_ct_get(src);
  ct = (size_t) cap;
  done_lbl = pfile_label_alloc(pf, 0);
  len = jal_string_temp_index_get(pf);
  capv = jal_string_index_const_get(pf, cap);
  zero = jal_string_const_get(pf, 0);
  test = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1);
  found = 0;
  if (!len || !capv || !test) {
    value_release(len);
    value_release(capv);
    value_release(zero);
    value_release(test);
    label_release(done_lbl);
    return VALUE_NONE;
  }
  jal_string_assign_value(pf, len, capv);
  if (ct) {
    found = MALLOC(ct * sizeof(*found));
    if (!found) {
      pfile_log_syserr(pf, ENOMEM);
    }
  }
  if (found) {
    for (ii = 0; ii < ct; ii++) {
      found[ii] = pfile_label_alloc(pf, 0);
    }
    for (ii = 0; ii < ct; ii++) {
      pos = jal_string_index_const_get(pf, (variable_const_t) ii);
      byte = jal_string_array_elem_get(pf, src, pos);
      if (byte) {
        jal_string_12bit_branch_if_cmp(pf, OPERATOR_EQ, byte, zero,
            found[ii], test);
        value_release(byte);
      }
      value_release(pos);
    }
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        done_lbl, VALUE_NONE, VALUE_NONE, 0);
    for (ii = 0; ii < ct; ii++) {
      pfile_cmd_label_add(pf, found[ii]);
      pos = jal_string_index_const_get(pf, (variable_const_t) ii);
      if (pos) {
        jal_string_assign_value(pf, len, pos);
        value_release(pos);
      }
      pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
          done_lbl, VALUE_NONE, VALUE_NONE, 0);
    }
    for (ii = 0; ii < ct; ii++) {
      label_release(found[ii]);
    }
    FREE(found);
  } else {
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        done_lbl, VALUE_NONE, VALUE_NONE, 0);
  }
  pfile_cmd_label_add(pf, done_lbl);
  if (zero) {
    value_release(zero);
  }
  if (capv) {
    value_release(capv);
  }
  value_release(test);
  label_release(done_lbl);
  return len;
}

static value_t jal_string_text_len_emit(pfile_t *pf, value_t src)
{
  label_t loop_lbl;
  label_t done_lbl;
  value_t  len;
  value_t  idx;
  value_t  one;
  value_t  zero;
  value_t  cap;
  value_t  byte;

  if (jal_string_is_dynamic(src) || jal_string_pointer_is(src)) {
    return jal_string_length_value_get(pf, src);
  }
  if (value_is_const(src)) {
    return jal_string_index_const_get(pf,
        jal_string_const_text_len_get(src));
  }
  if (jal_string_core_is_12bit(pf)) {
    if (jal_string_12bit_direct_fixed_p(src, BOOLEAN_FALSE)) {
      return jal_string_12bit_fixed_text_len_emit(pf, src);
    }
    jal_string_core_op_gate(pf);
    return jal_string_index_const_get(pf, value_ct_get(src));
  }
  loop_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);
  idx   = jal_string_temp_index_get(pf);
  len   = jal_string_temp_index_get(pf);
  one   = jal_string_const_get(pf, 1);
  zero  = jal_string_const_get(pf, 0);
  cap   = jal_string_index_const_get(pf, value_ct_get(src));
  byte  = VALUE_NONE;

  jal_string_assign_value(pf, idx, zero);
  pfile_cmd_label_add(pf, loop_lbl);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, idx, cap,
      CMD_BRANCHCOND_TRUE, done_lbl);
  byte = jal_string_array_elem_get(pf, src, idx);
  jal_string_branch_if_value_cmp(pf, OPERATOR_EQ, byte, zero,
      CMD_BRANCHCOND_TRUE, done_lbl);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &idx, idx, one);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      loop_lbl, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, done_lbl);
  jal_string_assign_value(pf, len, idx);

  value_release(byte);
  value_release(cap);
  value_release(zero);
  value_release(one);
  value_release(idx);
  label_release(done_lbl);
  label_release(loop_lbl);
  return len;
}

/* the fixed-destination copy paths keep the local name */
static value_t jal_string_fixed_operand_len_emit(pfile_t *pf, value_t src)
{
  return jal_string_text_len_emit(pf, src);
}

/* copy len bytes of src into dst at dst-base ofs */
static void jal_string_fixed_copy_at_emit(pfile_t *pf, value_t dst,
    value_t src, value_t len, value_t ofs)
{
  label_t loop_lbl;
  label_t done_lbl;
  value_t  idx;
  value_t  one;
  value_t  zero;
  value_t  dst_ofs;
  value_t  dst_byte;
  value_t  src_byte;

  loop_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);
  idx  = jal_string_temp_index_get(pf);
  one  = jal_string_const_get(pf, 1);
  zero = jal_string_const_get(pf, 0);
  dst_ofs = VALUE_NONE;
  dst_byte = VALUE_NONE;
  src_byte = VALUE_NONE;

  jal_string_assign_value(pf, idx, zero);
  pfile_cmd_label_add(pf, loop_lbl);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, idx, len,
      CMD_BRANCHCOND_TRUE, done_lbl);
  dst_ofs = jal_string_binary_emit(pf, OPERATOR_ADD, ofs, idx);
  dst_byte = jal_string_array_elem_get(pf, dst, dst_ofs);
  src_byte = jal_string_source_byte_get(pf, src, idx);
  jal_string_assign_value(pf, dst_byte, src_byte);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &idx, idx, one);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      loop_lbl, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, done_lbl);

  value_release(src_byte);
  value_release(dst_byte);
  value_release(dst_ofs);
  value_release(zero);
  value_release(one);
  value_release(idx);
  label_release(done_lbl);
  label_release(loop_lbl);
}

/* zero dst[from .. cap) */
static void jal_string_fixed_zero_fill_emit(pfile_t *pf, value_t dst,
    value_t from)
{
  label_t loop_lbl;
  label_t done_lbl;
  value_t  idx;
  value_t  one;
  value_t  zero;
  value_t  cap;
  value_t  dst_byte;

  loop_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);
  idx  = jal_string_temp_index_get(pf);
  one  = jal_string_const_get(pf, 1);
  zero = jal_string_const_get(pf, 0);
  cap  = jal_string_index_const_get(pf, value_ct_get(dst));
  dst_byte = VALUE_NONE;

  jal_string_assign_value(pf, idx, from);
  pfile_cmd_label_add(pf, loop_lbl);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, idx, cap,
      CMD_BRANCHCOND_TRUE, done_lbl);
  dst_byte = jal_string_array_elem_get(pf, dst, idx);
  jal_string_assign_value(pf, dst_byte, zero);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &idx, idx, one);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      loop_lbl, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, done_lbl);

  value_release(dst_byte);
  value_release(cap);
  value_release(zero);
  value_release(one);
  value_release(idx);
  label_release(done_lbl);
  label_release(loop_lbl);
}

/* dst = src (single operand). Effective length semantics; a source longer
 * than the capacity copies only N bytes and sets _string_error OVERFLOW. */
static void jal_string_fixed_assignment_emit(pfile_t *pf, value_t dst,
    value_t src)
{
  label_t ok_lbl;
  value_t  len;
  value_t  cap;
  value_t  err;
  value_t  zero;
  value_t  overflow;

  if (!jal_string_fixed_runtime_ensure(pf)) {
    return;
  }
  ok_lbl = pfile_label_alloc(pf, 0);
  len  = jal_string_fixed_operand_len_emit(pf, src);
  cap  = jal_string_index_const_get(pf, value_ct_get(dst));
  err  = jal_string_named_value_get(pf, _STRING_ERROR_NAME);
  zero = jal_string_const_get(pf, _STRING_ERROR_NONE);
  overflow = jal_string_const_get(pf, _STRING_ERROR_OVERFLOW);

  jal_string_assign_value(pf, err, zero);
  if (value_is_const(len)) {
    /* compile-time fit decision: no runtime guard (avoids folded always-true
     * compare); constant overflow reports without copying */
    if (value_const_get(len) > (variable_const_t) value_const_get(cap)) {
      jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
      _STRING_ERROR_OVERFLOW);
      value_release(len);
      len = cap;
      cap = VALUE_NONE;
    }
  } else {
    jal_string_branch_if_value_cmp(pf, OPERATOR_LE, len, cap,
        CMD_BRANCHCOND_TRUE, ok_lbl);
    jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
      _STRING_ERROR_OVERFLOW);
    jal_string_assign_value(pf, len, cap);
    pfile_cmd_label_add(pf, ok_lbl);
  }
  jal_string_fixed_copy_at_emit(pf, dst, src, len,
    jal_string_const_get(pf, 0));
  jal_string_fixed_zero_fill_emit(pf, dst, len);

  value_release(overflow);
  value_release(zero);
  value_release(err);
  value_release(cap);
  value_release(len);
  label_release(ok_lbl);
}

/* 12-bit direct fixed-string copy: `len` is the (clamped) text length and
 * every destination position is a compile-time address.  Positions at or
 * past `len` take the shared zero chain. */
static void jal_string_12bit_copy_with_len_emit(pfile_t *pf, value_t dst,
    value_t src, value_t len)
{
  variable_const_t dst_cap;
  variable_const_t src_cap;
  size_t           dst_ct;
  size_t           copy_ct;
  size_t           ii;
  label_t          done_lbl;
  label_t         *zero_labels;
  value_t          zero;
  value_t          pos;
  value_t          src_byte;
  value_t          dst_byte;
  value_t          test;

  dst_cap = (variable_const_t) value_ct_get(dst);
  src_cap = (variable_const_t) value_ct_get(src);
  dst_ct = (size_t) dst_cap;
  copy_ct = (dst_ct < (size_t) src_cap) ? dst_ct : (size_t) src_cap;
  done_lbl = pfile_label_alloc(pf, 0);
  zero = jal_string_const_get(pf, 0);
  test = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1);
  zero_labels = 0;
  if (!test) {
    if (zero) {
      value_release(zero);
    }
    label_release(done_lbl);
    return;
  }
  if (dst_ct) {
    zero_labels = MALLOC(dst_ct * sizeof(*zero_labels));
    if (!zero_labels) {
      pfile_log_syserr(pf, ENOMEM);
    }
  }
  if (dst_ct && !zero_labels) {
    value_release(test);
    if (zero) {
      value_release(zero);
    }
    label_release(done_lbl);
    return;
  }
  for (ii = 0; ii < dst_ct; ii++) {
    zero_labels[ii] = pfile_label_alloc(pf, 0);
  }
  for (ii = 0; ii < copy_ct; ii++) {
    pos = jal_string_index_const_get(pf, (variable_const_t) ii);
    jal_string_12bit_branch_if_cmp(pf, OPERATOR_LE, len, pos,
        zero_labels[ii], test);
    src_byte = jal_string_array_elem_get(pf, src, pos);
    dst_byte = jal_string_array_elem_get(pf, dst, pos);
    if (src_byte && dst_byte) {
      jal_string_assign_value(pf, dst_byte, src_byte);
    }
    value_release(dst_byte);
    value_release(src_byte);
    value_release(pos);
  }
  if (copy_ct < dst_ct) {
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        zero_labels[copy_ct], VALUE_NONE, VALUE_NONE, 0);
  } else {
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        done_lbl, VALUE_NONE, VALUE_NONE, 0);
  }
  for (ii = 0; ii < dst_ct; ii++) {
    pfile_cmd_label_add(pf, zero_labels[ii]);
    pos = jal_string_index_const_get(pf, (variable_const_t) ii);
    dst_byte = jal_string_array_elem_get(pf, dst, pos);
    if (dst_byte && zero) {
      jal_string_assign_value(pf, dst_byte, zero);
    }
    value_release(dst_byte);
    value_release(pos);
  }
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, done_lbl);
  for (ii = 0; ii < dst_ct; ii++) {
    label_release(zero_labels[ii]);
  }
  if (zero_labels) {
    FREE(zero_labels);
  }
  value_release(test);
  if (zero) {
    value_release(zero);
  }
  label_release(done_lbl);
}

/* 12-bit direct fixed-string assignment.  The source may be const (the text
 * and its fit are decided at compile time) or a fixed variable (the text is
 * scanned at run time).  Assignment semantics are the generic fixed-string
 * ones: copy what fits and set _string_error OVERFLOW when the source text is
 * longer than the destination capacity. */
static void jal_string_12bit_fixed_assignment_emit(pfile_t *pf, value_t dst,
    value_t src)
{
  variable_const_t dst_cap;
  variable_ct_t    src_len;
  size_t           copy_ct;
  size_t           ii;
  value_t          err;
  value_t          zero;
  value_t          cap;
  value_t          len;
  value_t          idx;
  value_t          test;
  value_t          src_byte;
  value_t          dst_byte;
  label_t          ok_lbl;

  if (!jal_string_12bit_direct_fixed_p(dst, BOOLEAN_TRUE)
      || !jal_string_12bit_direct_fixed_p(src, BOOLEAN_FALSE)) {
    jal_string_core_op_gate(pf);
    return;
  }
  if (!jal_string_fixed_runtime_ensure_direct(pf)) {
    return;
  }
  dst_cap = (variable_const_t) value_ct_get(dst);
  err = jal_string_named_value_get(pf, _STRING_ERROR_NAME);
  zero = jal_string_const_get(pf, _STRING_ERROR_NONE);
  cap = VALUE_NONE;
  len = VALUE_NONE;
  idx = VALUE_NONE;
  test = VALUE_NONE;
  src_byte = VALUE_NONE;
  dst_byte = VALUE_NONE;
  ok_lbl = LABEL_NONE;
  if (!err || !zero) {
    value_release(err);
    value_release(zero);
    return;
  }
  jal_string_assign_value(pf, err, zero);
  if (value_is_const(src)) {
    src_len = jal_string_const_text_len_get(src);
    if ((variable_const_t) src_len > dst_cap) {
      jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
          _STRING_ERROR_OVERFLOW);
      copy_ct = (size_t) dst_cap;
    } else {
      copy_ct = (size_t) src_len;
    }
    for (ii = 0; ii < copy_ct; ii++) {
      src_byte = jal_string_12bit_direct_byte_get(pf, src, ii);
      idx = jal_string_index_const_get(pf, (variable_const_t) ii);
      dst_byte = jal_string_array_elem_get(pf, dst, idx);
      if (src_byte && dst_byte) {
        jal_string_assign_value(pf, dst_byte, src_byte);
      }
      value_release(dst_byte);
      value_release(src_byte);
      value_release(idx);
    }
    for (ii = copy_ct; ii < (size_t) dst_cap; ii++) {
      idx = jal_string_index_const_get(pf, (variable_const_t) ii);
      dst_byte = jal_string_array_elem_get(pf, dst, idx);
      if (dst_byte) {
        jal_string_assign_value(pf, dst_byte, zero);
      }
      value_release(dst_byte);
      value_release(idx);
    }
  } else {
    len = jal_string_12bit_fixed_text_len_emit(pf, src);
    cap = jal_string_index_const_get(pf, dst_cap);
    if (!len || !cap) {
      value_release(cap);
      value_release(len);
      value_release(zero);
      value_release(err);
      return;
    }
    test = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1);
    if (!test) {
      value_release(cap);
      value_release(len);
      value_release(zero);
      value_release(err);
      return;
    }
    ok_lbl = pfile_label_alloc(pf, 0);
    jal_string_12bit_branch_if_cmp(pf, OPERATOR_LE, len, cap, ok_lbl, test);
    jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
        _STRING_ERROR_OVERFLOW);
    jal_string_assign_value(pf, len, cap);
    pfile_cmd_label_add(pf, ok_lbl);
    jal_string_12bit_copy_with_len_emit(pf, dst, src, len);
    label_release(ok_lbl);
    value_release(test);
    value_release(cap);
    value_release(len);
  }
  value_release(zero);
  value_release(err);
}

/* Declaration/initializer store: a fixed destination uses the fixed copy
 * (text length, zero fill), a dynamic one the handle assign.  A CONST
 * source is left to the caller's aggregate assign: that copy is emitted
 * with the back end's const-table addressing (a front-end element walk
 * would need a lookup label an unnamed initializer constant does not
 * have).  Returns TRUE when the store was lowered here. */
boolean_t jal_string_initializer_store_emit(pfile_t *pf, value_t dst,
    value_t src)
{
  if (jal_string_is_dynamic(dst)) {
    return jal_string_assignment_emit(pf, dst, src);
  }
  if (value_is_const(src)) {
    /* fixed destination: let the caller's aggregate assign copy the const
     * data (the back end's const-table addressing) */
    return BOOLEAN_FALSE;
  }
  if (jal_string_is_fixed(dst)) {
    if (jal_string_core_is_12bit(pf)
        && jal_string_12bit_direct_fixed_p(dst, BOOLEAN_TRUE)
        && jal_string_12bit_direct_fixed_p(src, BOOLEAN_FALSE)) {
      jal_string_12bit_fixed_assignment_emit(pf, dst, src);
    } else {
      jal_string_fixed_assignment_emit(pf, dst, src);
    }
    return BOOLEAN_TRUE;
  }
  return BOOLEAN_FALSE;
}

/* a fresh compiler-owned fixed-capacity string cell (mutable scratch) */
static value_t jal_string_fixed_cell_get(pfile_t *pf, variable_sz_t cap,
    const char *prefix)
{
  static unsigned seq;
  char            name[32];
  variable_def_t  bdef;
  variable_def_t  adef;
  variable_t      var;
  value_t         val;

  bdef = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  adef = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_STRING, 0);
  val = VALUE_NONE;
  if (!bdef || !adef
      || (RESULT_OK != variable_def_member_add(adef, 0, bdef, cap))) {
    if (adef) {
      variable_def_free(adef);
    } else if (bdef) {
      variable_def_free(bdef);
    }
    return VALUE_NONE;
  }
  sprintf(name, "_string_%s%u", prefix, seq);
  seq++;
  if (RESULT_OK != pfile_variable_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL,
      name, adef, VARIABLE_NONE, &var)) {
    variable_def_free(adef);
    return VALUE_NONE;
  }
  val = value_alloc(var);
  variable_release(var);
  return val;
}

/* same object: the concat copies in place, so an item that IS the
 * destination must be read before the first copy overwrites it */
static boolean_t jal_string_values_alias(value_t a, value_t b)
{
  variable_t va;
  variable_t vb;

  if (!a || !b) {
    return BOOLEAN_FALSE;
  }
  va = value_variable_get(a);
  vb = value_variable_get(b);
  return (va && vb && (va == vb)
      && !value_baseofs_get(a) && !value_baseofs_get(b))
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* dst = items[0] & items[1] & ... ; overflow leaves dst unchanged */
static void jal_string_fixed_concat_emit(pfile_t *pf, value_t dst,
    value_t *items, size_t item_ct)
{
  label_t done_lbl;
  label_t fits_lbl;
  value_t *lens;
  value_t *use;
  value_t *staged;
  value_t  total;
  value_t  offset;
  value_t  cap;
  value_t  err;
  value_t  zero;
  value_t  overflow;
  value_t  zero_const;
  variable_const_t total_const;
  boolean_t  all_const;
  size_t   ii;

  if (!jal_string_fixed_runtime_ensure(pf)) {
    return;
  }
  lens = MALLOC(item_ct * sizeof(*lens));
  use = MALLOC(item_ct * sizeof(*use));
  staged = MALLOC(item_ct * sizeof(*staged));
  if (!lens || !use || !staged) {
    pfile_log_syserr(pf, ENOMEM);
    FREE(lens);
    FREE(use);
    FREE(staged);
    return;
  }
  done_lbl = pfile_label_alloc(pf, 0);
  fits_lbl = pfile_label_alloc(pf, 0);
  total  = jal_string_temp_index_get(pf);
  offset = jal_string_temp_index_get(pf);
  cap  = jal_string_index_const_get(pf, value_ct_get(dst));
  err  = jal_string_named_value_get(pf, _STRING_ERROR_NAME);
  zero = jal_string_const_get(pf, _STRING_ERROR_NONE);
  overflow = jal_string_const_get(pf, _STRING_ERROR_OVERFLOW);
  zero_const = jal_string_const_get(pf, 0);

  jal_string_assign_value(pf, err, zero);
  all_const = BOOLEAN_TRUE;
  total_const = 0;
  for (ii = 0; ii < item_ct; ii++) {
    staged[ii] = VALUE_NONE;
    use[ii] = items[ii];
    /* The copy is in place: an item that is the destination itself must be
     * read before the first copy overwrites it (`f = "A" & "B" & f`). */
    if (jal_string_values_alias(dst, items[ii])) {
      staged[ii] = jal_string_fixed_cell_get(pf, value_ct_get(dst), "self");
      if (staged[ii]) {
        jal_string_fixed_assignment_emit(pf, staged[ii], items[ii]);
        use[ii] = staged[ii];
      }
    }
    lens[ii] = jal_string_fixed_operand_len_emit(pf, use[ii]);
    if (value_is_const(lens[ii])) {
      total_const += (variable_const_t) value_const_get(lens[ii]);
    } else {
      all_const = BOOLEAN_FALSE;
    }
    pfile_cmd_op_add(pf, OPERATOR_ADD, &total, total, lens[ii]);
  }
  if (all_const) {
    /* compile-time total: static fit decision (no folded always-true
     * compare); constant overflow reports and leaves dst unchanged */
    if (total_const > (variable_const_t) value_const_get(cap)) {
      jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
      _STRING_ERROR_OVERFLOW);
      pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
          done_lbl, VALUE_NONE, VALUE_NONE, 0);
    }
  } else {
    jal_string_branch_if_value_cmp(pf, OPERATOR_LE, total, cap,
        CMD_BRANCHCOND_TRUE, fits_lbl);
    jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
      _STRING_ERROR_OVERFLOW);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        done_lbl, VALUE_NONE, VALUE_NONE, 0);
  }
  pfile_cmd_label_add(pf, fits_lbl);
  jal_string_assign_value(pf, offset, zero_const);
  for (ii = 0; ii < item_ct; ii++) {
    jal_string_fixed_copy_at_emit(pf, dst, use[ii], lens[ii], offset);
    pfile_cmd_op_add(pf, OPERATOR_ADD, &offset, offset, lens[ii]);
  }
  jal_string_fixed_zero_fill_emit(pf, dst, offset);
  pfile_cmd_label_add(pf, done_lbl);

  value_release(zero_const);
  value_release(overflow);
  value_release(zero);
  value_release(err);
  value_release(cap);
  value_release(offset);
  value_release(total);
  label_release(fits_lbl);
  label_release(done_lbl);
  for (ii = 0; ii < item_ct; ii++) {
    value_release(lens[ii]);
    value_release(staged[ii]);
  }
  FREE(staged);
  FREE(use);
  FREE(lens);
}

/* Resolve one RHS operand for a direct 12-bit fixed-string assignment.
 * String sources must be direct; a byte array is coerced like the generic
 * chain resolver; a numeric constant renders at compile time.  Anything that
 * would need indirect addressing is rejected with the run-time-string gate.
 * The returned value is owned by the caller. */
static value_t jal_string_12bit_assignment_item_get(pfile_t *pf,
    value_t item)
{
  value_t len;
  value_t conv;

  if (!item) {
    return VALUE_NONE;
  }
  if (jal_string_is_source(item)) {
    if (jal_string_12bit_direct_fixed_p(item, BOOLEAN_FALSE)) {
      return item;
    }
    jal_string_core_op_gate(pf);
    value_release(item);
    return VALUE_NONE;
  }
  if (value_is_array(item)) {
    len = VALUE_NONE;
    conv = jal_string_array_chain_source(pf, item, &len);
    if (len) {
      value_release(len);
    }
    if (!conv) {
      return VALUE_NONE;
    }
    if (jal_string_12bit_direct_fixed_p(conv, BOOLEAN_FALSE)) {
      return conv;
    }
    jal_string_core_op_gate(pf);
    value_release(conv);
    return VALUE_NONE;
  }
  if (jal_string_is_numeric_value(item)) {
    if (value_is_const(item)) {
      len = VALUE_NONE;
      conv = jal_string_number_source_emit(pf, item, &len);
      value_release(item);
      if (len) {
        value_release(len);
      }
      if (!conv) {
        return VALUE_NONE;
      }
      if (jal_string_12bit_direct_fixed_p(conv, BOOLEAN_FALSE)) {
        return conv;
      }
      jal_string_core_op_gate(pf);
      value_release(conv);
      return VALUE_NONE;
    }
    jal_string_core_op_gate(pf);
    value_release(item);
    return VALUE_NONE;
  }
  pfile_log(pf, PFILE_LOG_ERR, "string value expected");
  value_release(item);
  return VALUE_NONE;
}

/* 12-bit direct concatenation into a fixed destination when every item is a
 * compile-time const text.  Concat semantics: a result longer than the
 * destination leaves the destination unchanged and sets OVERFLOW. */
static void jal_string_12bit_fixed_concat_const_emit(pfile_t *pf, value_t dst,
    value_t *items, size_t item_ct)
{
  variable_const_t dst_cap;
  size_t           total;
  size_t           dstpos;
  size_t           ii;
  size_t           jj;
  variable_ct_t    len;
  value_t          err;
  value_t          zero;
  value_t          idx;
  value_t          src_byte;
  value_t          dst_byte;

  if (!jal_string_12bit_direct_fixed_p(dst, BOOLEAN_TRUE)) {
    jal_string_core_op_gate(pf);
    return;
  }
  total = 0;
  for (ii = 0; ii < item_ct; ii++) {
    if (!value_is_const(items[ii])
        || !jal_string_12bit_direct_fixed_p(items[ii], BOOLEAN_FALSE)) {
      jal_string_core_op_gate(pf);
      return;
    }
    total += (size_t) jal_string_const_text_len_get(items[ii]);
  }
  if (!jal_string_fixed_runtime_ensure_direct(pf)) {
    return;
  }
  dst_cap = (variable_const_t) value_ct_get(dst);
  err = jal_string_named_value_get(pf, _STRING_ERROR_NAME);
  zero = jal_string_const_get(pf, _STRING_ERROR_NONE);
  idx = VALUE_NONE;
  src_byte = VALUE_NONE;
  dst_byte = VALUE_NONE;
  if (!err || !zero) {
    value_release(err);
    value_release(zero);
    return;
  }
  jal_string_assign_value(pf, err, zero);
  if (total > (size_t) dst_cap) {
    jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
        _STRING_ERROR_OVERFLOW);
    value_release(zero);
    value_release(err);
    return;
  }
  dstpos = 0;
  for (ii = 0; ii < item_ct; ii++) {
    len = jal_string_const_text_len_get(items[ii]);
    for (jj = 0; jj < (size_t) len; jj++) {
      src_byte = jal_string_12bit_direct_byte_get(pf, items[ii], jj);
      idx = jal_string_index_const_get(pf, (variable_const_t) dstpos);
      dst_byte = jal_string_array_elem_get(pf, dst, idx);
      if (src_byte && dst_byte) {
        jal_string_assign_value(pf, dst_byte, src_byte);
      }
      value_release(dst_byte);
      value_release(src_byte);
      value_release(idx);
      dstpos++;
    }
  }
  for (; dstpos < (size_t) dst_cap; dstpos++) {
    idx = jal_string_index_const_get(pf, (variable_const_t) dstpos);
    dst_byte = jal_string_array_elem_get(pf, dst, idx);
    if (dst_byte) {
      jal_string_assign_value(pf, dst_byte, zero);
    }
    value_release(dst_byte);
    value_release(idx);
  }
  value_release(zero);
  value_release(err);
}

/* Fixed-string assignment statement RHS for a direct 12-bit destination.
 * The chain shape matches the generic parser: a single operand has
 * assignment semantics; an `&` chain has concat semantics. */
static boolean_t jal_string_12bit_assignment_parse_emit(pfile_t *pf,
    value_t dst)
{
  value_t  *items;
  size_t    item_ct;
  size_t    item_alloc;
  boolean_t saw_concat;
  boolean_t all_const;
  boolean_t ok;

  items = 0;
  item_ct = 0;
  item_alloc = 0;
  saw_concat = BOOLEAN_FALSE;
  all_const = BOOLEAN_TRUE;
  ok = BOOLEAN_TRUE;
  do {
    value_t item;

    item = jal_string_parse_operand(pf);
    if (!item) {
      ok = BOOLEAN_FALSE;
      break;
    }
    item = jal_string_12bit_assignment_item_get(pf, item);
    if (!item) {
      ok = BOOLEAN_FALSE;
      break;
    }
    if (!value_is_const(item)) {
      all_const = BOOLEAN_FALSE;
    }
    if (item_ct == item_alloc) {
      size_t  new_alloc;
      value_t *new_items;

      new_alloc = item_alloc ? item_alloc * 2 : 4;
      new_items = MALLOC(new_alloc * sizeof(*items));
      if (!new_items) {
        pfile_log_syserr(pf, ENOMEM);
        value_release(item);
        ok = BOOLEAN_FALSE;
        break;
      }
      if (item_ct) {
        memcpy(new_items, items, item_ct * sizeof(*items));
      }
      FREE(items);
      items = new_items;
      item_alloc = new_alloc;
    }
    items[item_ct] = item;
    item_ct++;
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "&")) {
      saw_concat = BOOLEAN_TRUE;
      pf_token_get(pf, PF_TOKEN_NEXT);
    } else {
      break;
    }
  } while (BOOLEAN_TRUE);

  if (ok && item_ct) {
    if (!saw_concat) {
      jal_string_12bit_fixed_assignment_emit(pf, dst, items[0]);
    } else if (all_const) {
      jal_string_12bit_fixed_concat_const_emit(pf, dst, items, item_ct);
    } else {
      jal_string_core_op_gate(pf);
    }
  }
  while (item_ct) {
    item_ct--;
    value_release(items[item_ct]);
  }
  FREE(items);
  return ok;
}

boolean_t jal_string_assignment_parse_emit(pfile_t *pf, value_t dst)
{
  value_t  *items;
  value_t  *lens;
  size_t    item_ct;
  size_t    item_alloc;
  boolean_t saw_concat;
  boolean_t ok;

  jal_string_dynamic_dst_through_pointer_maybe(dst);
  if (!jal_string_is_dynamic(dst) && !jal_string_is_fixed(dst)) {
    return BOOLEAN_FALSE;
  }
  if (jal_string_is_dynamic(dst)) {
    jal_string_note_realloc_dst(pf, dst);
  }
  if (jal_string_core_is_12bit(pf)
      && jal_string_12bit_direct_fixed_p(dst, BOOLEAN_TRUE)) {
    return jal_string_12bit_assignment_parse_emit(pf, dst);
  }
  jal_string_core_op_gate(pf);
  items = 0;
  lens = 0;
  item_ct = 0;
  item_alloc = 0;
  saw_concat = BOOLEAN_FALSE;
  ok = BOOLEAN_TRUE;
  do {
    value_t item;
    value_t len;

    if (item_ct == item_alloc) {
      size_t new_alloc;
      value_t *new_items;
      value_t *new_lens;

      new_alloc = item_alloc ? item_alloc * 2 : 4;
      new_items = MALLOC(new_alloc * sizeof(*items));
      new_lens = MALLOC(new_alloc * sizeof(*lens));
      if (!new_items || !new_lens) {
        pfile_log_syserr(pf, ENOMEM);
        FREE(new_items);
        FREE(new_lens);
        ok = BOOLEAN_FALSE;
        break;
      }
      if (item_ct) {
        memcpy(new_items, items, item_ct * sizeof(*items));
        memcpy(new_lens, lens, item_ct * sizeof(*lens));
      }
      FREE(items);
      FREE(lens);
      items = new_items;
      lens = new_lens;
      item_alloc = new_alloc;
    }
    item = jal_string_parse_operand(pf);
    if (!item) {
      ok = BOOLEAN_FALSE;
      break;
    }
    jal_string_dynamic_dst_through_pointer_maybe(item);
    item = jal_string_chain_item_resolve(pf, item, &len);
    if (!item) {
      ok = BOOLEAN_FALSE;
      break;
    }
    items[item_ct] = item;
    lens[item_ct] = len;
    item_ct++;
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "&")) {
      saw_concat = BOOLEAN_TRUE;
      pf_token_get(pf, PF_TOKEN_NEXT);
    } else {
      break;
    }
  } while (BOOLEAN_TRUE);

  if (ok && item_ct) {
    if (jal_string_is_fixed(dst)) {
      if (saw_concat) {
        jal_string_fixed_concat_emit(pf, dst, items, item_ct);
      } else {
        jal_string_fixed_assignment_emit(pf, dst, items[0]);
      }
    } else if (saw_concat) {
      if (!jal_string_concat_outline_emit(pf, dst, items, lens, item_ct)) {
        jal_string_concat_emit(pf, dst, items, lens, item_ct);
      }
    } else if (!jal_string_assign_outline_emit(pf, dst, items[0])) {
      jal_string_assignment_emit(pf, dst, items[0]);
    }
  }
  while (item_ct) {
    item_ct--;
    value_release(lens[item_ct]);
    value_release(items[item_ct]);
  }
  FREE(lens);
  FREE(items);
  return BOOLEAN_TRUE;
}

static boolean_t jal_string_assignment_string_from_array_lib_call_emit(
    pfile_t *pf, value_t dst, value_t src);

boolean_t jal_string_assignment_emit(pfile_t *pf, value_t dst, value_t src)
{
  label_t fail_lbl;
  label_t copy_lbl;
  label_t clear_lbl;
  label_t done_lbl;
  value_t len;
  value_t dst_cap;
  value_t err;
  value_t zero;
  value_t heap_full;

  jal_string_dynamic_dst_through_pointer_maybe(dst);
  if (!jal_string_is_dynamic(dst)) {
    return BOOLEAN_FALSE;
  }
  jal_string_core_op_gate(pf);
  if (jal_string_same_dynamic_storage(dst, src)) {
    return BOOLEAN_TRUE;
  }
  if (!jal_string_is_dynamic(src)
      && !(value_is_array(src) && value_is_string(src))) {
    pfile_log(pf, PFILE_LOG_ERR, "type mismatch");
    return BOOLEAN_TRUE;
  }
  if (!jal_string_runtime_ensure(pf)) {
    return BOOLEAN_TRUE;
  }

  if (jal_string_is_dynamic(src)) {
    len = jal_string_length_value_get(pf, src);
    /* Option A heap-sizing diagnostic: a copy of a string whose static
     * max is known propagates the bound to dst; an unknown-length
     * source skips the report (agreed semantics).  The shared body's
     * operands are formals, so it skips the note -- the call site
     * records it. */
    if (!jal_string_forwarder_body_p(pf, "string_assign")) {
      jal_string_heap_use_copy_note(pf, dst, src);
    }
  } else {
    /* const/fixed source: the effective text length, not the capacity */
    len = jal_string_text_len_emit(pf, src);
    if (!jal_string_forwarder_body_p(pf, "string_assign")) {
      jal_string_heap_use_note(dst, len);
    }
  }

  /* ROM (A): the outlined literal assign must be offered AFTER the heap-use
   * note above -- the early return used to skip it, silently disabling the
   * `_string_heap_size` recommendation for every literal-aligned program. */
  if (!jal_string_is_dynamic(src)
      && jal_string_assignment_string_from_array_lib_call_emit(pf, dst, src)) {
    value_release(len);
    return BOOLEAN_TRUE;
  }
  fail_lbl = pfile_label_alloc(pf, 0);
  copy_lbl = pfile_label_alloc(pf, 0);
  clear_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);
  err = jal_string_named_value_get(pf, _STRING_ERROR_NAME);
  zero = jal_string_const_get(pf, _STRING_ERROR_NONE);
  heap_full = jal_string_const_get(pf, _STRING_ERROR_HEAP_FULL);

  jal_string_assign_value(pf, err, zero);
  dst_cap = jal_string_handle_index_get(pf, dst, _STRING_FIELD_CAP);

  jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, len, 0,
      CMD_BRANCHCOND_TRUE, clear_lbl);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, dst_cap, len,
      CMD_BRANCHCOND_TRUE, copy_lbl);
  jal_string_allocate_emit(pf, dst, len, fail_lbl, copy_lbl);

  pfile_cmd_label_add(pf, copy_lbl);
  jal_string_handle_index_set(pf, dst, _STRING_FIELD_LENGTH, len);
  jal_string_copy_emit(pf, dst, src, len);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, clear_lbl);
  jal_string_clear_emit(pf, dst);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, fail_lbl);
  jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
      _STRING_ERROR_HEAP_FULL);
  pfile_cmd_label_add(pf, done_lbl);

  value_release(dst_cap);
  value_release(heap_full);
  value_release(zero);
  value_release(err);
  value_release(len);
  label_release(done_lbl);
  label_release(clear_lbl);
  label_release(copy_lbl);
  label_release(fail_lbl);
  return BOOLEAN_TRUE;
}

static void jal_string_dynamic_copy_len_emit(pfile_t *pf, value_t dst,
    value_t src, value_t len, value_t result, boolean_t update_error)
{
  label_t fail_lbl;
  label_t copy_lbl;
  label_t clear_lbl;
  label_t done_lbl;
  value_t dst_cap;
  value_t err;
  value_t zero;
  value_t heap_full;

  if (!jal_string_runtime_ensure(pf)) {
    jal_string_bool_assign(pf, result, BOOLEAN_FALSE);
    return;
  }
  fail_lbl = pfile_label_alloc(pf, 0);
  copy_lbl = pfile_label_alloc(pf, 0);
  clear_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);
  dst_cap = jal_string_handle_index_get(pf, dst, _STRING_FIELD_CAP);
  err = update_error ? jal_string_named_value_get(pf, _STRING_ERROR_NAME)
    : VALUE_NONE;
  zero = jal_string_const_get(pf, _STRING_ERROR_NONE);
  heap_full = jal_string_const_get(pf, _STRING_ERROR_HEAP_FULL);

  if (err) {
    jal_string_assign_value(pf, err, zero);
  }
  jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, len, 0,
      CMD_BRANCHCOND_TRUE, clear_lbl);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, dst_cap, len,
      CMD_BRANCHCOND_TRUE, copy_lbl);
  jal_string_allocate_emit(pf, dst, len, fail_lbl, copy_lbl);

  pfile_cmd_label_add(pf, copy_lbl);
  jal_string_handle_index_set(pf, dst, _STRING_FIELD_LENGTH, len);
  jal_string_copy_emit(pf, dst, src, len);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, clear_lbl);
  jal_string_clear_emit(pf, dst);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, fail_lbl);
  jal_string_bool_assign(pf, result, BOOLEAN_FALSE);
  if (err) {
    jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
      _STRING_ERROR_HEAP_FULL);
  }
  pfile_cmd_label_add(pf, done_lbl);

  value_release(heap_full);
  value_release(zero);
  value_release(err);
  value_release(dst_cap);
  label_release(done_lbl);
  label_release(clear_lbl);
  label_release(copy_lbl);
  label_release(fail_lbl);
}

static value_t jal_string_truncate_emit(pfile_t *pf, value_t dst, value_t max)
{
  label_t keep_lbl;
  label_t clear_lbl;
  label_t done_lbl;
  value_t len;
  value_t result;

  result = jal_string_bool_result_get(pf, BOOLEAN_TRUE);
  len = jal_string_length_value_get(pf, dst);
  keep_lbl = pfile_label_alloc(pf, 0);
  clear_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);

  jal_string_branch_if_value_cmp(pf, OPERATOR_LE, len, max,
      CMD_BRANCHCOND_TRUE, done_lbl);
  jal_string_bool_assign(pf, result, BOOLEAN_FALSE);
  jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, max, 0,
      CMD_BRANCHCOND_TRUE, clear_lbl);
  jal_string_handle_index_set(pf, dst, _STRING_FIELD_LENGTH, max);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      keep_lbl, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, clear_lbl);
  jal_string_clear_emit(pf, dst);
  pfile_cmd_label_add(pf, keep_lbl);
  pfile_cmd_label_add(pf, done_lbl);

  value_release(len);
  label_release(done_lbl);
  label_release(clear_lbl);
  label_release(keep_lbl);
  return result;
}

/* Open-array formal `byte in name[]`: procedure member tag `_name_count` (see
 * `jal_expr.c` `jal_value_find_open_array_count_param`). */
static value_t jal_string_open_array_count_param_get(pfile_t *pf,
    const char *want_tag)
{
  pfile_proc_t             *proc;
  variable_def_member_t     mbr;
  size_t                    ii;
  value_t                   pv;

  proc = pfile_proc_active_get(pf);
  if (!proc || !want_tag) {
    return VALUE_NONE;
  }
  for (ii = 0, mbr = variable_def_member_get(pfile_proc_def_get(proc));
       mbr;
       ii++, mbr = variable_def_member_link_get(mbr)) {
    const char *tag;

    tag = variable_def_member_tag_get(mbr);
    if (tag && 0 == strcmp(tag, want_tag)
        && ii < pfile_proc_param_ct_get(proc)) {
      pv = pfile_proc_param_get(proc, ii);
      if (pv) {
        return value_clone(pv);
      }
      break;
    }
  }
  return VALUE_NONE;
}

/* True for `var byte[N]` / `byte[]` / formal pointer-to-byte-array (not JAL
 * `string` / dynamic string storage). */
static boolean_t jal_string_def_is_byte_data_array(variable_def_t def)
{
  variable_def_member_t mbr;
  variable_def_t        elem;

  if (!def) {
    return BOOLEAN_FALSE;
  }
  if (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def)) {
    variable_def_t sub;

    mbr = variable_def_member_get(def);
    if (!mbr) {
      return BOOLEAN_FALSE;
    }
    sub = variable_def_member_def_get(mbr);
    if (!sub) {
      return BOOLEAN_FALSE;
    }
    /* Fixed `byte[N]` / `byte[]` formals: open arrays are lowered to a POINTER
     * whose member is the *element* def, not VARIABLE_DEF_TYPE_ARRAY (see
     * `jal_proc.c` formal handling). */
    if (VARIABLE_DEF_TYPE_ARRAY == variable_def_type_get(sub)) {
      return jal_string_def_is_byte_data_array(sub);
    }
    return VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(sub)
        && 1 == variable_def_sz_get(sub)
        && !variable_def_flag_test(sub, VARIABLE_DEF_FLAG_BIT)
        && !variable_def_flag_test(sub, VARIABLE_DEF_FLAG_STRING);
  }
  if (VARIABLE_DEF_TYPE_ARRAY != variable_def_type_get(def)) {
    return BOOLEAN_FALSE;
  }
  /* Heap `var string` uses STRING_DYNAMIC; const JAL `"..."` arrays are
   * CONST+STRING payload and are valid `byte in []` sources. */
  if (variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)) {
    if (!variable_def_flag_test(def, VARIABLE_DEF_FLAG_CONST)
        || variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
      return BOOLEAN_FALSE;
    }
  }
  mbr = variable_def_member_get(def);
  if (!mbr) {
    return BOOLEAN_FALSE;
  }
  elem = variable_def_member_def_get(mbr);
  return elem
      && VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(elem)
      && 1 == variable_def_sz_get(elem)
      && !variable_def_flag_test(elem, VARIABLE_DEF_FLAG_BIT);
}

static boolean_t jal_string_builtin_byte_array_arg_ok(const value_t val)
{
  if (!val) {
    return BOOLEAN_FALSE;
  }
  return jal_string_def_is_byte_data_array(value_def_get(val));
}



#if JALV2_STRING_HEAP_COMPACT_CALL

/* Emit `CALL string_heap_compact` (outlined `strings_dynamic`) so the
 * pcode expands once inside the library body instead of at every builtin site.
 * Falls back to defer when the procedure is absent (no `include strings_dynamic`). */
static boolean_t jal_string_heap_compact_jal_call_emit(pfile_t *pf, value_t result)
{
  pfile_proc_t          *proc;
  variable_def_t        def;
  variable_def_member_t mbr;
  size_t                param_ct;
  value_t              *parms;
  value_t               call_val;
  variable_def_t        mdef0;

  proc = pfile_proc_find(pf, PFILE_LOG_NONE, "string_heap_compact");
  if (!proc) {
    return BOOLEAN_FALSE;
  }
  def = pfile_proc_def_get(proc);
  for (mbr = variable_def_member_get(def), param_ct = 0U;
       mbr;
       mbr = variable_def_member_link_get(mbr), param_ct++) {
  }
  if (param_ct < 1U) {
    param_ct = 1U;
  }
  /* `function string_heap_compact() return bit` — one member: OUT return slot. */
  if (param_ct != 1U) {
    return BOOLEAN_FALSE;
  }
  parms = CALLOC(param_ct, sizeof(*parms));
  if (!parms) {
    pfile_log_syserr(pf, ENOMEM);
    return BOOLEAN_FALSE;
  }
  mbr = variable_def_member_get(def);
  mdef0 = variable_def_member_def_get(mbr);
  if (!mdef0 || !variable_def_flag_test(mdef0, VARIABLE_DEF_FLAG_OUT)
      || variable_def_flag_test(mdef0, VARIABLE_DEF_FLAG_IN)) {
    FREE(parms);
    return BOOLEAN_FALSE;
  }
  value_lock(result);
  parms[0] = result;

  call_val = jal_string_jal_proc_call_value_get(pf, "string_heap_compact");
  if (!call_val) {
    value_release(result);
    FREE(parms);
    return BOOLEAN_FALSE;
  }
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_CALL, CMD_BRANCHCOND_NONE,
      LABEL_NONE, VALUE_NONE, call_val, parms);
  return BOOLEAN_TRUE;
}

#endif /* JALV2_STRING_HEAP_COMPACT_CALL */

#if JALV2_ROM_A_STRING_LITERAL_CALL

/* Emit `CALL string_from_array(dst, literal)` (outlined `strings_dynamic`)
 * instead of inlining `jal_string_assignment_emit`. Matches formal layout:
 * [0] return bit, [1] dst in/out, [2] `_src_array_count`, [3] `src_array`. */
static boolean_t jal_string_assignment_string_from_array_lib_call_emit(
    pfile_t *pf, value_t dst, value_t src)
{
  pfile_proc_t          *proc;
  variable_def_t        def;
  variable_def_member_t mbr;
  size_t                param_ct;
  value_t              *parms;
  value_t               call_val;
  variable_def_t        mdef0;
  value_t               err;
  value_t               zero;
  value_t               ct_val;

  if (!jal_string_builtin_byte_array_arg_ok(src)) {
    return BOOLEAN_FALSE;
  }
  /* Short literals: inline when below threshold (see jal_build.h
   * JALV2_ROM_A_STRING_LITERAL_CALL_MIN_BYTES; default 2). */
  if (value_ct_get(src)
      < (variable_ct_t) JALV2_ROM_A_STRING_LITERAL_CALL_MIN_BYTES) {
    return BOOLEAN_FALSE;
  }
  /* The call below never reaches the allocator HERE (the shared body sees a
   * runtime length), so the compile-time "cannot ever fit a fresh heap"
   * diagnostic must run at the site or the literal assign would silently
   * become a runtime `_string_error`. */
  jal_string_heap_fit_check(pf, value_ct_get(src));
  proc = pfile_proc_find(pf, PFILE_LOG_NONE, "string_from_array");
  if (!proc) {
    return BOOLEAN_FALSE;
  }
  def = pfile_proc_def_get(proc);
  for (mbr = variable_def_member_get(def), param_ct = 0U;
       mbr;
       mbr = variable_def_member_link_get(mbr), param_ct++) {
  }
  if (param_ct < 1U) {
    param_ct = 1U;
  }
  /* Expect: return bit, `dst`, open-array count, `src_array` pointer. */
  if (param_ct != 4U) {
    return BOOLEAN_FALSE;
  }
  parms = CALLOC(param_ct, sizeof(*parms));
  if (!parms) {
    pfile_log_syserr(pf, ENOMEM);
    return BOOLEAN_FALSE;
  }
  mbr = variable_def_member_get(def);
  mdef0 = variable_def_member_def_get(mbr);
  if (mdef0 && variable_def_flag_test(mdef0, VARIABLE_DEF_FLAG_OUT)
      && !variable_def_flag_test(mdef0, VARIABLE_DEF_FLAG_IN)) {
    parms[0] = pfile_value_temp_get_from_def(pf, mdef0);
  } else {
    parms[0] = VALUE_NONE;
  }
  value_lock(dst);
  parms[1] = dst;
  ct_val = jal_string_index_const_get(pf, value_ct_get(src));
  if (!ct_val) {
    value_release(dst);
    if (parms[0]) {
      value_release(parms[0]);
    }
    FREE(parms);
    return BOOLEAN_FALSE;
  }
  parms[2] = ct_val;
  value_lock(src);
  parms[3] = src;

  err = jal_string_named_value_get(pf, _STRING_ERROR_NAME);
  zero = jal_string_const_get(pf, _STRING_ERROR_NONE);
  jal_string_assign_value(pf, err, zero);

  call_val = jal_string_jal_proc_call_value_get(pf, "string_from_array");
  if (!call_val) {
    value_release(src);
    value_release(dst);
    value_release(ct_val);
    if (parms[0]) {
      value_release(parms[0]);
    }
    FREE(parms);
    value_release(zero);
    value_release(err);
    return BOOLEAN_FALSE;
  }
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_CALL, CMD_BRANCHCOND_NONE,
      LABEL_NONE, VALUE_NONE, call_val, parms);
  value_release(zero);
  value_release(err);
  return BOOLEAN_TRUE;
}

#else /* !JALV2_ROM_A_STRING_LITERAL_CALL */

static boolean_t jal_string_assignment_string_from_array_lib_call_emit(
    pfile_t *pf, value_t dst, value_t src)
{
  (void) pf;
  (void) dst;
  (void) src;
  return BOOLEAN_FALSE;
}

#endif /* JALV2_ROM_A_STRING_LITERAL_CALL */

/* Element count as an index-sized value: fixed arrays use compile-time ct;
 * open-array formals use the `_name_count` hidden parameter. */
static value_t jal_string_byte_array_byte_length_get(pfile_t *pf, value_t arr)
{
  variable_ct_t         ct;
  const char            *nm;
  char                  *buf;
  value_t               len;
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        inner;

  if (!arr) {
    return VALUE_NONE;
  }
  /* Open-array formals are `POINTER` → element `def` only (`jal_proc.c`);
   * `value_ct_get` would read the inner member ct (often **0**), not
   * `VARIABLE_CT_UNKNOWN` — length must come from `_name_count`. */
  def = value_def_get(arr);
  if (def && VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def)) {
    mbr = variable_def_member_get(def);
    inner = (mbr) ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
    if (inner && VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(inner)
        && 1 == variable_def_sz_get(inner)
        && !variable_def_flag_test(inner, VARIABLE_DEF_FLAG_BIT)) {
      nm = value_name_get(arr);
      if (nm && *nm) {
        buf = MALLOC(8 + strlen(nm));
        if (!buf) {
          pfile_log_syserr(pf, ENOMEM);
          return VALUE_NONE;
        }
        sprintf(buf, "_%s_count", nm);
        len = jal_string_open_array_count_param_get(pf, buf);
        FREE(buf);
        return len;
      }
      return VALUE_NONE;
    }
  }
  ct = value_ct_get(arr);
  if (VARIABLE_CT_UNKNOWN != ct) {
    return jal_string_index_const_get(pf, ct);
  }
  nm = value_name_get(arr);
  if (!nm || !*nm) {
    return VALUE_NONE;
  }
  buf = MALLOC(8 + strlen(nm));
  if (!buf) {
    pfile_log_syserr(pf, ENOMEM);
    return VALUE_NONE;
  }
  sprintf(buf, "_%s_count", nm);
  len = jal_string_open_array_count_param_get(pf, buf);
  FREE(buf);
  return len;
}

static value_t jal_string_from_array_emit(pfile_t *pf, value_t dst,
    value_t src, value_t max, boolean_t truncate)
{
  label_t keep_lbl;
  value_t result;
  value_t len;
  value_t copy_len;

  result = jal_string_bool_result_get(pf, BOOLEAN_TRUE);
  len = jal_string_byte_array_byte_length_get(pf, src);
  if (!len) {
    pfile_log(pf, PFILE_LOG_ERR, "byte array source expected");
    jal_string_bool_assign(pf, result, BOOLEAN_FALSE);
    return result;
  }
  if (truncate) {
    copy_len = jal_string_temp_index_get_for_max(pf, max);
  } else {
    copy_len = jal_string_temp_index_get(pf);
  }
  jal_string_assign_value(pf, copy_len, len);
  if (truncate) {
    keep_lbl = pfile_label_alloc(pf, 0);
    jal_string_branch_if_value_cmp(pf, OPERATOR_LE, len, max,
        CMD_BRANCHCOND_TRUE, keep_lbl);
    jal_string_bool_assign(pf, result, BOOLEAN_FALSE);
    jal_string_assign_value(pf, copy_len, max);
    pfile_cmd_label_add(pf, keep_lbl);
    label_release(keep_lbl);
  }
  jal_string_dynamic_copy_len_emit(pf, dst, src, copy_len, result,
      truncate ? BOOLEAN_FALSE : BOOLEAN_TRUE);
  value_release(copy_len);
  value_release(len);
  return result;
}

static value_t jal_string_to_array_emit(pfile_t *pf, value_t dst,
    value_t src, value_t max, boolean_t truncate)
{
  label_t copy_lbl;
  value_t result;
  value_t src_len;
  value_t copy_len;
  value_t cap;

  result = jal_string_bool_result_get(pf, BOOLEAN_TRUE);
  src_len = jal_string_source_length_snapshot_get(pf, src);
  if (truncate) {
    copy_len = jal_string_temp_index_get_for_max(pf, max);
  } else {
    copy_len = jal_string_temp_index_get(pf);
  }
  cap = jal_string_byte_array_byte_length_get(pf, dst);
  if (!cap) {
    pfile_log(pf, PFILE_LOG_ERR, "byte array destination expected");
    value_release(src_len);
    value_release(copy_len);
    jal_string_bool_assign(pf, result, BOOLEAN_FALSE);
    return result;
  }
  jal_string_assign_value(pf, copy_len, src_len);
  copy_lbl = pfile_label_alloc(pf, 0);

  /* The base form behaves like the truncate form with an unlimited max:
   * a too-small destination COPIES THE PREFIX THAT FITS and returns
   * FALSE (bytes were dropped) -- never leaving the buffer untouched
   * (the old skip-copy failure mode read as a silent hang). */
  if (truncate && max) {
    jal_string_assign_min_emit(pf, copy_len, max);
  }
  jal_string_assign_min_emit(pf, copy_len, cap);
  jal_string_branch_if_value_cmp(pf, OPERATOR_LE, src_len, copy_len,
      CMD_BRANCHCOND_TRUE, copy_lbl);
  jal_string_bool_assign(pf, result, BOOLEAN_FALSE);
  pfile_cmd_label_add(pf, copy_lbl);
  jal_string_copy_to_array_emit(pf, dst, src, copy_len);

  value_release(cap);
  value_release(copy_len);
  value_release(src_len);
  label_release(copy_lbl);
  return result;
}

static value_t jal_string_append_truncate_emit(pfile_t *pf, value_t dst,
    value_t src, value_t max)
{
  label_t truncated_lbl;
  label_t non_empty_lbl;
  label_t shorten_lbl;
  label_t append_in_place_lbl;
  label_t alloc_fail_lbl;
  label_t alloc_copy_lbl;
  label_t done_lbl;
  value_t result;
  value_t dst_len;
  value_t src_len;
  value_t total_len;
  value_t copy_len;
  value_t second_len;
  value_t dst_cap;
  value_t old_off;
  value_t old_cap;
  value_t zero;
  boolean_t src_is_dst;
  variable_sz_t work_sz;
  variable_sz_t idx_sz;
  value_t w;

  if (!jal_string_runtime_ensure(pf)) {
    return jal_string_bool_result_get(pf, BOOLEAN_FALSE);
  }
  result = jal_string_bool_result_get(pf, BOOLEAN_TRUE);
  work_sz = jal_string_work_index_sz_for_max(pf, max);
  idx_sz = jal_string_current_index_size_get(pf);
  dst_len = jal_string_length_value_get(pf, dst);
  src_len = jal_string_source_length_snapshot_get(pf, src);
  dst_cap = jal_string_handle_index_get(pf, dst, _STRING_FIELD_CAP);
  if (work_sz > idx_sz) {
    w = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_INTEGER, work_sz);
    jal_string_assign_value(pf, w, dst_len);
    value_release(dst_len);
    dst_len = w;
    w = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_INTEGER, work_sz);
    jal_string_assign_value(pf, w, src_len);
    value_release(src_len);
    src_len = w;
    w = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_INTEGER, work_sz);
    jal_string_assign_value(pf, w, dst_cap);
    value_release(dst_cap);
    dst_cap = w;
  }
  total_len = jal_string_temp_index_get_for_max(pf, max);
  copy_len = jal_string_temp_index_get_for_max(pf, max);
  second_len = jal_string_temp_index_get_for_max(pf, max);
  zero = jal_string_const_get(pf, 0);
  old_off = VALUE_NONE;
  old_cap = VALUE_NONE;
  src_is_dst = jal_string_same_dynamic_storage(dst, src);
  truncated_lbl = pfile_label_alloc(pf, 0);
  non_empty_lbl = pfile_label_alloc(pf, 0);
  shorten_lbl = pfile_label_alloc(pf, 0);
  append_in_place_lbl = pfile_label_alloc(pf, 0);
  alloc_fail_lbl = pfile_label_alloc(pf, 0);
  alloc_copy_lbl = pfile_label_alloc(pf, 0);
  done_lbl = pfile_label_alloc(pf, 0);

  jal_string_assign_value(pf, total_len, dst_len);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &total_len, total_len, src_len);
  jal_string_assign_value(pf, copy_len, total_len);
  jal_string_branch_if_value_cmp(pf, OPERATOR_LE, total_len, max,
      CMD_BRANCHCOND_TRUE, truncated_lbl);
  jal_string_bool_assign(pf, result, BOOLEAN_FALSE);
  jal_string_assign_value(pf, copy_len, max);
  pfile_cmd_label_add(pf, truncated_lbl);

  jal_string_branch_if_const_cmp(pf, OPERATOR_NE, copy_len, 0,
      CMD_BRANCHCOND_TRUE, non_empty_lbl);
  jal_string_clear_emit(pf, dst);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, non_empty_lbl);
  jal_string_branch_if_value_cmp(pf, OPERATOR_LE, copy_len, dst_len,
      CMD_BRANCHCOND_TRUE, shorten_lbl);
  pfile_cmd_op_add(pf, OPERATOR_SUB, &second_len, copy_len, dst_len);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, dst_cap, copy_len,
      CMD_BRANCHCOND_TRUE, append_in_place_lbl);
  jal_string_allocate_emit_ex(pf, dst, copy_len, alloc_fail_lbl,
      alloc_copy_lbl, BOOLEAN_FALSE, &old_off, &old_cap);

  pfile_cmd_label_add(pf, alloc_copy_lbl);
  jal_string_handle_index_set(pf, dst, _STRING_FIELD_LENGTH, copy_len);
  jal_string_copy_heap_at_emit(pf, dst, old_off, dst_len, zero);
  if (src_is_dst) {
    jal_string_copy_heap_at_emit(pf, dst, old_off, second_len, dst_len);
  } else {
    jal_string_copy_at_emit(pf, dst, src, second_len, dst_len);
  }
  jal_string_free_old_block_emit(pf, old_off, old_cap);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, append_in_place_lbl);
  jal_string_handle_index_set(pf, dst, _STRING_FIELD_LENGTH, copy_len);
  jal_string_copy_at_emit(pf, dst, src, second_len, dst_len);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, shorten_lbl);
  jal_string_handle_index_set(pf, dst, _STRING_FIELD_LENGTH, copy_len);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      done_lbl, VALUE_NONE, VALUE_NONE, 0);

  pfile_cmd_label_add(pf, alloc_fail_lbl);
  jal_string_bool_assign(pf, result, BOOLEAN_FALSE);
  pfile_cmd_label_add(pf, done_lbl);

  value_release(old_cap);
  value_release(old_off);
  value_release(zero);
  value_release(dst_cap);
  value_release(second_len);
  value_release(copy_len);
  value_release(total_len);
  value_release(src_len);
  value_release(dst_len);
  label_release(done_lbl);
  label_release(alloc_copy_lbl);
  label_release(alloc_fail_lbl);
  label_release(append_in_place_lbl);
  label_release(shorten_lbl);
  label_release(non_empty_lbl);
  label_release(truncated_lbl);
  return result;
}

static value_t jal_string_append_emit(pfile_t *pf, value_t dst, value_t src)
{
  value_t result;
  value_t dst_len;
  value_t src_len;
  value_t max;
  value_t err;
  value_t none;
  value_t heap_full;
  label_t done_lbl;

  err = jal_string_named_value_get(pf, _STRING_ERROR_NAME);
  none = jal_string_const_get(pf, _STRING_ERROR_NONE);
  heap_full = jal_string_const_get(pf, _STRING_ERROR_HEAP_FULL);
  dst_len = jal_string_length_value_get(pf, dst);
  src_len = jal_string_source_length_snapshot_get(pf, src);
  max = jal_string_temp_index_get(pf);
  jal_string_assign_value(pf, err, none);
  jal_string_assign_value(pf, max, dst_len);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &max, max, src_len);
  result = jal_string_append_truncate_emit(pf, dst, src, max);
  done_lbl = pfile_label_alloc(pf, 0);
  jal_string_note_realloc_dst(pf, dst);
  jal_string_branch_if_const_cmp(pf, OPERATOR_NE, result, 0,
      CMD_BRANCHCOND_TRUE, done_lbl);
  jal_error_raise(pf, JAL_ERROR_SOURCE_STRING, _STRING_ERROR_NAME,
      _STRING_ERROR_HEAP_FULL);
  jal_string_bool_assign(pf, result, BOOLEAN_FALSE);
  pfile_cmd_label_add(pf, done_lbl);
  label_release(done_lbl);
  value_release(max);
  value_release(src_len);
  value_release(dst_len);
  value_release(heap_full);
  value_release(none);
  value_release(err);
  return result;
}

/* Public spellings are `string_*` (the outlined strings_dynamic wrappers). Canonical
 * compiler builtin tokens are the same name with one leading underscore
 * (`_string_append`, …). JAL `alias` cannot bind builtins, so both forms are
 * accepted here. */
static boolean_t jal_string_builtin_pub_internal_eq(const char *name,
    const char *pub)
{
  char     intrn[40];
  size_t   plen;

  if (!name || !pub) {
    return BOOLEAN_FALSE;
  }
  if (0 == strcmp(name, pub)) {
    return BOOLEAN_TRUE;
  }
  plen = strlen(pub);
  if (plen + 2U > sizeof(intrn)) {
    return BOOLEAN_FALSE;
  }
  intrn[0] = '_';
  memcpy(intrn + 1, pub, plen + 1U);
  return (0 == strcmp(name, intrn));
}

boolean_t jal_string_builtin_is(const char *name)
{
  return name
      && (jal_string_builtin_pub_internal_eq(name, "string_append")
        || jal_string_builtin_pub_internal_eq(name,
            "string_append_truncate")
        || jal_string_builtin_pub_internal_eq(name, "string_truncate")
        || jal_string_builtin_pub_internal_eq(name, "string_from_array")
        || jal_string_builtin_pub_internal_eq(name,
            "string_from_array_truncate")
        || jal_string_builtin_pub_internal_eq(name, "string_to_array")
        || jal_string_builtin_pub_internal_eq(name,
            "string_to_array_truncate")
        || jal_string_builtin_pub_internal_eq(name, "string_heap_compact"));
}

static boolean_t jal_string_builtin_sep_get(pfile_t *pf, const char *sep)
{
  if (!pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, sep)) {
    return BOOLEAN_FALSE;
  }
  pf_token_get(pf, PF_TOKEN_NEXT);
  return BOOLEAN_TRUE;
}

/* ===================== text casts: string/dec/hex/bin =====================
 * (2026-10-06 stage 1: names reserved in expression position; const
 * operands fold to flash strings; runtime operands are a clean staged
 * error until the renderer generalization lands)
 *
 * `name(` is ALWAYS the cast (user decision 2026-10-05 -- reservation
 * like `f(`): collision scans across the corpus and both library trees
 * found no definitions or uses of these names. */

typedef enum jal_string_cast_e {
  _STRING_CAST_STRING,
  _STRING_CAST_HEX,
  _STRING_CAST_BIN
} jal_string_cast_t;

static boolean_t jal_string_cast_from_name(const char *nm,
    jal_string_cast_t *which)
{
  if (!strcmp(nm, "string")) {
    *which = _STRING_CAST_STRING;
  } else if (!strcmp(nm, "hex")) {
    *which = _STRING_CAST_HEX;
  } else if (!strcmp(nm, "bin")) {
    *which = _STRING_CAST_BIN;
  } else {
    return BOOLEAN_FALSE;
  }
  return BOOLEAN_TRUE;
}

boolean_t jal_string_cast_is(const char *nm)
{
  jal_string_cast_t unused;

  return jal_string_cast_from_name(nm, &unused);
}

/* hard-reserved cast names (user decision 2026-10-06): the `name(`
 * call shape is ALWAYS the cast, even when a symbol of that name
 * resolves. Bare names keep ordinary resolution (library formals
 * named `bin` keep working). `dec` was removed entirely -- chains
 * and string() already render decimal. */
boolean_t jal_string_cast_hard_is(const char *nm)
{
  return (!strcmp(nm, "hex") || !strcmp(nm, "bin"))
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* a fresh global const string carrying exactly `txt` */
static value_t jal_string_text_const(pfile_t *pf, const char *pfx,
    const char *txt, unsigned len)
{
  static unsigned txt_no;
  char            name[_STRING_NUMBUF_NAME_SZ];
  variable_def_t  byte_def;
  variable_def_t  arr_def;
  variable_t      var;
  value_t         val;
  unsigned        ii;

  sprintf(name, "_string_%s%u", pfx, txt_no);
  txt_no++;
  byte_def = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_CONST);
  arr_def = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_CONST | VARIABLE_DEF_FLAG_STRING, 0);
  val = VALUE_NONE;
  if (!byte_def || !arr_def) {
    if (byte_def) {
      variable_def_free(byte_def);
    }
    if (arr_def) {
      variable_def_free(arr_def);
    }
    return VALUE_NONE;
  }
  if ((RESULT_OK != variable_def_member_add(arr_def, 0, byte_def,
          (variable_ct_t) len))
      || (RESULT_OK != pfile_variable_alloc(pf,
          PFILE_VARIABLE_ALLOC_GLOBAL, name, arr_def, VARIABLE_NONE,
          &var))) {
    variable_def_free(arr_def);
    return VALUE_NONE;
  }
  for (ii = 0; ii < len; ii++) {
    variable_const_set(var, arr_def, ii,
        (variable_const_t) (unsigned char) txt[ii]);
  }
  val = value_alloc(var);
  variable_release(var);
  return val;
}

/* digits of cn in `base`, zero-padded to at least `width` (pad-is-
 * minimum: a value needing more digits renders full width); '-' first
 * when neg. Natural widths: hex 2*sz, bin 8*sz, dec minimal. */
static value_t jal_string_const_int_text(pfile_t *pf, variable_const_t cn,
    unsigned neg, variable_sz_t sz, unsigned base, unsigned width)
{
  char              digits[132];
  unsigned          ndig;
  unsigned          ii;
  unsigned          natural;
  variable_const_t  v;

  if ((base != 10U) && (base != 16U) && (base != 2U)) {
    return VALUE_NONE;
  }
  natural = (16U == base) ? (2U * (unsigned) sz)
    : ((2U == base) ? (8U * (unsigned) sz) : 1U);
  if (width < natural) {
    width = natural;
  }
  if (width > COUNT(digits) - 2U) {
    width = COUNT(digits) - 2U;
  }
  v = cn;
  ndig = 0;
  do {
    digits[ndig++] = (char) ('0' + (int) (v % (variable_const_t) base));
    v /= (variable_const_t) base;
  } while (v != 0U);
  while (ndig < width) {
    digits[ndig++] = '0';
  }
  if (neg) {
    digits[ndig++] = '-';
  }
  for (ii = 0; ii < (ndig / 2U); ii++) {
    char tmpc = digits[ii];
    digits[ii] = digits[ndig - 1U - ii];
    digits[ndig - 1U - ii] = tmpc;
  }
  /* hex letters for digits >= 10 */
  if (16U == base) {
    for (ii = 0; ii < ndig; ii++) {
      if ((digits[ii] >= 'a') && (digits[ii] <= 'f')) {
        /* unreachable via '0'+d; map 0x3a..0x3f here */
      }
      if ((digits[ii] > '9') && (digits[ii] < 'a')) {
        digits[ii] = (char) ('a' + (digits[ii] - '9') - 1);
      }
    }
  }
  return jal_string_text_const(pf, "cast", digits, ndig);
}

/* stage 2: runtime scalar cast -- render through the base/pad-
 * generalized number machinery and build the result exactly like a
 * one-item & chain (compiler heap-string cell, concat-emit copy) */
/* value consumes: operand */
static value_t jal_string_cast_runtime_result(pfile_t *pf, value_t operand,
    unsigned base, unsigned pad)
{
  value_t items[1];
  value_t lens[1];
  value_t temp;
  value_t item;
  value_t len;

  if (!jal_string_runtime_ensure(pf)) {
    value_release(operand);
    return VALUE_NONE;
  }
  /* bits render "1"/"0": materialize through a byte temp (the number
   * machinery rejects bit defs) */
  if (value_is_bit(operand)) {
    value_t tmp;

    tmp = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_INTEGER, 1);
    if (tmp) {
      jal_string_assign_value(pf, tmp, operand);
      value_release(operand);
      operand = tmp;
    }
  }
  len = VALUE_NONE;
  item = jal_string_number_source_emit_ex(pf, operand, &len, base, pad);
  value_release(operand);
  if (!item) {
    value_release(len);
    return VALUE_NONE;
  }
  temp = jal_string_chain_var_get(pf);
  if (!temp) {
    value_release(len);
    value_release(item);
    return VALUE_NONE;
  }
  items[0] = item;
  lens[0]  = len;
  jal_string_concat_emit(pf, temp, items, lens, 1);
  value_lock(temp);
  value_release(len);
  value_release(item);
  return temp;
}

/* stage 2b: runtime ARRAY cast. `string()` copies the bytes verbatim
 * (a STRING-flagged def clone makes the array a plain chain source);
 * hex/dec/bin render each element unrolled through the generalized
 * number machinery (pad raised to the element's natural width, exactly
 * the stage-1 const semantics) and concat-emit appends all items. */
#define _STRING_CAST_ARRAY_MAX 16

/* value consumes: operand */
static value_t jal_string_cast_runtime_array(pfile_t *pf, value_t operand,
    jal_string_cast_t which, unsigned pad)
{
  variable_def_t         odef;
  variable_def_member_t  mbr;
  variable_def_t         inner;
  variable_ct_t          ct;
  variable_sz_t          esz;
  value_t               *items;
  value_t               *lens;
  value_t                temp;
  variable_ct_t          ii;

  odef = value_def_get(operand);
  mbr  = variable_def_member_get(odef);
  inner = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  ct   = mbr ? variable_def_member_ct_get(mbr) : 0;
  if (!inner || !ct) {
    pfile_log(pf, PFILE_LOG_ERR,
        "cast: array operand needs a known element count");
    value_release(operand);
    return VALUE_NONE;
  }
  /* the per-element unroll limit applies to hex/bin/dec; the STRING
   * cast is ONE verbatim source (no unroll), so byte buffers of any
   * size work -- same capability as the bare `s & arr` chain form */
  if ((_STRING_CAST_STRING != which)
      && (ct > _STRING_CAST_ARRAY_MAX)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "cast: runtime array operand limited to %u elements "
        "(constant arrays fold without limit)",
        (unsigned) _STRING_CAST_ARRAY_MAX);
    value_release(operand);
    return VALUE_NONE;
  }
  if (!jal_string_runtime_ensure(pf)) {
    value_release(operand);
    return VALUE_NONE;
  }
  esz = variable_def_sz_get(inner);
  items = MALLOC((size_t) ct * sizeof(*items));
  lens  = MALLOC((size_t) ct * sizeof(*lens));
  temp  = VALUE_NONE;
  if (!items || !lens) {
    pfile_log_syserr(pf, ENOMEM);
    FREE(items);
    FREE(lens);
    value_release(operand);
    return VALUE_NONE;
  }
  if (_STRING_CAST_STRING == which) {
    /* bytes-as-text: a STRING-flagged dup of the array def makes the
     * whole array a single chain source (length = element count) */
    variable_def_t sdef;

    sdef = variable_def_dup(odef);
    if (sdef) {
      sdef = variable_def_flags_change(sdef,
          variable_def_flags_get_all(sdef) | VARIABLE_DEF_FLAG_STRING);
    }
    if (!sdef) {
      pfile_log_syserr(pf, ENOMEM);
    } else {
      value_def_set(operand, sdef);
      lens[0] = jal_string_source_length_snapshot_get(pf, operand);
      temp = jal_string_chain_var_get(pf);
      if (temp) {
        items[0] = operand;
        jal_string_concat_emit(pf, temp, items, lens, 1);
        value_lock(temp);
        value_release(items[0]);
      }
      value_release(lens[0]);
    }
    if (!temp) {
      value_release(operand);
    }
    FREE(items);
    FREE(lens);
    return temp;
  }
  if (variable_def_flag_test(inner, VARIABLE_DEF_FLAG_BIT)
    || (VARIABLE_DEF_TYPE_INTEGER != variable_def_type_get(inner))
    || (esz > 4U)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "cast: array elements must be byte/word/dword");
    value_release(operand);
    FREE(items);
    FREE(lens);
    return VALUE_NONE;
  }
  {
    unsigned base;
    unsigned natural;
    unsigned pad_e;

    base = (_STRING_CAST_HEX == which) ? 16U
      : ((_STRING_CAST_BIN == which) ? 2U : 10U);
    natural = (16U == base) ? (2U * (unsigned) esz)
      : ((2U == base) ? (8U * (unsigned) esz) : 1U);
    pad_e = (pad > natural) ? pad : natural;
    for (ii = 0; ii < ct; ii++) {
      value_t elem;
      value_t ofs;

      elem = value_clone(operand);
      ofs  = pfile_constant_get(pf, (variable_const_t) ii * esz,
          VARIABLE_DEF_NONE);
      items[ii] = VALUE_NONE;
      lens[ii]  = VALUE_NONE;
      if (elem && ofs) {
        value_def_set(elem, inner);
        value_baseofs_set(elem, ofs);
        items[ii] = jal_string_number_source_emit_ex(pf, elem, &lens[ii],
            base, pad_e);
      }
      value_release(ofs);
      value_release(elem);
      if (!items[ii]) {
        pfile_log(pf, PFILE_LOG_ERR,
            "cast: element %u failed to render", (unsigned) ii);
        while (ii) {
          ii--;
          value_release(lens[ii]);
          value_release(items[ii]);
        }
        value_release(operand);
        FREE(items);
        FREE(lens);
        return VALUE_NONE;
      }
    }
    value_release(operand);
    temp = jal_string_chain_var_get(pf);
    if (temp) {
      jal_string_concat_emit(pf, temp, items, lens, ct);
      value_lock(temp);
    }
    for (ii = 0; ii < ct; ii++) {
      value_release(lens[ii]);
      value_release(items[ii]);
    }
  }
  FREE(items);
  FREE(lens);
  return temp;
}

/* cast entry: CURRENT is the cast name, which has already FAILED
 * ordinary symbol resolution (jal_value_find returns clean FALSE for
 * the four names). Only the call shape `name(` is the cast; anything
 * else is the not-defined error. */
value_t jal_string_cast_parse_emit(pfile_t *pf)
{
  jal_string_cast_t which;
  const char       *name;
  char             *save;
  value_t           operand;
  unsigned          pad;
  value_t           result;

  jal_string_core_op_gate(pf);
  result   = VALUE_NONE;
  name = pf_token_get(pf, PF_TOKEN_CURRENT);
  if (!jal_string_cast_from_name(name, &which)) {
    return VALUE_NONE;
  }
  save = STRDUP(name);
  if (!save) {
    pfile_log_syserr(pf, ENOMEM);
    return VALUE_NONE;
  }
  pf_token_get(pf, PF_TOKEN_NEXT);
  if (!pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, "(")) {
    pfile_log(pf, PFILE_LOG_ERR,
        "expected '(' -- '%s' is not defined (reserved for the text "
        "cast)", save);
    FREE(save);
    return VALUE_NONE;
  }
  pf_token_get(pf, PF_TOKEN_NEXT);
  operand = jal_parse_expr(pf);
  pad = 0U;
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, ",")) {
    value_t padv;

    pf_token_get(pf, PF_TOKEN_NEXT);
    padv = jal_parse_expr(pf);
    if (padv) {
      if (!value_is_const(padv)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "constant expression expected (pad digits)");
      } else {
        pad = (unsigned) value_const_get(padv);
        if (pad > 128U) {
          pfile_log(pf, PFILE_LOG_ERR, "pad digits out of range");
          pad = 0U;
        }
      }
      value_release(padv);
    }
  }
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
    pf_token_get(pf, PF_TOKEN_NEXT);
  }
  if (!operand || pfile_errct_get(pf)) {
    value_release(operand);
    FREE(save);
    return VALUE_NONE;
  }

  /* string(s) on a string-typed operand is the identity */
  if ((_STRING_CAST_STRING == which)
      && jal_string_is_source(operand)
      && !value_is_array(operand)) {
    result = operand;
    FREE(save);
    return result;
  }

  if (value_is_const(operand)) {
    variable_const_t cn;
    unsigned        neg;
    variable_sz_t   sz;

    if (value_is_array(operand)) {
      variable_t        ovar;
      variable_def_t    odef;
      variable_def_member_t mbr;
      variable_def_t    inner;
      const char       *data;
      variable_ct_t     ct;
      char             *txt;
      unsigned          txtlen;
      unsigned          ii;
      value_t           rc;

      ovar = value_variable_get(operand);
      odef = value_def_get(operand);
      mbr = variable_def_member_get(odef);
      inner = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
      data = ovar ? variable_data_get(ovar) : 0;
      ct = mbr ? variable_def_member_ct_get(mbr) : 0;
      if (!data || !ct || (ct > 64U)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "cast: const array too large (limit 64 elements)");
        value_release(operand);
        FREE(save);
        return VALUE_NONE;
      }
      if (_STRING_CAST_STRING == which) {
        if (inner
          && (VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(inner))
          && (1 == variable_def_sz_get(inner))
          && !variable_def_flag_test(inner, VARIABLE_DEF_FLAG_BIT)) {
          rc = jal_string_text_const(pf, "cast", data, (unsigned) ct);
          value_release(operand);
          result = rc;
          FREE(save);
          return result;
        }
        pfile_log(pf, PFILE_LOG_ERR,
            "string(...) of a const array needs byte elements");
        value_release(operand);
        FREE(save);
        return VALUE_NONE;
      }
      /* hex/bin/dec of a const numeric array: element-wise render */
      if (!inner
        || (VARIABLE_DEF_TYPE_INTEGER != variable_def_type_get(inner))
        || variable_def_flag_test(inner, VARIABLE_DEF_FLAG_BIT)
        || (variable_def_sz_get(inner) > 4U)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "cast: array elements must be byte/word/dword");
        value_release(operand);
        FREE(save);
        return VALUE_NONE;
      }
      /* one[40] below caps each rendered element at 39 chars, so size the
       * buffer for the worst case (pad clamped there, natural <= 32). */
      txt = MALLOC((size_t) ct * 39U + 2U);
      if (!txt) {
        pfile_log_syserr(pf, ENOMEM);
        value_release(operand);
        FREE(save);
        return VALUE_NONE;
      }
      txtlen = 0;
      for (ii = 0; ii < (unsigned) ct; ii++) {
        variable_const_t ev;
        unsigned        esz;
        unsigned        eb;

        esz = variable_def_sz_get(inner);
        ev = 0;
        memcpy(&ev, data + ((size_t) ii * esz), esz);
        eb = (_STRING_CAST_HEX == which) ? 16U : 2U;
        {
          char           one[40];
          unsigned       od;
          unsigned       width;
          variable_const_t w2;
          unsigned       natural;

          natural = (16U == eb) ? (2U * esz) : ((2U == eb) ? (8U * esz) : 1U);
          width = (pad > natural) ? pad : natural;
          if (width > (unsigned) (sizeof(one) - 1U)) {
            width = (unsigned) (sizeof(one) - 1U);
          }
          w2 = ev;
          od = 0;
          do {
            one[od++] = (char) ('0' + (int) (w2 % (variable_const_t) eb));
            w2 /= (variable_const_t) eb;
          } while (w2 != 0U);
          while (od < width) {
            one[od++] = '0';
          }
          while (od > 0U) {
            char ch = one[--od];
            if ((ch > '9') && (ch < 'a')) {
              ch = (char) ('a' + (ch - '9') - 1);
            }
            txt[txtlen++] = ch;
          }
        }
      }
      rc = jal_string_text_const(pf, "cast", txt, txtlen);
      FREE(txt);
      value_release(operand);
      result = rc;
      FREE(save);
      return result;
    }
    if (VARIABLE_DEF_TYPE_FLOAT == value_type_get(operand)) {
      value_t rc;

      if ((_STRING_CAST_HEX == which)
        || (_STRING_CAST_BIN == which)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "%s(...) of a float is not supported", save);
        value_release(operand);
        FREE(save);
        return VALUE_NONE;
      }
      rc = jal_string_float_const_source_emit(pf,
          value_const_float_get(operand));
      value_release(operand);
      result = rc;
      FREE(save);
      return result;
    }
    cn = value_const_get(operand);
    neg = 0U;
    sz = 1;
    if (value_is_signed(operand)
        && (0 != (cn >> (VARIABLE_CONST_BIT_CT - 1)))) {
      cn = (~cn) + 1U;
      neg = 1U;
    }
    /* natural width from the VALUE's magnitude -- universal const defs
     * are 16 bytes and would pad every hex to 32 digits */
    while ((sz < 8U) && (0U != (cn >> (8U * (unsigned) sz)))) {
      sz++;
    }
    {
      value_t rc;
      unsigned base;

      base = (_STRING_CAST_HEX == which) ? 16U : 2U;
      rc = (_STRING_CAST_STRING == which)
        ? jal_string_number_const_source_emit(pf, cn, neg)
        : jal_string_const_int_text(pf, cn, neg, sz, base, pad);
      value_release(operand);
      result = rc;
      FREE(save);
      return result;
    }
  }

  /* stage 2: runtime scalars render through the generalized number
   * machinery into a compiler heap-string cell; runtime arrays render
   * per element (stage 2b) */
  if (value_is_array(operand)) {
    result = jal_string_cast_runtime_array(pf, operand, which, pad);
    FREE(save);
    return result;
  }
  {
    unsigned base;

    base = (_STRING_CAST_HEX == which) ? 16U
      : ((_STRING_CAST_BIN == which) ? 2U : 10U);
    result = jal_string_cast_runtime_result(pf, operand, base, pad);
    FREE(save);
    return result;
  }
}

/* `max_len` of the truncating helpers must be an integer.  One-character
 * literals keep their documented char-code meaning (string_fix turns them
 * into a scalar); dynamic/fixed/const strings, multi-character literals,
 * floats and pointers are not lengths and used to be passed through as
 * the index operand. */
static boolean_t jal_string_builtin_max_ok(pfile_t *pf, value_t max)
{
  variable_def_t      def;
  variable_def_type_t type;

  if (!max) {
    return BOOLEAN_FALSE;
  }
  (void) pfile_expr_string_fix(pf, max);
  def = value_def_get(max);
  type = def ? variable_def_type_get(def) : VARIABLE_DEF_TYPE_NONE;
  if ((VARIABLE_DEF_TYPE_INTEGER != type)
      && (VARIABLE_DEF_TYPE_BOOLEAN != type)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "integer expression expected for max_len");
    return BOOLEAN_FALSE;
  }
  return BOOLEAN_TRUE;
}

#if JALV2_STRING_OUTLINE_CALLS

/*
 * NAME
 *   jal_string_forwarder_call_emit
 *
 * DESCRIPTION
 *   Emit a machine CALL to the outlined `strings_dynamic` forwarder for a
 *   public `string_*` helper instead of expanding the builtin body at this
 *   site: one shared body in program flash plus a short call, the same
 *   contract `string_heap_compact` already uses.
 *
 * PARAMETERS
 *   pf   : pfile handle
 *   name : token spelling; only the PUBLIC name outlines
 *   dst  : dynamic destination (already parsed and validated)
 *   src  : source string / byte array (VALUE_NONE for string_truncate)
 *   max  : max_len (VALUE_NONE when the helper has no max_len)
 *
 * RETURN
 *   the call result value, or VALUE_NONE when this site must keep the
 *   inline builtin: internal `_string_*` spelling, no forwarder compiled in,
 *   a formal list that is not the expected shape, or an actual the outlined
 *   call cannot hand over unchanged (fixed/literal append source, self
 *   append, byte-array length unknown).
 *
 * NOTES
 *   `_string_*` must never outline: the forwarder body itself spells the
 *   builtin that way, so outlining it would call the forwarder from inside
 *   its own body (heap_compact had exactly this recursion bug).
 */
static value_t jal_string_forwarder_call_emit(pfile_t *pf, const char *name,
    value_t dst, value_t src, value_t max)
{
  pfile_proc_t          *proc;
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        rdef;
  variable_def_t        ddef;
  variable_def_t        sdef;
  size_t                param_ct;
  size_t                want_ct;
  value_t              *parms;
  value_t               call_val;
  value_t               result;
  value_t               len;
  boolean_t             is_append;
  boolean_t             is_append_truncate;
  boolean_t             is_truncate;
  boolean_t             is_from_array;
  boolean_t             is_from_array_truncate;
  boolean_t             is_to_array;
  boolean_t             is_to_array_truncate;

  result = VALUE_NONE;
  len = VALUE_NONE;
  parms = 0;
  if (!name || ('_' == name[0]) || !dst) {
    return VALUE_NONE;
  }
  is_append = (0 == strcmp(name, "string_append"));
  is_append_truncate = (0 == strcmp(name, "string_append_truncate"));
  is_truncate = (0 == strcmp(name, "string_truncate"));
  is_from_array = (0 == strcmp(name, "string_from_array"));
  is_from_array_truncate = (0 == strcmp(name, "string_from_array_truncate"));
  is_to_array = (0 == strcmp(name, "string_to_array"));
  is_to_array_truncate = (0 == strcmp(name, "string_to_array_truncate"));
  if (!is_append && !is_append_truncate && !is_truncate
      && !is_from_array && !is_from_array_truncate
      && !is_to_array && !is_to_array_truncate) {
    /* `string_heap_compact` outlines through its own path above. */
    return VALUE_NONE;
  }
  if (is_append || is_append_truncate || is_truncate || is_from_array
      || is_from_array_truncate) {
    /* the outlined call grows/moves DST at the CALLER's site: record the
     * destination actual, so the clone alias gate can compare it with the
     * caller's string instead of seeing the unnamed catch-all */
    jal_string_note_realloc_dst(pf, dst);
  }
  if (is_to_array || is_to_array_truncate) {
    /* the wrapper writes through an `in` byte-array formal; a literal or
     * fixed string source would be marshalled through a chain cell, which
     * the inline builtin never needed */
    if (!jal_string_is_dynamic(src) || jal_string_pointer_is(src)) {
      return VALUE_NONE;
    }
    /* the `in` direction lets the call machinery bind actuals an `out`
     * formal would refuse (a const/ROM array).  Never outline those:
     * falling back to the inline path keeps its `assign to constant`
     * diagnostic (the call itself would silently store to ROM). */
    if (value_is_const(dst) || value_is_lookup(dst)
        || (value_vflag_test(dst, VARIABLE_FLAG_READ)
            && !value_vflag_test(dst, VARIABLE_FLAG_WRITE))) {
      return VALUE_NONE;
    }
  }
  if (is_append || is_append_truncate) {
    /* A fixed/literal source would be marshalled through a heap cell at the
     * call site (extra code AND a heap block the inline path never needed);
     * a self append relies on the inline same-storage check. */
    if (!jal_string_is_dynamic(src) || jal_string_pointer_is(src)
        || jal_string_same_dynamic_storage(dst, src)) {
      return VALUE_NONE;
    }
  }
  proc = pfile_proc_find(pf, PFILE_LOG_NONE, name);
  if (!proc) {
    proc = jal_string_proc_find_deep(pf->proc_root, name);
  }
  if (!proc) {
    return VALUE_NONE;
  }
  def = pfile_proc_def_get(proc);
  param_ct = 0;
  for (mbr = variable_def_member_get(def); mbr;
       mbr = variable_def_member_link_get(mbr)) {
    param_ct++;
  }
  if (is_append) {
    want_ct = 3U;          /* return, dst, src               */
  } else if (is_append_truncate) {
    want_ct = 4U;          /* return, dst, src, max_len      */
  } else if (is_truncate) {
    want_ct = 3U;          /* return, dst, max_len           */
  } else if (is_from_array) {
    want_ct = 4U;          /* return, dst, count, array      */
  } else if (is_from_array_truncate) {
    want_ct = 5U;          /* return, dst, count, array, max */
  } else if (is_to_array) {
    want_ct = 4U;          /* return, count, array, src      */
  } else {
    want_ct = 5U;          /* return, count, array, src, max */
  }
  if (param_ct != want_ct) {
    return VALUE_NONE;
  }
  mbr = variable_def_member_get(def);
  rdef = variable_def_member_def_get(mbr);
  mbr = mbr ? variable_def_member_link_get(mbr) : 0;
  ddef = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  mbr = mbr ? variable_def_member_link_get(mbr) : 0;
  sdef = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  if (!rdef || !variable_def_flag_test(rdef, VARIABLE_DEF_FLAG_OUT)) {
    return VALUE_NONE;
  }
  if (is_to_array || is_to_array_truncate) {
    /* member 1 is the hidden array count, member 2 the array pointer and
     * member 3 the source string */
    variable_def_t adef;
    variable_def_t sdef2;

    if (!ddef
        || (VARIABLE_DEF_TYPE_INTEGER != variable_def_type_get(ddef))) {
      return VALUE_NONE;
    }
    /* mbr is member 2 (the array pointer); the source is member 3 */
    adef = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
    mbr = mbr ? variable_def_member_link_get(mbr) : 0;
    sdef2 = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
    if (!adef
        || (VARIABLE_DEF_TYPE_POINTER != variable_def_type_get(adef))
        || !sdef2
        || !variable_def_flag_test(sdef2,
             VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
      return VALUE_NONE;
    }
  } else if (!ddef
      || !variable_def_flag_test(ddef,
           VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
    return VALUE_NONE;
  }
  if ((is_append || is_append_truncate) && !sdef) {
    return VALUE_NONE;
  }
  parms = CALLOC(want_ct, sizeof(*parms));
  if (!parms) {
    pfile_log_syserr(pf, ENOMEM);
    return VALUE_NONE;
  }
  result = pfile_value_temp_get_from_def(pf, rdef);
  if (!result) {
    FREE(parms);
    return VALUE_NONE;
  }
  parms[0] = result;
  if (is_to_array || is_to_array_truncate) {
    /* dst is the byte array: its element count is the formal's hidden
     * count slot, then the array pointer, then the source string */
    len = jal_string_byte_array_byte_length_get(pf, dst);
    if (!len) {
      value_release(result);
      FREE(parms);
      return VALUE_NONE;
    }
    parms[1] = len;
    value_lock(dst);
    parms[2] = dst;
    value_lock(src);
    parms[3] = src;
    if (is_to_array_truncate) {
      value_lock(max);
      parms[4] = max;
    }
  } else if (is_append || is_append_truncate) {
    value_lock(dst);
    parms[1] = dst;
    value_lock(src);
    parms[2] = src;
    if (is_append_truncate) {
      value_lock(max);
      parms[3] = max;
    }
  } else if (is_truncate) {
    value_lock(dst);
    parms[1] = dst;
    value_lock(max);
    parms[2] = max;
  } else {
    value_lock(dst);
    parms[1] = dst;
    len = jal_string_byte_array_byte_length_get(pf, src);
    if (!len) {
      value_release(dst);
      value_release(result);
      FREE(parms);
      return VALUE_NONE;
    }
    parms[2] = len;
    value_lock(src);
    parms[3] = src;
    if (is_from_array_truncate) {
      value_lock(max);
      parms[4] = max;
    }
  }
  call_val = jal_string_jal_proc_call_value_get(pf, name);
  if (!call_val) {
    value_release(src);
    value_release(max);
    value_release(dst);
    value_release(len);
    value_release(result);
    FREE(parms);
    return VALUE_NONE;
  }
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_CALL, CMD_BRANCHCOND_NONE,
      LABEL_NONE, VALUE_NONE, call_val, parms);
  value_lock(result);
  return result;
}

#endif /* JALV2_STRING_OUTLINE_CALLS */

value_t jal_string_builtin_parse_emit(pfile_t *pf, const char *name)
{
  char    name_buf[40];
  value_t dst;
  value_t src;
  value_t max;
  value_t result;
  boolean_t is_append;
  boolean_t is_append_truncate;
  boolean_t is_truncate;
  boolean_t is_from_array;
  boolean_t is_from_array_truncate;
  boolean_t is_to_array;
  boolean_t is_to_array_truncate;
  boolean_t is_heap_compact;

  jal_string_core_op_gate(pf);
  /* `name` points into the token buffer and the argument parse below
   * overwrites it: keep a copy for the outline decision. */
  name_buf[0] = 0;
  if (name) {
    strncpy(name_buf, name, sizeof(name_buf) - 1);
    name_buf[sizeof(name_buf) - 1] = 0;
  }
  dst = VALUE_NONE;
  src = VALUE_NONE;
  max = VALUE_NONE;
  result = VALUE_NONE;
  is_append = jal_string_builtin_pub_internal_eq(name, "string_append");
  is_append_truncate = jal_string_builtin_pub_internal_eq(name,
      "string_append_truncate");
  is_truncate = jal_string_builtin_pub_internal_eq(name, "string_truncate");
  is_from_array = jal_string_builtin_pub_internal_eq(name,
      "string_from_array");
  is_from_array_truncate = jal_string_builtin_pub_internal_eq(name,
      "string_from_array_truncate");
  is_to_array = jal_string_builtin_pub_internal_eq(name, "string_to_array");
  is_to_array_truncate = jal_string_builtin_pub_internal_eq(name,
      "string_to_array_truncate");
  is_heap_compact = jal_string_builtin_pub_internal_eq(name,
      "string_heap_compact");
  pf_token_get(pf, PF_TOKEN_NEXT);
  if (!jal_string_builtin_sep_get(pf, "(")) {
    return VALUE_NONE;
  }
  if (is_heap_compact) {
    cmd_t nopc;

    jal_string_note_realloc(pf);   /* compaction can move any block */
    result = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_BOOLEAN, 1U);
    if (VALUE_NONE == result) {
      pfile_log_syserr(pf, ENOMEM);
      return VALUE_NONE;
    }
    if (!jal_string_builtin_sep_get(pf, ")")) {
      pfile_log(pf, PFILE_LOG_ERR,
          "string_heap_compact() / _string_heap_compact() has no parameters");
      value_release(result);
      return VALUE_NONE;
    }
#if JALV2_STRING_HEAP_COMPACT_CALL
    /* Only the public builtin may outline to `CALL string_heap_compact`.
     * `_string_heap_compact()` is what the strings_dynamic wrappers call from the
     * wrapper body; it must stay NOP+defer or we recurse into the same JAL
     * procedure instead of expanding the pcode (gpsim: compact “fails”). */
    if (0 == strcmp(name_buf, "string_heap_compact")
        && jal_string_heap_compact_jal_call_emit(pf, result)) {
      goto done;
    }
#endif
    nopc = cmd_alloc(CMD_TYPE_NOP, 0U);
    if (CMD_NONE == nopc) {
      pfile_log_syserr(pf, ENOMEM);
      value_release(result);
      return VALUE_NONE;
    }
    pfile_cmd_add(pf, nopc);
    pfile_str_heap_defer_add(pf, nopc, result);
    goto done;
  }
  if (is_append_truncate || is_append || is_truncate || is_from_array
      || is_from_array_truncate) {
    dst = jal_parse_value(pf, JAL_PARSE_VALUE_TYPE_LVALUE);
    if (!dst || !jal_string_is_dynamic(dst)) {
      pfile_log(pf, PFILE_LOG_ERR, "dynamic string destination expected");
      goto done;
    }
  } else {
    dst = jal_parse_value(pf, JAL_PARSE_VALUE_TYPE_LVALUE);
    if (!dst || !jal_string_builtin_byte_array_arg_ok(dst)) {
      pfile_log(pf, PFILE_LOG_ERR, "byte array destination expected");
      goto done;
    }
  }
  if (!jal_string_builtin_sep_get(pf, ",")) {
    goto done;
  }
  if (is_truncate) {
    max = jal_parse_expr(pf);
    if (!max || !jal_string_builtin_max_ok(pf, max)) {
      goto done;
    }
    {
      value_t nmax;

      nmax = jal_string_max_index_coerce(pf, max);
      if (nmax != max) {
        value_release(max);
        max = nmax;
      }
    }
    if (jal_string_builtin_sep_get(pf, ")")) {
      jal_string_silent_truncate_begin(pf);
      result = jal_string_truncate_emit(pf, dst, max);
      jal_string_silent_truncate_end(pf);
    }
    goto done;
  }
  if (is_from_array || is_from_array_truncate) {
    /* Keep `byte in name[]` as POINTER (do not rvalue-deref to a scalar). */
    pfile_parse_call_data_ptr_arg_push(pf);
  }
  src = jal_parse_expr(pf);
  if (is_from_array || is_from_array_truncate) {
    pfile_parse_call_data_ptr_arg_pop(pf);
  }
  if (!src) {
    goto done;
  }
  if (is_append_truncate || is_append || is_to_array
      || is_to_array_truncate) {
    if (!jal_string_is_source(src)) {
      pfile_log(pf, PFILE_LOG_ERR, "string source expected");
      goto done;
    }
  } else if (!jal_string_builtin_byte_array_arg_ok(src)) {
    pfile_log(pf, PFILE_LOG_ERR, "byte array source expected");
    goto done;
  }
  if (is_append_truncate || is_from_array_truncate
      || is_to_array_truncate) {
    if (!jal_string_builtin_sep_get(pf, ",")) {
      goto done;
    }
    max = jal_parse_expr(pf);
    if (!max || !jal_string_builtin_max_ok(pf, max)) {
      goto done;
    }
    {
      value_t nmax;

      nmax = jal_string_max_index_coerce(pf, max);
      if (nmax != max) {
        value_release(max);
        max = nmax;
      }
    }
  }
  if (!jal_string_builtin_sep_get(pf, ")")) {
    goto done;
  }
  if (is_append || is_append_truncate || is_truncate || is_from_array
      || is_from_array_truncate) {
    jal_string_note_realloc_dst(pf, dst);
  }
#if JALV2_STRING_OUTLINE_CALLS
  /*
   * Public `string_*`: one shared forwarder body in flash plus a CALL here,
   * instead of expanding the builtin body at every call site.  Falls back to
   * the inline path when the forwarder is missing or an actual cannot be
   * handed over unchanged (see jal_string_forwarder_call_emit).
   */
  {
    value_t outlined;

    outlined = jal_string_forwarder_call_emit(pf, name_buf, dst, src, max);
    if (outlined) {
      result = outlined;
      goto done;
    }
  }
#endif /* JALV2_STRING_OUTLINE_CALLS */
  jal_string_silent_truncate_begin(pf);
  if (is_append) {
    result = jal_string_append_emit(pf, dst, src);
  } else if (is_append_truncate) {
    result = jal_string_append_truncate_emit(pf, dst, src, max);
  } else if (is_from_array) {
    result = jal_string_from_array_emit(pf, dst, src, VALUE_NONE,
        BOOLEAN_FALSE);
  } else if (is_from_array_truncate) {
    result = jal_string_from_array_emit(pf, dst, src, max, BOOLEAN_TRUE);
  } else if (is_to_array) {
    result = jal_string_to_array_emit(pf, dst, src, VALUE_NONE,
        BOOLEAN_FALSE);
  } else if (is_to_array_truncate) {
    result = jal_string_to_array_emit(pf, dst, src, max, BOOLEAN_TRUE);
  }
  jal_string_silent_truncate_end(pf);

done:
  value_release(max);
  value_release(src);
  value_release(dst);
  return result;
}

static value_t jal_str_cpt_wk_bofs(pfile_t *pf, value_t row, unsigned c)
{
  value_t r2;
  value_t r4;
  value_t r8;
  value_t base;
  value_t cval;
  value_t a;

  UNUSED(pf);
  /* Byte offset of field c in row: row * 8 + c * 2 (four little-endian u16). */
  r2  = jal_string_binary_emit(pf, OPERATOR_ADD, row, row);
  r4  = jal_string_binary_emit(pf, OPERATOR_ADD, r2, r2);
  value_release(r2);
  r8  = jal_string_binary_emit(pf, OPERATOR_ADD, r4, r4);
  value_release(r4);
  base = r8;
  if (0U == c) {
    return base;
  }
  cval = jal_string_const_get(pf, (variable_const_t)(c * 2U));
  a    = jal_string_binary_emit(pf, OPERATOR_ADD, base, cval);
  value_release(base);
  value_release(cval);
  return a;
}

/* Read u16 from work-table byte offset (always 2 bytes); see `wk_bofs`. */
static value_t jal_str_cpt_wk_load_u16(pfile_t *pf, value_t w, value_t bofs)
{
  value_t lo;
  value_t b1;
  value_t hi;
  value_t sh;
  value_t hi8;

  lo = jal_string_index_byte_lvalue_get(pf, w, value_clone(bofs));
  b1 = jal_string_add_const(pf, bofs, 1);
  hi = jal_string_index_byte_lvalue_get(pf, w, b1);
  value_release(b1);
  sh = jal_string_const_get(pf, 8);
  hi8 = jal_string_binary_emit(pf, OPERATOR_SHIFT_LEFT, hi, sh);
  value_release(sh);
  return jal_string_binary_emit(pf, OPERATOR_ADD, lo, hi8);
}

/* Write u16 to work-table byte offset (always 2 bytes, little-endian). */
static void jal_str_cpt_wk_store_u16(pfile_t *pf, value_t w, value_t bofs,
    value_t val)
{
  value_t l0;
  value_t b1;
  value_t l1;
  value_t v0;
  value_t sh;
  value_t sr;
  value_t v1c;

  l0 = jal_string_index_byte_lvalue_get(pf, w, value_clone(bofs));
  b1 = jal_string_add_const(pf, bofs, 1);
  l1 = jal_string_index_byte_lvalue_get(pf, w, b1);
  value_release(b1);
  v0 = value_clone(val);
  value_def_set(v0, jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE));
  jal_string_assign_value(pf, l0, v0);
  value_release(v0);
  sh = jal_string_const_get(pf, 8);
  sr = jal_string_binary_emit(pf, OPERATOR_SHIFT_RIGHT, val, sh);
  value_release(sh);
  v1c = value_clone(sr);
  value_release(sr);
  value_def_set(v1c, jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE));
  jal_string_assign_value(pf, l1, v1c);
  value_release(v1c);
  value_release(l1);
  value_release(l0);
}

static value_t jal_str_cpt_wk_get(pfile_t *pf, value_t w, value_t row,
    unsigned c)
{
  value_t bofs;
  value_t v;

  bofs = jal_str_cpt_wk_bofs(pf, row, c);
  if (2U == jal_string_current_index_size_get(pf)) {
    v = jal_string_index_load_emit(pf, w, bofs);
  } else {
    v = jal_str_cpt_wk_load_u16(pf, w, bofs);
  }
  value_release(bofs);
  return v;
}

static void jal_str_cpt_wk_set(pfile_t *pf, value_t w, value_t row,
    unsigned c, value_t val)
{
  value_t bofs;

  bofs = jal_str_cpt_wk_bofs(pf, row, c);
  if (2U == jal_string_current_index_size_get(pf)) {
    jal_string_index_store_emit(pf, w, bofs, val);
  } else {
    jal_str_cpt_wk_store_u16(pf, w, bofs, val);
  }
  value_release(bofs);
}

static void jal_str_cpt_wk_row_swap_emit(pfile_t *pf, value_t w, value_t ra,
    value_t rb)
{
  value_t  v;
  value_t  v2;
  unsigned bi;

  for (bi = 0U; bi < 4U; bi++) {
    v  = jal_str_cpt_wk_get(pf, w, ra, bi);
    v2 = jal_str_cpt_wk_get(pf, w, rb, bi);
    jal_str_cpt_wk_set(pf, w, ra, bi, v2);
    jal_str_cpt_wk_set(pf, w, rb, bi, v);
    value_release(v2);
    value_release(v);
  }
}

/* Compaction prefix sums and heap block offsets can exceed 255 while
 * still using pragma string index byte temps; widen selected
 * accumulators. */
static value_t jal_string_heap_cpt_u16_temp_get(pfile_t *pf)
{
  return pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_INTEGER,
      (variable_sz_t) 2);
}

/* Assign a byte-sized dynamic value into a u16 temp without narrowing the
 * destination (plain ASSIGN from byte can shrink the temp's def so later
 * `src_base + k` is emitted as a byte add and FSR indexing wraps past 255). */
static void jal_string_heap_cpt_u16_assign_from_byte(pfile_t *pf, value_t dst_w,
    value_t src_b)
{
  value_t zword;

  zword = pfile_constant_get(pf, 0, value_def_get(dst_w));
  jal_string_assign_value(pf, dst_w, zword);
  value_release(zword);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &dst_w, dst_w, src_b);
}

static void jal_str_cpt_heap_block_copy_emit(pfile_t *pf, value_t src0,
    value_t d0, value_t blen)
{
  label_t loop;
  label_t done;
  value_t k;
  value_t src_base;
  value_t dst_base;
  value_t sum_src;
  value_t sum_dst;
  value_t sbyte;
  value_t dbyte;
  value_t one;
  value_t z;

  loop = pfile_label_alloc(pf, 0U);
  done = pfile_label_alloc(pf, 0U);
  k        = jal_string_heap_cpt_u16_temp_get(pf);
  src_base = jal_string_heap_cpt_u16_temp_get(pf);
  dst_base = jal_string_heap_cpt_u16_temp_get(pf);
  sum_src  = jal_string_heap_cpt_u16_temp_get(pf);
  sum_dst  = jal_string_heap_cpt_u16_temp_get(pf);
  one  = jal_string_const_get(pf, 1);
  z    = pfile_constant_get(pf, 0, value_def_get(k));
  sbyte = VALUE_NONE;
  dbyte = VALUE_NONE;
  jal_string_heap_cpt_u16_assign_from_byte(pf, src_base, src0);
  jal_string_heap_cpt_u16_assign_from_byte(pf, dst_base, d0);
  jal_string_assign_value(pf, k, z);
  value_release(z);
  pfile_cmd_label_add(pf, loop);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, k, blen,
      CMD_BRANCHCOND_TRUE, done);
  /* `src_base + k` / `dst_base + k` can exceed 255. Route ADD into preallocated
   * u16 temps so the cmd destination is word-sized; a fresh byte temp from
   * `jal_string_binary_emit` can truncate the sum before FSR setup. */
  pfile_cmd_op_add(pf, OPERATOR_ADD, &sum_src, src_base, k);
  sbyte = jal_string_heap_elem_get(pf, sum_src);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &sum_dst, dst_base, k);
  dbyte = jal_string_heap_elem_get(pf, sum_dst);
  jal_string_assign_value(pf, dbyte, sbyte);
  value_release(dbyte);
  value_release(sbyte);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &k, k, one);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      loop, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, done);
  value_release(one);
  value_release(sum_dst);
  value_release(sum_src);
  value_release(dst_base);
  value_release(src_base);
  value_release(k);
  label_release(done);
  label_release(loop);
}

static value_t jal_str_cpt_work_ensure(pfile_t *pf, size_t row_ct)
{
  value_t         wk;
  variable_t      v;
  variable_def_t  bd;
  variable_def_t  ad;
  result_t         rc;
  size_t          needb;
  variable_ct_t   elem_ct;

  wk = pfile_value_find(pf, PFILE_LOG_NONE, "_pfile_strc_cpt");
  if (VALUE_NONE != wk) {
    return wk;
  }
  if (0U == jal_string_current_index_size_get(pf) || 0U == row_ct) {
    return VALUE_NONE;
  }
  needb = 8U * row_ct;
  if (needb > (size_t) UINT32_MAX) {
    pfile_log(pf, PFILE_LOG_ERR,
        "string_heap_compact: work table is %lu bytes (8 * handle_count), "
        "exceeding internal limit %lu",
        (unsigned long) needb, (unsigned long) (size_t) UINT32_MAX);
    return VALUE_NONE;
  }
  elem_ct = (variable_ct_t) needb;
  v   = VARIABLE_NONE;
  bd  = jal_string_byte_def_alloc(VARIABLE_DEF_FLAG_NONE);
  ad  = variable_def_alloc(0U, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_NONE, 0U);
  if (!bd || !ad) {
    pfile_log_syserr(pf, ENOMEM);
    if (ad) {
      variable_def_free(ad);
    }
    if (bd) {
      variable_def_free(bd);
    }
    return VALUE_NONE;
  }
  if (RESULT_OK != variable_def_member_add(ad, 0, bd, elem_ct)) {
    pfile_log_syserr(pf, ENOMEM);
    variable_def_free(ad);
    return VALUE_NONE;
  }
  rc = pfile_variable_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL,
      "_pfile_strc_cpt", ad, VARIABLE_NONE, &v);
  if (RESULT_OK != rc) {
    pfile_log_syserr(pf, rc);
    variable_def_free(ad);
    return VALUE_NONE;
  }
  wk = value_alloc(v);
  variable_release(v);
  return wk;
}

static void jal_str_cpt_bubble_sort_emit(pfile_t *pf, value_t w, value_t nmo,
    value_t i, value_t j, value_t inlim)
{
  label_t  ohead;
  label_t  oend;
  label_t  ihead;
  label_t  oiinc;
  label_t  swap_lbl;
  label_t  jjoin;
  value_t  a0;
  value_t  b0;
  value_t  onev;
  value_t  rb;
  value_t  limi;
  value_t  z;

  ohead    = pfile_label_alloc(pf, 0U);
  oend     = pfile_label_alloc(pf, 0U);
  ihead    = pfile_label_alloc(pf, 0U);
  oiinc    = pfile_label_alloc(pf, 0U);
  swap_lbl = pfile_label_alloc(pf, 0U);
  jjoin    = pfile_label_alloc(pf, 0U);
  onev     = jal_string_const_get(pf, 1U);
  z        = jal_string_const_get(pf, 0U);
  jal_string_assign_value(pf, i, z);
  pfile_cmd_label_add(pf, ohead);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, i, nmo, CMD_BRANCHCOND_TRUE,
      oend);
  limi = jal_string_binary_emit(pf, OPERATOR_SUB, nmo, i);
  jal_string_assign_value(pf, inlim, limi);
  /* limi: pfile already releases assign-source in jal_string_assign_value */
  jal_string_assign_value(pf, j, z);
  pfile_cmd_label_add(pf, ihead);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, j, inlim, CMD_BRANCHCOND_TRUE,
      oiinc);
  rb = jal_string_add_const(pf, j, 1U);
  a0 = jal_str_cpt_wk_get(pf, w, j, 0U);
  b0 = jal_str_cpt_wk_get(pf, w, rb, 0U);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GT, a0, b0, CMD_BRANCHCOND_TRUE,
      swap_lbl);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE, jjoin,
      VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, swap_lbl);
  jal_str_cpt_wk_row_swap_emit(pf, w, j, rb);
  pfile_cmd_label_add(pf, jjoin);
  value_release(b0);
  value_release(a0);
  value_release(rb);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &j, j, onev);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE, ihead,
      VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, oiinc);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &i, i, onev);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE, ohead,
      VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, oend);
  value_release(z);
  value_release(onev);
  label_release(jjoin);
  label_release(swap_lbl);
  label_release(oiinc);
  label_release(ihead);
  label_release(oend);
  label_release(ohead);
}

/* endu_out: 16-bit packed tail after prefix (sum of block sizes). Used by
 * free_tail; must not use a byte temp — totals can reach heap_sz (255) with
 * non-zero remainder in intermediate sums, and byte acc would truncate. */
static void jal_str_cpt_prefix_emit(pfile_t *pf, value_t w, value_t n,
    value_t k, value_t endu_out)
{
  label_t  head;
  label_t  end;
  value_t  bsz;
  value_t  nnew;
  value_t  onev;
  value_t  z;
  value_t  acc16;

  bsz  = VALUE_NONE;
  nnew = VALUE_NONE;
  head = pfile_label_alloc(pf, 0U);
  end  = pfile_label_alloc(pf, 0U);
  acc16 = jal_string_heap_cpt_u16_temp_get(pf);
  onev = jal_string_const_get(pf, 1U);
  z    = jal_string_const_get(pf, 0U);
  jal_string_assign_value(pf, k, z);
  jal_string_assign_value(pf, acc16, z);
  pfile_cmd_label_add(pf, head);
  value_release(z);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, k, n, CMD_BRANCHCOND_TRUE,
      end);
  bsz  = jal_str_cpt_wk_get(pf, w, k, 1U);
  jal_str_cpt_wk_set(pf, w, k, 2U, acc16);
  nnew = jal_string_binary_emit(pf, OPERATOR_ADD, acc16, bsz);
  /* bsz: pfile released as operand of add; nnew: released as assign source */
  jal_string_assign_value(pf, acc16, nnew);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &k, k, onev);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE, head,
      VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, end);
  jal_string_assign_value(pf, endu_out, acc16);
  value_release(acc16);
  value_release(onev);
  label_release(end);
  label_release(head);
}

static void jal_str_cpt_moves_emit(pfile_t *pf, value_t w, value_t n,
    value_t nmo, value_t mi, value_t krow)
{
  label_t  mhead;
  label_t  mdone;
  label_t  mskip;
  value_t  oold;
  value_t  nnewv;
  value_t  bsz;
  value_t  onev;
  value_t  z;
  value_t  subv;

  mhead  = pfile_label_alloc(pf, 0U);
  mdone  = pfile_label_alloc(pf, 0U);
  mskip  = pfile_label_alloc(pf, 0U);
  oold   = VALUE_NONE;
  nnewv  = VALUE_NONE;
  bsz    = VALUE_NONE;
  onev   = jal_string_const_get(pf, 1U);
  z      = jal_string_const_get(pf, 0U);
  jal_string_assign_value(pf, mi, z);
  pfile_cmd_label_add(pf, mhead);
  value_release(z);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, mi, n, CMD_BRANCHCOND_TRUE,
      mdone);
  subv = jal_string_binary_emit(pf, OPERATOR_SUB, nmo, mi);
  jal_string_assign_value(pf, krow, subv);
  /* subv: released as assign source */
  oold  = jal_str_cpt_wk_get(pf, w, krow, 0U);
  nnewv = jal_str_cpt_wk_get(pf, w, krow, 2U);
  bsz   = jal_str_cpt_wk_get(pf, w, krow, 1U);
  jal_string_branch_if_value_cmp(pf, OPERATOR_EQ, oold, nnewv,
      CMD_BRANCHCOND_TRUE, mskip);
  jal_str_cpt_heap_block_copy_emit(pf, oold, nnewv, bsz);
  pfile_cmd_label_add(pf, mskip);
  value_release(bsz);
  value_release(nnewv);
  value_release(oold);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &mi, mi, onev);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE, mhead,
      VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, mdone);
  value_release(onev);
  label_release(mskip);
  label_release(mdone);
  label_release(mhead);
}

/* rem = heap_sz - endu. If rem is too small for a free block header, no new
 * node. Else one node: [next, cap, len] = fmax, (rem - header), 0 at endu.
 * Header is 3 index fields (3 * isz) bytes, matching the allocator. */
static void jal_str_cpt_free_tail_emit(pfile_t *pf, value_t endu,
    variable_const_t hsz, variable_const_t fmax, variable_sz_t isz)
{
  label_t  lsmall;
  label_t  ldone;
  value_t  c4;
  value_t  t3;
  value_t  fhsz;
  value_t  frem;
  value_t  fnon;
  value_t  fcapc;
  value_t  fzer;
  value_t  o1;
  value_t  o2;
  value_t  fhv;
  variable_const_t  hdr3;

  hdr3   = (variable_const_t)(3U * (unsigned)isz);
  lsmall = pfile_label_alloc(pf, 0U);
  ldone  = pfile_label_alloc(pf, 0U);
  c4     = jal_string_const_get(pf, (variable_const_t)(hdr3 + 1U));
  fhsz   = jal_string_index_const_get(pf, hsz);
  frem   = jal_string_binary_emit(pf, OPERATOR_SUB, fhsz, endu);
  value_release(fhsz);
  /* endu: still the running compact tail. frem, c4, t3: pfile in branch/sub. */
  jal_string_branch_if_value_cmp(pf, OPERATOR_LT, frem, c4, CMD_BRANCHCOND_TRUE,
      lsmall);
  value_release(c4);
  t3     = jal_string_const_get(pf, hdr3);
  fcapc  = jal_string_binary_emit(pf, OPERATOR_SUB, frem, t3);
  value_release(frem);
  value_release(t3);
  fnon   = jal_string_index_const_get(pf, fmax);
  fzer   = jal_string_const_get(pf, 0U);
  o1     = jal_string_add_const(pf, endu, (unsigned)isz);
  o2     = jal_string_add_const(pf, endu, (unsigned)(2U * (unsigned)isz));
  jal_string_heap_index_set(pf, endu, fnon);
  value_release(fnon);
  jal_string_heap_index_set(pf, o1, fcapc);
  value_release(fcapc);
  jal_string_heap_index_set(pf, o2, fzer);
  value_release(fzer);
  value_release(o1);
  value_release(o2);
  fhv  = jal_string_named_value_get(pf, _STRING_FREE_HEAD_NAME);
  t3  = endu;
  value_lock(t3);
  jal_string_assign_value(pf, fhv, t3);
  value_release(fhv);
  value_release(t3);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE, ldone,
      VALUE_NONE, VALUE_NONE, 0U);
  pfile_cmd_label_add(pf, lsmall);
  /* frem, c4: c4 was released in C right after the branch-compare emit. */
  fnon  = jal_string_index_const_get(pf, fmax);
  fhv  = jal_string_named_value_get(pf, _STRING_FREE_HEAD_NAME);
  jal_string_assign_value(pf, fhv, fnon);
  value_release(fnon);
  value_release(fhv);
  pfile_cmd_label_add(pf, ldone);
  label_release(ldone);
  label_release(lsmall);
}

static void jal_str_cpt_reg_patch_one_emit(pfile_t *pf, value_t w, value_t n,
    value_t h, value_t kk, variable_const_t ridx)
{
  label_t  lloop;
  label_t  lset;
  label_t  ldone;
  value_t  rbyte;
  value_t  nnewv;
  value_t  oneb;
  value_t  z;

  lloop = pfile_label_alloc(pf, 0U);
  lset  = pfile_label_alloc(pf, 0U);
  ldone = pfile_label_alloc(pf, 0U);
  z     = jal_string_const_get(pf, 0U);
  jal_string_assign_value(pf, kk, z);
  value_release(z);
  pfile_cmd_label_add(pf, lloop);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, kk, n, CMD_BRANCHCOND_TRUE,
      ldone);
  rbyte = jal_str_cpt_wk_get(pf, w, kk, 3U);
  jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, rbyte, ridx, CMD_BRANCHCOND_TRUE,
      lset);
  value_release(rbyte);
  oneb = jal_string_const_get(pf, 1U);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &kk, kk, oneb);
  value_release(oneb);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE, lloop,
      VALUE_NONE, VALUE_NONE, 0U);
  pfile_cmd_label_add(pf, lset);
  nnewv = jal_str_cpt_wk_get(pf, w, kk, 2U);
  jal_string_handle_index_set(pf, h, _STRING_FIELD_OFFSET, nnewv);
  value_release(nnewv);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE, ldone,
      VALUE_NONE, VALUE_NONE, 0U);
  pfile_cmd_label_add(pf, ldone);
  label_release(ldone);
  label_release(lset);
  label_release(lloop);
}

static void jal_str_cpt_reg_patch_all_emit(pfile_t *pf, value_t w, value_t n,
    value_t kk, size_t reg_ct)
{
  size_t   rr;
  value_t  h;
  variable_t  vart;

  for (rr = 0U; rr < reg_ct; ++rr) {
    vart = pfile_dynstr_reg_get(pf, rr);
    h    = value_alloc(vart);
    if (VALUE_NONE == h) {
      pfile_log_syserr(pf, ENOMEM);
      return;
    }
    jal_str_cpt_reg_patch_one_emit(pf, w, n, h, kk, (variable_const_t) rr);
    value_release(h);
  }
}

/* The append retry re-reads the handle from the string VALUE it is
 * building.  A compaction patches only the REGISTERED (global) handles; a
 * `string in out` formal is a copy, so the outlined store body's `dst`
 * still holds the pre-move offset and the retry would copy from -- and
 * free -- the stale block.  Measured on 16F887 (200-byte heap, 80 one-byte
 * appends): the stale block's free header lands in the new block's payload
 * (s[3..5] = the [next][cap][len] bytes) and the heap gains a bogus free
 * block.  Patch the site's own handle from the compaction's global work
 * table: find the row whose OLD offset equals this handle's offset and
 * install that row's new offset.  The count and table are the ones the
 * compact just wrote, so no call-signature change is needed. */
static void jal_string_handle_repatch_emit(pfile_t *pf, value_t h)
{
  label_t  loop;
  label_t  set;
  label_t  done;
  value_t  w;
  value_t  nv;
  value_t  k;
  value_t  one;
  value_t  zero;
  value_t  old;
  value_t  old16;
  value_t  row_old;
  value_t  nnew;

  if (!h) {
    return;
  }
  w = pfile_value_find(pf, PFILE_LOG_NONE, _STRING_CPT_WORK_NAME);
  if (VALUE_NONE == w) {
    w = jal_str_cpt_work_ensure(pf, pfile_dynstr_reg_ct_get(pf));
  }
  nv = pfile_value_find(pf, PFILE_LOG_NONE, _STRING_CPT_N_NAME);
  if ((VALUE_NONE == w) || (VALUE_NONE == nv)) {
    value_release(w);
    value_release(nv);
    return;
  }
  loop = pfile_label_alloc(pf, 0);
  set  = pfile_label_alloc(pf, 0);
  done = pfile_label_alloc(pf, 0);
  k    = jal_string_temp_index_get(pf);
  old16 = jal_string_heap_cpt_u16_temp_get(pf);
  one  = jal_string_const_get(pf, 1);
  zero = jal_string_const_get(pf, 0);
  old  = jal_string_handle_index_get(pf, h, _STRING_FIELD_OFFSET);
  jal_string_heap_cpt_u16_assign_from_byte(pf, old16, old);
  jal_string_assign_value(pf, k, zero);
  pfile_cmd_label_add(pf, loop);
  jal_string_branch_if_value_cmp(pf, OPERATOR_GE, k, nv,
      CMD_BRANCHCOND_TRUE, done);
  row_old = jal_str_cpt_wk_get(pf, w, k, 0U);
  jal_string_branch_if_value_cmp(pf, OPERATOR_EQ, row_old, old16,
      CMD_BRANCHCOND_TRUE, set);
  value_release(row_old);
  pfile_cmd_op_add(pf, OPERATOR_ADD, &k, k, one);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
      loop, VALUE_NONE, VALUE_NONE, 0);
  pfile_cmd_label_add(pf, set);
  nnew = jal_str_cpt_wk_get(pf, w, k, 2U);
  jal_string_handle_index_set(pf, h, _STRING_FIELD_OFFSET, nnew);
  value_release(nnew);
  pfile_cmd_label_add(pf, done);
  value_release(zero);
  value_release(one);
  value_release(old16);
  value_release(old);
  value_release(k);
  value_release(nv);
  value_release(w);
  label_release(done);
  label_release(set);
  label_release(loop);
}

static void jal_string_heap_compact_fill_bld(pfile_t *pf, value_t res)
{
  value_t            wk;
  value_t            nct;
  value_t            nmo;
  value_t            i;
  value_t            j;
  value_t            inlim;
  value_t            k;
  value_t            endu_w;
  value_t            mi;
  value_t            krow;
  value_t            kk;
  value_t            heapv;
  value_t            capu;
  value_t            ofu;
  value_t            hdrb;
  value_t            bszc;
  value_t            c_r;
  value_t            z0;
  value_t            onev;
  label_t            skipr;
  label_t            empty_cpt;
  label_t            cpt_out;
  variable_const_t   hszc;
  variable_const_t   fmaxb;
  boolean_t          heap_ok;
  variable_sz_t      isz;
  size_t             reg_ct;
  size_t             r;
  value_t            z1;

  wk     = VALUE_NONE;
  nct    = VALUE_NONE;
  nmo    = VALUE_NONE;
  i      = VALUE_NONE;
  j      = VALUE_NONE;
  inlim  = VALUE_NONE;
  k      = VALUE_NONE;
  endu_w = VALUE_NONE;
  mi     = VALUE_NONE;
  krow   = VALUE_NONE;
  kk     = VALUE_NONE;
  heapv  = VALUE_NONE;
  heap_ok = jal_string_runtime_ensure(pf);
  isz     = heap_ok ? jal_string_current_index_size_get(pf) : 0U;
  reg_ct  = heap_ok ? pfile_dynstr_reg_ct_get(pf) : 0U;
  if (!heap_ok) {
    jal_string_bool_assign(pf, res, BOOLEAN_FALSE);
    return;
  }
  fmaxb  = jal_string_index_max(isz);
  if (0U == reg_ct) {
    value_t nv;

    nv = jal_string_named_value_get(pf, _STRING_CPT_N_NAME);
    if (VALUE_NONE != nv) {
      value_t z;

      z = jal_string_const_get(pf, 0U);
      jal_string_assign_value(pf, nv, z);
      value_release(z);
      value_release(nv);
    }
    jal_string_bool_assign(pf, res, BOOLEAN_TRUE);
    return;
  }
  heapv = jal_string_pragma_const_get(pf, "_string_heap_size");
  if (VALUE_NONE == heapv) {
    pfile_log(pf, PFILE_LOG_ERR,
        "string_heap_compact: pragma target string_heap_size <bytes> missing");
    jal_string_bool_assign(pf, res, BOOLEAN_FALSE);
    return;
  }
  hszc  = value_const_get(heapv);
  value_release(heapv);
  jal_string_silent_truncate_begin(pf);
  wk   = jal_str_cpt_work_ensure(pf, reg_ct);
  if (VALUE_NONE == wk) {
    /* OOM (`variable` alloc), oversize work table (see `work_ensure` message), */
    /* or bad internal args. */
    jal_string_silent_truncate_end(pf);
    jal_string_bool_assign(pf, res, BOOLEAN_FALSE);
    return;
  }
  nct  = jal_string_temp_index_get(pf);
  z0  = jal_string_const_get(pf, 0U);
  jal_string_assign_value(pf, nct, z0);
  value_release(z0);
  /* Defer result temp must start FALSE: some failure exits do not assign
   * `res`, and cexpr reduction can otherwise fold the expanded chain to a
   * constant TRUE (gpsim: `if !string_heap_compact()` / assignment of the
   * call result always saw success). */
  jal_string_bool_assign(pf, res, BOOLEAN_FALSE);
  for (r = 0U; r < reg_ct; ++r) {
    value_t  h;
    variable_t  vrr;

    vrr = pfile_dynstr_reg_get(pf, r);
    h   = value_alloc(vrr);
    skipr = pfile_label_alloc(pf, 0U);
    if (VALUE_NONE == h) {
      pfile_log_syserr(pf, ENOMEM);
      goto str_cpt_err2;
    }
    capu = jal_string_handle_index_get(pf, h, _STRING_FIELD_CAP);
    jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, capu, 0U, CMD_BRANCHCOND_TRUE,
        skipr);
    ofu  = jal_string_handle_index_get(pf, h, _STRING_FIELD_OFFSET);
    hdrb = jal_string_index_const_get(pf, jal_string_header_size_get(pf));
    bszc = jal_string_binary_emit(pf, OPERATOR_ADD, capu, hdrb);
    value_release(capu);
    value_release(hdrb);
    z0   = jal_string_const_get(pf, 0U);
    c_r  = jal_string_const_get(pf, (variable_const_t) r);
    jal_str_cpt_wk_set(pf, wk, nct, 0U, ofu);
    jal_str_cpt_wk_set(pf, wk, nct, 1U, bszc);
    jal_str_cpt_wk_set(pf, wk, nct, 2U, z0);
    jal_str_cpt_wk_set(pf, wk, nct, 3U, c_r);
    value_release(ofu);
    value_release(bszc);
    value_release(z0);
    value_release(c_r);
    z1   = jal_string_const_get(pf, 1U);
    pfile_cmd_op_add(pf, OPERATOR_ADD, &nct, nct, z1);
    value_release(z1);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE, skipr,
        VALUE_NONE, VALUE_NONE, 0U);
    pfile_cmd_label_add(pf, skipr);
    value_release(h);
    label_release(skipr);
  }
  empty_cpt = pfile_label_alloc(pf, 0U);
  cpt_out  = pfile_label_alloc(pf, 0U);
  jal_string_branch_if_const_cmp(pf, OPERATOR_EQ, nct, 0U, CMD_BRANCHCOND_TRUE,
      empty_cpt);
  {
    /* publish the live-block count for the call site's handle re-point
     * (jal_string_handle_repatch_emit) */
    value_t nv;

    nv = jal_string_named_value_get(pf, _STRING_CPT_N_NAME);
    if (VALUE_NONE != nv) {
      jal_string_assign_value(pf, nv, nct);
      value_release(nv);
    }
  }
  nmo  = jal_string_temp_index_get(pf);
  i   = jal_string_temp_index_get(pf);
  j   = jal_string_temp_index_get(pf);
  inlim = jal_string_temp_index_get(pf);
  k  = jal_string_temp_index_get(pf);
  endu_w = jal_string_heap_cpt_u16_temp_get(pf);
  mi  = jal_string_temp_index_get(pf);
  krow = jal_string_temp_index_get(pf);
  onev = jal_string_const_get(pf, 1U);
  z0  = jal_string_binary_emit(pf, OPERATOR_SUB, nct, onev);
  jal_string_assign_value(pf, nmo, z0);
  value_release(z0);
  value_release(onev);
  jal_str_cpt_bubble_sort_emit(pf, wk, nmo, i, j, inlim);
  jal_str_cpt_prefix_emit(pf, wk, nct, k, endu_w);
  jal_str_cpt_moves_emit(pf, wk, nct, nmo, mi, krow);
  jal_str_cpt_free_tail_emit(pf, endu_w, hszc, fmaxb, isz);
  value_release(endu_w);
  kk   = jal_string_temp_index_get(pf);
  z0  = jal_string_const_get(pf, 0U);
  jal_string_assign_value(pf, kk, z0);
  value_release(z0);
  jal_str_cpt_reg_patch_all_emit(pf, wk, nct, kk, reg_ct);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE, cpt_out,
      VALUE_NONE, VALUE_NONE, 0U);
  pfile_cmd_label_add(pf, empty_cpt);
  {
    value_t nv;

    nv = jal_string_named_value_get(pf, _STRING_CPT_N_NAME);
    if (VALUE_NONE != nv) {
      value_t z;

      z = jal_string_const_get(pf, 0U);
      jal_string_assign_value(pf, nv, z);
      value_release(z);
      value_release(nv);
    }
  }
  jal_string_runtime_heap_fresh_bootstrap_emit(pf, hszc, isz,
      (variable_sz_t)(3U * (unsigned)isz), fmaxb);
  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE, cpt_out,
      VALUE_NONE, VALUE_NONE, 0U);
  pfile_cmd_label_add(pf, cpt_out);
  label_release(cpt_out);
  label_release(empty_cpt);
  jal_string_bool_assign(pf, res, BOOLEAN_TRUE);
  jal_string_silent_truncate_end(pf);
  return;
str_cpt_err2:
  jal_string_silent_truncate_end(pf);
  value_release(nct);
  value_release(wk);
  jal_string_bool_assign(pf, res, BOOLEAN_FALSE);
  return;
}

void jal_string_heap_compact_defer_expand(pfile_t *pf)
{
  pfile_str_heap_defer_t *d;
  pfile_str_heap_defer_t *n;
  pfile_str_heap_defer_t *l;
  cmd_t                    nh;
  cmd_t                    nt;

  l = pf->str_heap_defer;
  pf->str_heap_defer = 0;
  for (d = l; d; d = n) {
    pfile_proc_t *save_proc;

    n = d->link;
    /* attribute the expansion to the procedure that owns the append site:
     * otherwise temp/bitbucket allocation and the outlined call's edge land
     * on whatever procedure was last active (the shared compact body), whose
     * frame then overlaps the caller's live formals */
    save_proc = pfile_proc_active_get(pf);
    if (d->proc) {
      pfile_proc_active_set(pf, d->proc);
    }
    pfile_cmd_bld_start(pf);
    if (!(d->as_call && jal_string_heap_compact_jal_call_emit(pf, d->result))) {
      jal_string_heap_compact_fill_bld(pf, d->result);
    }
    if (d->handle) {
      variable_t hv;

      hv = value_variable_get(d->handle);
      /* a registered (global) handle is patched by the compact itself; only
       * a formal's COPY -- which the registry deliberately excludes -- needs
       * the local re-point */
      if ((VARIABLE_NONE != hv) && !pfile_dynstr_reg_has(pf, hv)) {
        jal_string_handle_repatch_emit(pf, d->handle);
      }
    }
    pfile_cmd_bld_end(pf, &nh, &nt);
    pfile_cmd_replace1_with_chain(pf, d->marker, nh, nt);
    pfile_proc_active_set(pf, save_proc);
    /* the expanded chain's cmds hold their own references; drop the
     * reference taken by pfile_str_heap_defer_add */
    if (d->result) {
      value_release(d->result);
    }
    if (d->handle) {
      value_release(d->handle);
    }
    FREE(d);
  }
}
