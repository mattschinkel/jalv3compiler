/**********************************************************
 **
 ** jal_expr.c : JAL expression parsing
 **
 ** Copyright (c) 2004-2005, Kyle A. York
 ** All rights reserved
 **
 ** Original Author: Kyle A. York
 ** Author: Matthew Schinkel, 2026
 ** Changes: fork extensions (heavy rework)
 **
 ***********************************************************/
#include <errno.h>
#include <string.h>
#include "../libutils/mem.h"
#include "../libcore/pfile.h"
#include "../libcore/pf_cmd.h"
#include "../libcore/pf_block.h"
#include "../libcore/pf_expr.h"
#include "../libcore/variable.h"
#include "../libcore/byref_tag.h"
#include "../libcore/pf_proc.h"
#include "jal_proc.h"
#include "../libcore/task_alg.h"
#include "jal_error.h"
#include "jal_blck.h"
#include "jal_tokn.h"
#include "jal_vdef.h"
#include "jal_string.h"
#include "jal_expr.h"

/* Pointee def of a data pointer (the member def of the pointer's def), or
 * VARIABLE_DEF_NONE.  Exported because the string layer needs the same
 * answer: `var pointer p as var string` designates a heap string through
 * the ADDRESS of its handle (see jal_string_pointer_is). */
variable_def_t jal_pointer_pointee_def_get(const value_t val)
{
  variable_def_t        ptr_def;
  variable_def_member_t mbr;

  if (!val || VARIABLE_DEF_TYPE_POINTER != value_type_get(val)) {
    return VARIABLE_DEF_NONE;
  }
  ptr_def = value_def_get(val);
  if (!ptr_def) {
    return VARIABLE_DEF_NONE;
  }
  mbr = variable_def_member_get(ptr_def);
  return (mbr && !variable_def_member_link_get(mbr))
    ? variable_def_member_def_get(mbr)
    : VARIABLE_DEF_NONE;
}

/* Pointer whose pointee def is FUNCTION (procedure or function pointer). */
static boolean_t jal_value_points_to_callable_function(value_t val)
{
  variable_def_t inner;

  inner = jal_pointer_pointee_def_get(val);
  return inner
    && (VARIABLE_DEF_TYPE_FUNCTION == variable_def_type_get(inner));
}

/*
 * True when a data pointer's pointee type is an array (e.g. **`var pointer var byte p[3]`**
 * folded to pointer-to-**`byte[3]`**). Scalar pointee (**`var pointer var byte p`**) is false.
 */
static boolean_t jal_data_pointer_pointee_is_array(const value_t val)
{
  variable_def_t pto;

  pto = jal_pointer_pointee_def_get(val);
  return pto && (VARIABLE_DEF_TYPE_ARRAY == variable_def_type_get(pto));
}

/*
 * **`byte in name[]`** / byref formals: lowered to a **POINTER** whose def copies
 * **`VARIABLE_DEF_FLAG_IN`** (**`jal_proc.c`**). Subscript and **COUNT** must still work.
 */
static boolean_t jal_data_pointer_openarray_formal_allows_subscript(
    const value_t val)
{
  variable_def_t d;

  if (!val || !value_is_pointer(val)) {
    return BOOLEAN_FALSE;
  }
  if (jal_value_points_to_callable_function(val)) {
    return BOOLEAN_FALSE;
  }
  d = value_def_get(val);
  /* an open-array formal (`byte in[]`, `byte in out[]`, `byte out[]`) is
   * a POINTER the declaration marked OPENARRAY; a plain pointer-to-scalar
   * formal (IN or OUT) stays refused */
  return d && (variable_def_flag_test(d, VARIABLE_DEF_FLAG_IN)
      || variable_def_flag_test(d, VARIABLE_DEF_FLAG_OPENARRAY))
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* **`_name_count`** for open-array formals: same slot index as **`pfile_proc_define`** (member list). */
static value_t jal_value_find_open_array_count_param(pfile_t *pf,
    const char *want_tag)
{
  pfile_proc_t              *proc;
  variable_def_member_t      mbr;
  size_t                     ii;
  value_t                    pv;

  proc = pfile_proc_active_get(pf);
  if (!proc || !want_tag) {
    return VALUE_NONE;
  }
  for (ii = 0, mbr = variable_def_member_get(pfile_proc_def_get(proc));
       mbr;
       ii++, mbr = variable_def_member_link_get(mbr)) {
    const char *tag;

    tag = variable_def_member_tag_get(mbr);
    if (tag && 0 == strcmp(tag, want_tag) && ii < pfile_proc_param_ct_get(proc)) {
      pv = pfile_proc_param_get(proc, ii);
      if (pv) {
        return value_clone(pv);
      }
      break;
    }
  }
  return VALUE_NONE;
}

/*
 * Illegal **`p[expr]`** on pointer-to-scalar: clear *pval, drop jvals slots that alias it,
 * and balance refcounts. When opt_locked_jvals is non-NULL, **value_lock** was applied in
 * **jal_parse_value** (two refs); otherwise one ref.
 */
static void jal_parse_subscript_abort_illegal_pointer_subscript(
    value_t *pval, value_t opt_locked_jvals[JAL_VAL_TYPE_CT])
{
  value_t victim;
  size_t  ii;

  victim = *pval;
  *pval  = VALUE_NONE;
  if (opt_locked_jvals) {
    for (ii = 0; ii < JAL_VAL_TYPE_CT; ii++) {
      if (opt_locked_jvals[ii] == victim) {
        opt_locked_jvals[ii] = VALUE_NONE;
      }
    }
    value_release(victim);
    value_release(victim);
  } else {
    value_release(victim);
  }
}

void jal_val_baseofs_add(pfile_t *pf, value_t val, value_t ofs)
{
  value_t baseofs;
  value_t rval;

  /* A runtime-indexed element of a const ROM table (`T[k]`) is an rvalue:
   * read it through the lookup machinery into a RAM temp before it becomes
   * an address dependency.  Attached raw, the classic back ends treat the
   * table variable itself as a file operand -- the element-size-1 path
   * (byte arrays) skips the scaling MUL that otherwise materializes the
   * lookup, so `arr[T[k]]` died with "banked data op (MOVLB) for operand
   * with unknown file address (T); 0xFFFF/256 is not a valid bank select"
   * on every classic core (see docs/fixes/2026/fix_const_table_runtime_subscript.md).
   * value_is_lookup is exactly "declared-const variable whose baseofs is
   * not constant", i.e. the runtime-indexed table read. */
  rval = ofs;
  if (ofs && value_is_lookup(ofs)) {
    value_t tmp;

    tmp = pfile_value_temp_get_from_def(pf, value_def_get(ofs));
    if (tmp) {
      pfile_cmd_op_add_assign(pf, OPERATOR_ASSIGN, &tmp, ofs);
      rval = tmp;
    }
  }

  baseofs = value_baseofs_get(val);
  if (VALUE_NONE == baseofs) {
    value_baseofs_set(val, rval);
  } else if (value_is_const(baseofs) && value_is_const(rval)) {
    value_t cval;

    cval = pfile_constant_get(pf,
        value_const_get(baseofs) + value_const_get(rval),
        VARIABLE_DEF_NONE);
    value_baseofs_set(val, cval);
    value_release(cval);
  } else {
    value_t tmp;

    tmp = VALUE_NONE;
    pfile_cmd_op_add(pf, OPERATOR_ADD, &tmp, baseofs, rval);
    value_baseofs_set(val, tmp);
    value_release(tmp);
  }
  if (rval != ofs) {
    value_release(rval);
  }
}

/* S3: the baseofs2 twin of jal_val_baseofs_add.  A pointer-slot element's
 * pointee subscript accumulates in the SECOND base offset so the emitter can
 * separate the slot address (baseofs) from the pointee offset (baseofs2).
 * Mirrors jal_val_baseofs_add exactly, including the const-ROM-table lookup
 * handling. */
void jal_val_baseofs2_add(pfile_t *pf, value_t val, value_t ofs)
{
  value_t baseofs;
  value_t rval;

  rval = ofs;
  if (ofs && value_is_lookup(ofs)) {
    value_t tmp;

    tmp = pfile_value_temp_get_from_def(pf, value_def_get(ofs));
    if (tmp) {
      pfile_cmd_op_add_assign(pf, OPERATOR_ASSIGN, &tmp, ofs);
      rval = tmp;
    }
  }

  baseofs = value_baseofs2_get(val);
  if (VALUE_NONE == baseofs) {
    value_baseofs2_set(val, rval);
  } else if (value_is_const(baseofs) && value_is_const(rval)) {
    value_t cval;

    cval = pfile_constant_get(pf,
        value_const_get(baseofs) + value_const_get(rval),
        VARIABLE_DEF_NONE);
    value_baseofs2_set(val, cval);
    value_release(cval);
  } else {
    value_t tmp;

    tmp = VALUE_NONE;
    pfile_cmd_op_add(pf, OPERATOR_ADD, &tmp, baseofs, rval);
    value_baseofs2_set(val, tmp);
    value_release(tmp);
  }
  if (rval != ofs) {
    value_release(rval);
  }
}

static boolean_t jal_value_const_baseofs_get(value_t val,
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

static boolean_t jal_variable_is_array_of_pointers(variable_t var)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        mdef;

  if (!var || !variable_is_array(var)) {
    return BOOLEAN_FALSE;
  }
  def = variable_def_get(var);
  mbr = def ? variable_def_member_get(def) : 0;
  mdef = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  return mdef
    && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(mdef));
}

/* Is this variable declared in the procedure currently being parsed?
 * Restricting the use-before-bind check to the declaring procedure avoids
 * a false positive for a global pointer bound in main and used in a
 * procedure whose body is parsed first. */
static boolean_t jal_variable_in_active_proc(pfile_t *pf, variable_t var)
{
  pfile_block_t *blk;
  pfile_proc_t  *owner;

  blk = (pfile_block_t *) variable_user_data_get(var);
  owner = blk ? pfile_block_owner_get(blk) : 0;
  return owner && (owner == pfile_proc_active_get(pf));
}

/* A straight-line use of a pointer before its first bind: the parse order
 * is the source order within one procedure, so an unbound slot here is a
 * guaranteed trap at runtime (the null-slot guard).  Branch-dependent
 * binds that were already parsed count as bound; this check deliberately
 * only catches the ordering gap the final must-bind check cannot see. */
static void jal_pointer_use_before_bind_check(pfile_t *pf, variable_t var,
    const char *how)
{
  variable_def_t def;

  if (!var) {
    return;
  }
  def = variable_def_get(var);
  if (def && (variable_def_flag_test(def, VARIABLE_DEF_FLAG_IN)
      || variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT)
      || variable_def_flag_test(def, VARIABLE_DEF_FLAG_BYREF))) {
    return;
  }
  if (!variable_is_pointer(var)
      && !jal_variable_is_array_of_pointers(var)) {
    return;
  }
  if (!jal_variable_in_active_proc(pf, var)) {
    return;
  }
  if (!variable_pointer_bound_p(var)) {
    (void) how;
    variable_pointer_use_before_bind_ct_bump(var);
  }
}

static boolean_t jal_variable_def_tree_contains_pointer(variable_def_t def)
{
  variable_def_member_t mbr;

  if (!def) {
    return BOOLEAN_FALSE;
  }
  if (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def)) {
    return BOOLEAN_TRUE;
  }
  if ((VARIABLE_DEF_TYPE_ARRAY != variable_def_type_get(def))
      && (VARIABLE_DEF_TYPE_REFERENCE != variable_def_type_get(def))) {
    return BOOLEAN_FALSE;
  }
  mbr = variable_def_member_get(def);
  return mbr && jal_variable_def_tree_contains_pointer(
      variable_def_member_def_get(mbr));
}

static boolean_t jal_variable_tree_contains_pointer(variable_t var)
{
  return var && jal_variable_def_tree_contains_pointer(variable_def_get(var));
}

boolean_t jal_parse_subscript(pfile_t *pf, value_t *pval,
    value_t opt_locked_jvals[JAL_VAL_TYPE_CT])
{
  boolean_t rc;
  value_t   val;

  rc  = BOOLEAN_FALSE;
  val = *pval;
  if (!val) {
    return BOOLEAN_FALSE;
  }
  if ((value_is_array(val) || value_is_pointer(val))
    && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "[")) {
      value_t   n;
      boolean_t openarray;

      if (value_is_pointer(val)
          && !jal_data_pointer_pointee_is_array(val)
          && !jal_data_pointer_openarray_formal_allows_subscript(val)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "subscript on data pointer requires pointer-to-array "
            "(e.g. var pointer var byte p[3]); for pointer-to-scalar use the name "
            "without [...] or index the backing array");
        pf_token_get(pf, PF_TOKEN_NEXT);
        (void) jal_parse_expr(pf);
        if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, "]")) {
          pf_token_get(pf, PF_TOKEN_NEXT);
        }
        jal_parse_subscript_abort_illegal_pointer_subscript(pval, opt_locked_jvals);
        return BOOLEAN_TRUE;
      }

      rc = BOOLEAN_TRUE;
      openarray = value_is_pointer(val) && value_def_get(val)
        && variable_def_flag_test(value_def_get(val),
             VARIABLE_DEF_FLAG_OPENARRAY);
      pf_token_get(pf, PF_TOKEN_NEXT);
      n = jal_parse_expr(pf);
      if (n) {
        /* A subscript is an integer.  One-character literals keep their
         * char-code meaning (string_fix turns them into a scalar), but a
         * dynamic/fixed/const string or a string pointer used as an index
         * was silently compared/added as its handle bytes. */
        if (!pfile_expr_string_fix(pf, n)
            || jal_string_is_source(n) || jal_string_pointer_is(n)) {
          if (jal_string_is_source(n) || jal_string_pointer_is(n)) {
            pfile_log(pf, PFILE_LOG_ERR,
                "string value cannot be used as a subscript");
          }
          value_release(n);
          n = pfile_constant_get(pf, 0, VARIABLE_DEF_NONE);
        }
      }
      /* `var pointer p as var string`: `p[i]` is the i-th CHARACTER of the
       * string the pointer designates.  Build a handle VIEW -- the pointee
       * def (the 3-byte handle) plus VALUE_FLAG_POINTER -- and record the
       * index in baseofs; the string layer then reads the handle FIELDS
       * through the pointer (`jal_string_subscript_value_is` -> read/write
       * emit; `jal_string_subscript_split` restores the variable's pointer
       * def and the handle-view helper re-applies it).  The generic
       * pointer dereference below must NOT run for this shape: it folds the
       * value down to the handle's element byte, which both loses the
       * string and used to read `p + i` -- handle bytes and adjacent RAM --
       * with no diagnostic.  No static bound: like a direct heap string the
       * handle's 3-byte array count is not the text capacity. */
      if (n && jal_string_pointer_is(val) && !openarray
          && !jal_value_points_to_callable_function(val)) {
        variable_def_t pto;
        value_t        view;

        /* handle VIEW: pointee def (the handle) + the pointer flag, so a
         * field read is an INDIRECT byte read through the pointer */
        pto  = jal_pointer_pointee_def_get(val);
        view = value_clone(val);
        if (view && pto) {
          value_def_set(view, pto);
          value_flag_set(view, VALUE_FLAG_POINTER);
          jal_val_baseofs_add(pf, view, n);
          value_release(val);
          val = view;
        } else {
          value_release(view);
        }
        value_release(n);
        *pval = val;
        if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, "]")) {
          pf_token_get(pf, PF_TOKEN_NEXT);
        }
        return rc;
      }
      if (n && jal_string_is_dynamic(val) && !jal_string_pointer_is(val)) {
        /* a heap-string character subscript: keep the handle (and its
         * location, baseofs -- the element offset in an array of handles)
         * and record the character index in baseofs2 */
        value_t view;

        view = value_clone(val);
        if (view) {
          value_baseofs2_set(view, n);
          value_release(val);
          val = view;
        }
        value_release(n);
        *pval = val;
        if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, "]")) {
          pf_token_get(pf, PF_TOKEN_NEXT);
        }
        return rc;
      }
      if (n && !value_is_const(n) && !value_is_float(n)
          && (value_is_bit(n) || (value_sz_get(n) <= 2))
          && jal_string_12bit_fixed_runtime_base_p(pf, val)) {
        /* a direct fixed string with a runtime character index: keep the
         * string value and record the index in baseofs2, so the rvalue and
         * store paths can emit the unrolled 12-bit dispatch. */
        value_t view;

        view = value_clone(val);
        if (view) {
          value_baseofs2_set(view, n);
          value_flag_set(view, VALUE_FLAG_STRING_FIXED_INDEX);
          value_release(val);
          val = view;
        }
        value_release(n);
        *pval = val;
        if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, "]")) {
          pf_token_get(pf, PF_TOKEN_NEXT);
        }
        return rc;
      }
      if (n && jal_string_ragged_array_p(val)) {
        /* a ragged constant string array has no uniform stride: a constant
         * index selects the exact element, a runtime index reads the offset
         * table and yields a runtime-length view */
        value_t elem;

        elem = jal_string_ragged_element_get(pf, val, n);
        value_release(n);
        if (elem) {
          value_release(val);
          val = elem;
        }
        *pval = val;
        if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, "]")) {
          pf_token_get(pf, PF_TOKEN_NEXT);
        }
        return rc;
      }
      if (n) {
        /* n *= sz */
        value_t          tmp;
        variable_const_t bound;
        boolean_t        pointer_callable_slot;
        boolean_t        array_pointer_slot;
        boolean_t        bit_array_slot;
        boolean_t        dyn_string;

        /* pointer-slot array element with a per-offset pseudo link:
         * const index -> static dispatch to the linked 'get (the call
         * replaces the element read; the index is passed when the
         * accessor takes one, ownership mirrors jal_parse_call);
         * runtime index on a marked array -> clean refusal */
        {
          variable_t psv;

          psv = value_variable_get(val);
          if (psv && variable_is_array(psv)
              && !pfile_parse_lvalue_ctx(pf)
              && variable_pointer_slot_links_any(psv)) {
            variable_def_t        pmdef;
            variable_def_member_t pmmbr;
            variable_sz_t         psz;

            pmmbr = variable_def_member_get(variable_def_get(psv));
            pmdef = pmmbr ? variable_def_member_def_get(pmmbr)
                : VARIABLE_DEF_NONE;
            psz   = pmdef ? pfile_flat_def_storage_sz(pf, pmdef) : 0;
            if (psz && value_is_const(n)) {
              const char *plink;

              plink = variable_pointer_slot_link_name_get(psv,
                  value_const_get(n) * psz);
              if (plink) {
                value_t pjv[JAL_VAL_TYPE_CT];

                if (jal_value_find_by_name(pf, plink, pjv)
                    && pjv[JAL_VAL_TYPE_GET]
                    && (VARIABLE_DEF_TYPE_FUNCTION
                        == value_type_get(pjv[JAL_VAL_TYPE_GET]))) {
                  value_t               pget;
                  value_t               ptmp;
                  value_t              *pparms;
                  variable_def_member_t pret;
                  variable_def_member_t pidx;
                  size_t                pn;

                  pget = pjv[JAL_VAL_TYPE_GET];
                  pjv[JAL_VAL_TYPE_GET] = VALUE_NONE;
                  jal_value_release(pjv);
                  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR,
                      "]")) {
                    pf_token_get(pf, PF_TOKEN_NEXT);
                  }
                  /* member 0 is the return; its first link is the
                   * index formal when the accessor takes one */
                  pret = variable_def_member_get(value_def_get(pget));
                  pidx = pret ? variable_def_member_link_get(pret) : 0;
                  pn   = pidx ? 2 : 1;
                  pparms = CALLOC(pn, sizeof(*pparms));
                  if (!pparms) {
                    pfile_log_syserr(pf, ENOMEM);
                  } else {
                    pparms[0] = pfile_value_temp_get_from_def(pf,
                        pret ? variable_def_member_def_get(pret)
                             : VARIABLE_DEF_NONE);
                    if (pidx) {
                      pparms[1] = n;
                      value_lock(n);
                    }
                    ptmp = pparms[0];
                    value_lock(ptmp);
                    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_CALL,
                        CMD_BRANCHCOND_NONE, LABEL_NONE, VALUE_NONE,
                        pget, pparms);
                    value_release(*pval);
                    *pval = ptmp;
                    return BOOLEAN_TRUE;
                  }
                  value_release(pget);
                  value_release(n);
                  return BOOLEAN_TRUE;
                }
                jal_value_release(pjv);
              }
            } else if (!value_is_const(n)) {
              /* stage-2 runtime dispatch: kind[k] test selects the
               * pseudo path (indirect zero-arg call through the slot
               * value, which stores 'get) or the plain deref */
              variable_t hkind;
              boolean_t  emitted;

              emitted = BOOLEAN_FALSE;
              hkind = variable_pointer_slot_kind_var_get(psv);
              if (jal_pointer_slot_rt_enabled() && hkind) {
                value_t        tkind;
                value_t        tkind_src;
                value_t        tres;
                label_t        l_pseudo;
                label_t        l_done;

                if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR,
                    "]")) {
                  pf_token_get(pf, PF_TOKEN_NEXT);
                }
                l_pseudo = pfile_label_alloc(pf, 0);
                l_done   = pfile_label_alloc(pf, 0);
                tkind    = VALUE_NONE;
                tres     = VALUE_NONE;
                tkind_src = value_alloc(hkind);
                if (tkind_src && l_pseudo && l_done) {
                  value_t               nclone;
                  variable_def_member_t embr;

                  /* tkind = kind[k] -- kind[] is byte-offset
                   * indexed; scale the index like the slot elements */
                  nclone = VALUE_NONE;
                  {
                    value_t szv4;

                    szv4 = pfile_constant_get(pf, psz,
                        VARIABLE_DEF_NONE);
                    pfile_cmd_op_add(pf, OPERATOR_MUL, &nclone,
                        value_clone(n), szv4);
                    value_release(szv4);
                  }
                  jal_val_baseofs_add(pf, tkind_src, nclone);
                  value_release(nclone);
                  embr = variable_def_member_get(variable_def_get(hkind));
                  if (embr) {
                    value_def_set(tkind_src,
                        variable_def_member_def_get(embr));
                  }
                  /* branch directly on the kind element value (an
                   * intermediate temp aliases the baseofs temp) */
                  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO,
                      CMD_BRANCHCOND_TRUE, l_pseudo, tkind_src, 0, 0);
                  /* plain: tres = *(slot k) -- narrow the clone to
                   * the ELEMENT def before the deref (the clone keeps
                   * the array def otherwise and the assign verifier
                   * rejects the op) */
                  {
                    value_t elemsrc;

                    elemsrc = value_clone(val);
                    if (elemsrc) {
                      variable_def_member_t embr2;
                      variable_def_t        edef2;
                      value_t               nscaled;

                      /* scale the index by the element size (the
                       * subscript machinery's n *= sz) */
                      nscaled = VALUE_NONE;
                      {
                        value_t szv;

                        szv = pfile_constant_get(pf, psz,
                            VARIABLE_DEF_NONE);
                        pfile_cmd_op_add(pf, OPERATOR_MUL, &nscaled,
                            value_clone(n), szv);
                        value_release(szv);
                      }
                      jal_val_baseofs_add(pf, elemsrc, nscaled);
                      value_release(nscaled);
                      embr2 = variable_def_member_get(value_def_get(val));
                      edef2 = embr2
                          ? variable_def_member_def_get(embr2)
                          : VARIABLE_DEF_NONE;
                      if (edef2) {
                        value_def_set(elemsrc, edef2);
                      }
                      value_dereference(elemsrc);
                      pfile_cmd_op_add(pf, OPERATOR_ASSIGN, &tres,
                          elemsrc, VALUE_NONE);
                    }
                  }
                  pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO,
                      CMD_BRANCHCOND_NONE, l_done, VALUE_NONE, 0, 0);
                  /* pseudo: call through the slot element directly --
                   * pic_branch_proc stages &slot[k] and loads the fn
                   * address for runtime-baseofs call targets */
                  pfile_cmd_label_add(pf, l_pseudo);
                  {
                    value_t felem;

                    felem = value_clone(val);
                    if (felem) {
                      value_t nscaled3;
                      variable_def_member_t fembr;

                      nscaled3 = VALUE_NONE;
                      {
                        value_t szv3;

                        szv3 = pfile_constant_get(pf, psz,
                            VARIABLE_DEF_NONE);
                        pfile_cmd_op_add(pf, OPERATOR_MUL, &nscaled3,
                            value_clone(n), szv3);
                        value_release(szv3);
                      }
                      jal_val_baseofs_add(pf, felem, nscaled3);
                      value_release(nscaled3);
                      fembr = variable_def_member_get(value_def_get(val));
                      if (fembr) {
                        value_def_set(felem,
                            variable_def_member_def_get(fembr));
                      }
                      /* view as pointer-to-function so pic_branch_proc
                       * treats the call as indirect-fn (return pickup,
                       * param staging; a byte pointee gets no return) */
                      {
                        variable_def_t fnptr_def;

                        fnptr_def = jal_pointer_fnptr_def_get(pf);
                        if (fnptr_def) {
                          value_def_set(felem, fnptr_def);
                        }
                      }
                      {
                        value_t *fparms;

                        fparms = CALLOC(1, sizeof(*fparms));
                        if (fparms) {
                          value_t tret;

                          tret = pfile_value_temp_get_from_def(pf,
                              pfile_variable_def_find(pf,
                                  PFILE_LOG_NONE, "byte"));
                          fparms[0] = tret;
                          if (tret) {
                            value_lock(tret);
                            value_lock(felem);
                            pfile_cmd_branch_add(pf,
                                CMD_BRANCHTYPE_CALL,
                                CMD_BRANCHCOND_NONE, LABEL_NONE,
                                VALUE_NONE, felem, fparms);
                            pfile_cmd_op_add(pf, OPERATOR_ASSIGN,
                                &tres, tret, VALUE_NONE);
                          } else {
                            FREE(fparms);
                          }
                        }
                      }
                    }
                  }
                  pfile_cmd_label_add(pf, l_done);
                  /* cmds own their references; drop the allocator's */
                  label_release(l_pseudo);
                  label_release(l_done);
                  value_release(*pval);
                  *pval = tres;
                  if (tres) {
                    value_lock(tres);
                  }
                  value_release(n);
                  emitted = BOOLEAN_TRUE;
                } else {
                  value_release(tkind);
                  value_release(tkind_src);
                  value_release(tres);
                  label_release(l_pseudo);
                  label_release(l_done);
                }
              }
              if (!emitted) {
                pfile_log(pf, PFILE_LOG_ERR,
                    "runtime-indexed access to a pointer array with"
                    " pseudo-bound elements is not supported yet"
                    " (use a const index)");
                value_release(n);
                if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE,
                    "]")) {
                  pf_token_get(pf, PF_TOKEN_NEXT);
                }
              }
              return BOOLEAN_TRUE;
            }
          }
        }

        /* `var pointer p as var string`: the pointee is a 3-byte handle,
         * NOT text capacity -- like a direct heap string it has no static
         * bound, so `p[i]` must not be range-checked against it */
        dyn_string = jal_string_is_dynamic(val)
          || jal_string_pointer_is(val);
        pointer_callable_slot = BOOLEAN_FALSE;
        array_pointer_slot = BOOLEAN_FALSE;
        bit_array_slot = value_is_array(val)
          && variable_def_flag_test(value_def_get(val), VARIABLE_DEF_FLAG_BIT);
        bound = value_is_array(val)
          ? value_ct_get(val)
          : (variable_const_t) -1;
        if (((variable_const_t) -1) == bound && value_is_pointer(val)) {
          variable_def_t        pto;

          pto = jal_pointer_pointee_def_get(val);
          if (pto && VARIABLE_DEF_TYPE_ARRAY == variable_def_type_get(pto)) {
            variable_def_member_t am;

            am = variable_def_member_get(pto);
            if (am && !variable_def_member_link_get(am)) {
              bound = variable_def_member_ct_get(am);
            }
          }
        }
        value_use_ct_bump(val, CTR_BUMP_INCR);
        tmp = value_clone(val);
        if (value_is_array(tmp)) {
          variable_def_member_t am;

          am = variable_def_member_get(value_def_get(tmp));
          array_pointer_slot = am
            && variable_def_member_def_get(am)
            && (VARIABLE_DEF_TYPE_POINTER
                == variable_def_type_get(variable_def_member_def_get(am)));
        }
        if (value_is_pointer(tmp)) {
          variable_def_type_t   after_type;
          variable_def_t        pointee_saved;

          pointee_saved = jal_pointer_pointee_def_get(tmp);
          pointer_callable_slot = pointee_saved
            && (VARIABLE_DEF_TYPE_FUNCTION == variable_def_type_get(pointee_saved));

          value_dereference(tmp);
          after_type = value_type_get(tmp);
          if (VARIABLE_DEF_TYPE_ARRAY == after_type && pointee_saved
              && VARIABLE_DEF_TYPE_ARRAY == variable_def_type_get(pointee_saved)
              && !openarray) {
            variable_def_member_t am;

            am = variable_def_member_get(value_def_get(tmp));
            if (am && !variable_def_member_link_get(am)) {
              value_def_set(tmp, variable_def_member_def_get(am));
              after_type = value_type_get(tmp);
            }
          }
          if (after_type == VARIABLE_DEF_TYPE_NONE) {
            /* Dereference left no element type (e.g. missing member). Build a
             * temp from the pointer's pointee so const/volatile/size match and
             * const stores are still rejected (see fix_pointer_const_pointee_write.md). */
            variable_def_t elem_def;

            value_release(tmp);
            elem_def = VARIABLE_DEF_NONE;
            if (pointee_saved
                && VARIABLE_DEF_TYPE_NONE != variable_def_type_get(pointee_saved)) {
              elem_def = variable_def_dup(pointee_saved);
            }
            if (!elem_def) {
              elem_def = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
                  VARIABLE_DEF_FLAG_NONE, 1);
            }
            tmp = pfile_value_temp_get_from_def(pf, elem_def);
            if (tmp) {
              value_flag_set(tmp, VALUE_FLAG_POINTER);
              value_indirect_set(tmp);
            }
          }
        } else {
          value_dereference(tmp);
        }
        value_release(val);
        val = tmp;

        if (value_is_const(n)) {
          variable_const_t nc;

          nc = value_const_get(n);
          if ((nc >= bound) && !dyn_string) {
            /* heap strings: no static bound (the handle's 3-byte array
             * count is NOT the text capacity); unchecked like open
             * arrays -- str[i] reads/writes the i-th character */
            pfile_log(pf, PFILE_LOG_ERR, "subscript out of range");
          } else if (bit_array_slot) {
            /* bit-array subscript: constant offsets accumulate in the
             * bit-offset delta (bit units), scaled by the sub-array's
             * size for inner dimensions of a multi-dimensional grid.
             * The delta composes with later dimensions and with the
             * runtime-index baseofs on every back end; a const baseofs
             * is deliberately NOT used (the classic operand folder
             * would read it as a byte displacement). */
            variable_t bv;
            unsigned   ofs;

            bv = value_variable_get(val);
            ofs = value_bit_offset_get(val)
                - (bv ? variable_bit_offset_get(bv) : 0);
            if (value_is_array(val)) {
              ofs += (unsigned) (nc * (variable_const_t) value_sz_get(val));
            } else {
              /* 1D bit array: the element's bit width scales the const
               * subscript exactly like the runtime one (bit*N elements
               * start at bit idx*N; unscaled, const and runtime paths
               * disagreed -- the 2026-10-27 defect's const half). val
               * here already carries the ELEMENT def (value_sz_get is
               * the width in bits, the same source the runtime branch
               * uses) */
              ofs += (unsigned) (nc * (variable_const_t)
                value_sz_get(val));
            }
            value_bit_offset_delta_set(val, ofs);
          } else {
            nc = nc * ((pointer_callable_slot || array_pointer_slot)
              ? pfile_pointer_width_get(pf)
              : value_sz_get(val));
            value_release(n);
            n = pfile_constant_get(pf, nc, VARIABLE_DEF_NONE);
            if (array_pointer_slot) {
              jal_val_baseofs_add(pf, val, n);
              value_flag_set(val, VALUE_FLAG_SLOT_POINTEE);
            } else if (value_flag_test(val, VALUE_FLAG_SLOT_POINTEE)) {
              jal_val_baseofs2_add(pf, val, n);
            } else {
              jal_val_baseofs_add(pf, val, n);
            }
          }
        } else {
          if (variable_def_flag_test(value_def_get(val),
               VARIABLE_DEF_FLAG_UNIVERSAL)) {
            pfile_log(pf, PFILE_LOG_ERR,
                "universal typed arrays require a constant subscript");
          } else {
            if (bit_array_slot && !value_is_array(val)) {
              /* 1D bit array: the index IS the bit offset -- for a
               * `var bit` element (width 1). A `bit*N` element (width
               * N, N > 1) starts at bit offset idx*N, so the runtime
               * index must be scaled exactly like the const branch;
               * unscaled, element k addressed bit k of the wrong byte
               * (the 2026-10-27 bit*N runtime-write defect) */
              variable_sz_t esz;

              /* bit*N elements scale the index by the width IN BITS;
               * the product must not wrap modulo 256 (the same
               * promotion the multi-dimensional branch applies) or
               * every write past bit offset 255 lands in byte 0 --
               * found by the bit*N element-matrix chase (2026-10-27) */
              esz = value_sz_get(val);
              if (1 == esz) {
                tmp = n;
                value_lock(tmp);
              } else {
                value_t          bmul;
                variable_def_t   odef;

                odef = VARIABLE_DEF_NONE;
                if ((((variable_const_t) -1) != bound) && (esz > 1)) {
                  variable_const_t moff;

                  moff = (bound - 1) * ((variable_const_t) esz);
                  if (moff > 255) {
                    variable_sz_t needs;

                    needs = (moff > 0xFFFFFFFFUL) ? 8
                      : ((moff > 0xFFFFUL) ? 4 : 2);
                    if (needs > variable_def_sz_get(value_def_get(n))) {
                      odef = variable_def_alloc(0,
                          VARIABLE_DEF_TYPE_INTEGER,
                          VARIABLE_DEF_FLAG_NONE, needs);
                    }
                  }
                }
                bmul = pfile_constant_get(pf, esz, odef);
                tmp = VALUE_NONE;
                if (bmul) {
                  pfile_cmd_op_add(pf, OPERATOR_MUL, &tmp, n, bmul);
                  value_release(bmul);
                }
              }
            } else {
              value_t          sz;
              variable_def_t   odef;
              variable_sz_t    esz;

              /* multi-dimensional bit arrays scale by the sub-array's
               * size, which value_sz_get reports in BITS for bit-flagged
               * defs; everything else scales by the element's byte size */
              esz = (bit_array_slot)
                ? value_sz_get(val)
                : ((pointer_callable_slot || array_pointer_slot)
                  ? (variable_sz_t) pfile_pointer_width_get(pf)
                  : value_sz_get(val));
              if (1 == esz) {
                tmp = n;
                value_lock(tmp);
              } else {
                /* the scaled offset (bound-1)*esz must fit the offset
                 * expression: with a byte index the MUL result would
                 * otherwise take the byte def (operator promotion) and
                 * wrap modulo 256, mis-addressing elements past flat
                 * offset 255 (multi-dimensional rows, word arrays) */
                odef = VARIABLE_DEF_NONE;
                if ((((variable_const_t) -1) != bound) && (esz > 1)) {
                  variable_const_t moff;

                  moff = (bound - 1) * ((variable_const_t) esz);
                  if (moff > 255) {
                    variable_sz_t needs;

                    needs = (moff > 0xFFFFFFFFUL) ? 8
                      : ((moff > 0xFFFFUL) ? 4 : 2);
                    if (needs > variable_def_sz_get(value_def_get(n))) {
                      odef = variable_def_alloc(0,
                          VARIABLE_DEF_TYPE_INTEGER,
                          VARIABLE_DEF_FLAG_NONE, needs);
                    }
                  }
                }
                sz = pfile_constant_get(pf, esz, odef);
                tmp = VALUE_NONE;
                pfile_cmd_op_add(pf, OPERATOR_MUL, &tmp, n, sz);
                value_release(sz);
              }
            }
            if (array_pointer_slot) {
              jal_val_baseofs_add(pf, val, tmp);
              value_flag_set(val, VALUE_FLAG_SLOT_POINTEE);
            } else if (value_flag_test(val, VALUE_FLAG_SLOT_POINTEE)) {
              jal_val_baseofs2_add(pf, val, tmp);
            } else {
              jal_val_baseofs_add(pf, val, tmp);
            }
            value_release(tmp);
          }
        }
        value_release(n);
        *pval = val;
      }
      if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, "]")) {
        pf_token_get(pf, PF_TOKEN_NEXT);
      }
    }
    return rc;
}

boolean_t jal_parse_structure(pfile_t *pf, value_t *pval)
{
  boolean_t rc;
  value_t   val;

  rc  = BOOLEAN_FALSE;
  val = *pval;
  if (value_is_structure(val) 
    && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, ".")) {
    const char            *ptr;
    variable_def_t         vdef;
    variable_def_member_t  mbr;
    size_t                 ofs;

    rc   = BOOLEAN_TRUE;
    vdef = value_def_get(val);
    ptr  = pf_token_get(pf, PF_TOKEN_NEXT);
    for (ofs = 0, mbr = variable_def_member_get(vdef);
         mbr && strcmp(variable_def_member_tag_get(mbr), ptr);
         ofs += variable_def_member_sz_get(mbr),
           mbr = variable_def_member_link_get(mbr))
      ; /* null body */
    if (!mbr) {
      pfile_log(pf, PFILE_LOG_ERR, "No member named \"%s\"",
        ptr);
    } else {
      value_t n;

      value_def_set(val, variable_def_member_def_get(mbr));
      n = pfile_constant_get(pf, ofs, VARIABLE_DEF_NONE);
      jal_val_baseofs_add(pf, val, n);
      value_release(n);
    }
    pf_token_get(pf, PF_TOKEN_NEXT);
  }
  return rc;
}

flag_t jal_parse_postfix(pfile_t *pf, value_t *pval,
    value_t opt_locked_jvals[JAL_VAL_TYPE_CT])
{
  flag_t flags;

  flags = 0;
  while (1) {
    if (jal_parse_structure(pf, pval)) {
      flags |= JAL_PARSE_POSTFIX_FLAG_STRUCTURE;
      continue;
    }
    if (jal_parse_subscript(pf, pval, opt_locked_jvals)) {
      flags |= JAL_PARSE_POSTFIX_FLAG_SUBSCRIPT;
      continue;
    }
    break;
  }
  return flags;
}

value_t jal_parse_value(pfile_t *pf, jal_parse_value_type_t type)
{
  const char    *ptr;
  value_t        val;
  variable_def_t cast_def;

  ptr = pf_token_get(pf, PF_TOKEN_CURRENT);
  if ((JAL_PARSE_VALUE_TYPE_RVALUE == type) && jal_string_builtin_is(ptr)) {
    return jal_string_builtin_parse_emit(pf, ptr);
  }
  cast_def = pfile_variable_def_find(pf, PFILE_LOG_NONE, ptr);
  /* Basetypes (byte, dword, …) live on the root procedure's block_root.
   * pfile_variable_def_find walks proc parents, but some nested contexts
   * can miss them; fall back to the global root block (matches where
   * jal_file_process registers basetypes). */
  if (!cast_def && pfile_proc_root_get(pf)) {
    cast_def = pfile_block_variable_def_find(
      pfile_proc_block_root_get(pfile_proc_root_get(pf)), ptr);
  }
  if (cast_def) {
    pf_token_get(pf, PF_TOKEN_NEXT);
    if ((VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(cast_def))
          && !variable_def_flag_test(cast_def, VARIABLE_DEF_FLAG_BIT)
          && (1 == variable_def_sz_get(cast_def))
          && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "*")) {
      value_t cval;

      pf_token_get(pf, PF_TOKEN_NEXT);
      cval = jal_parse_expr(pf);
      if (!value_is_const(cval)) {
        pfile_log(pf, PFILE_LOG_ERR, "constant expression expected");
        value_release(cval);
      } else {
        cast_def = variable_def_alloc(0,
            variable_def_type_get(cast_def),
            variable_def_flags_get_all(cast_def),
            value_const_get(cval));
      }
      value_release(cval);
    }
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, "(")) {
      pf_token_get(pf, PF_TOKEN_NEXT);
    }
    val = jal_parse_expr(pf);
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
      pf_token_get(pf, PF_TOKEN_NEXT);
    }
    if (val) {
      boolean_t in_temp;

      /* numeric/bit/pointer casts must reject string operands: a heap
       * string's storage is its HANDLE (off/cap/len) and a fixed or
       * const string is a byte array, so re-typing either to a number
       * reads metadata or the first character -- silent, layout-
       * dependent garbage (byte(dyn) returned the block offset).
       * Exception: byte("A") / sbyte("A") -- a ONE-character const
       * literal to a 1-byte integer -- is the char-code idiom and
       * reads that character (same conversion as `b = "A"`). The text
       * casts (string/dec/hex/bin) route elsewhere. Read a character
       * with str[index]. */
      if (variable_def_flag_test(value_def_get(val),
            VARIABLE_DEF_FLAG_STRING)
          && (VARIABLE_DEF_TYPE_BOOLEAN == variable_def_type_get(cast_def)
            || VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(cast_def)
            || VARIABLE_DEF_TYPE_FLOAT == variable_def_type_get(cast_def)
            || VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(cast_def))
          && !(value_is_const(val)
              && (1 == value_ct_get(val))
              && (VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(cast_def))
              && !variable_def_flag_test(cast_def, VARIABLE_DEF_FLAG_BIT)
              && (1 == variable_def_sz_get(cast_def)))) {
        pfile_log(pf, PFILE_LOG_ERR,
            "cannot cast a string to a numeric type; read a character "
            "with str[index] (fixed and const strings) or "
            "string_to_array() (heap strings)");
        value_release(val);
        return VALUE_NONE;
      }
      if (value_is_float(val) 
        ^ (VARIABLE_DEF_TYPE_FLOAT == variable_def_type_get(cast_def))) {
        /* casting to/from float, must be done in a temp! */
        in_temp = BOOLEAN_TRUE;
      } else {
        variable_sz_t val_sz;
        variable_sz_t cast_sz;

        val_sz = value_sz_get(val);
        if (!value_is_bit(val)) {
          val_sz *= 8;
        }
        cast_sz = variable_def_sz_get(cast_def);
        if (!variable_def_flag_test(cast_def, VARIABLE_DEF_FLAG_BIT)) {
          cast_sz *= 8;
        }
        if ((val_sz >= cast_sz) || value_is_const(val)) {
          if (value_is_const(val)) {
            cast_def = variable_def_flags_change(cast_def, 
                          variable_def_flags_get_all(cast_def)
                          | VARIABLE_DEF_FLAG_CONST);
          }
          value_def_set(val, cast_def);
          in_temp = BOOLEAN_FALSE;
        } else {
          in_temp = BOOLEAN_TRUE;
        }
      }
      if (in_temp) {
        /* if we're casting to a larger value, we need to sock this
         * away into a temporary */
        value_t tmp;

        tmp = pfile_value_temp_get(pf, variable_def_type_get(cast_def),
            variable_def_sz_get(cast_def));
        value_def_set(tmp, cast_def);
        pfile_cmd_op_add_assign(pf, OPERATOR_ASSIGN, &tmp, val);
        value_release(val);
        val = tmp;
      }
    }
  } else {
    value_t   jvals[JAL_VAL_TYPE_CT];
    boolean_t jval_found;
    flag_t    parse_flags;
    char      hard_cast_nm[6];

    hard_cast_nm[0] = 0;
    parse_flags = JAL_PARSE_CALL_FLAG_NONE;
    jval_found = jal_value_find(pf, ptr, jvals);
    
    
    if (JAL_PARSE_VALUE_TYPE_RVALUE == type) {
      value_release(jvals[JAL_VAL_TYPE_PUT]);
      jvals[JAL_VAL_TYPE_PUT] = VALUE_NONE;
      value_release(jvals[JAL_VAL_TYPE_IPUT]);
      jvals[JAL_VAL_TYPE_IPUT] = VALUE_NONE;
    } else if (JAL_PARSE_VALUE_TYPE_LVALUE == type) {
      value_release(jvals[JAL_VAL_TYPE_GET]);
      jvals[JAL_VAL_TYPE_GET] = VALUE_NONE;
      value_release(jvals[JAL_VAL_TYPE_IGET]);
      jvals[JAL_VAL_TYPE_IGET] = VALUE_NONE;
    } else if (JAL_PARSE_VALUE_TYPE_LVALUE_FOR_POINTER_IS == type) {
      /* Do not strip GET/IGET — POINTER_ASSIGN RHS may be pseudo-only (no BASE). */
    }
    val = VALUE_NONE;
    if (jval_found) {
      /* If a local BASE shadows the same name as a pseudo-'get GET slot (e.g.
       * `var word servo_slave` inside `function servo_slave'get`), prefer BASE:
       * newer (deeper) block_no wins. Otherwise GET is chosen first and
       * `servo_slave` is treated as a zero-arg pseudo call ("Too few parameters"). */
      if (jvals[JAL_VAL_TYPE_GET] && jvals[JAL_VAL_TYPE_BASE]) {
        variable_t      vg;
        variable_t      vb;
        ulong           bg_no;
        ulong           bb_no;

        vg = value_variable_get(jvals[JAL_VAL_TYPE_GET]);
        vb = value_variable_get(jvals[JAL_VAL_TYPE_BASE]);
        /* Some candidates are synthesized and do not carry block user-data.
         * Treat missing metadata as block 0 so a real inner BASE can still
         * shadow an outer or synthetic GET. */
        bg_no = pfile_block_no_get((pfile_block_t *)
            ((vg) ? variable_user_data_get(vg) : 0));
        bb_no = pfile_block_no_get((pfile_block_t *)
            ((vb) ? variable_user_data_get(vb) : 0));
        if (bb_no > bg_no) {
          value_release(jvals[JAL_VAL_TYPE_GET]);
          jvals[JAL_VAL_TYPE_GET] = VALUE_NONE;
        }
      }
      if (jvals[JAL_VAL_TYPE_GET]
          && (JAL_PARSE_VALUE_TYPE_LVALUE_FOR_POINTER_IS != type)) {
        val = jvals[JAL_VAL_TYPE_GET];
        if (VARIABLE_DEF_TYPE_POINTER == value_type_get(val)) {
          value_dereference(val);
        }
        if (jal_sem_accessor_self_call(pf, val)) {
          /* `function x 'get ... is return x` -- the read resolves back to
           * this accessor, so it would call itself forever (the compiled
           * body was `call _x_get` inside `_x_get`; nothing else reports
           * it).  Refuse it; the implementation is a backing variable. */
          pfile_log(pf, PFILE_LOG_ERR,
              "the accessor '%s' is read inside its own body: that call "
              "would recurse forever (read the backing variable instead)",
              (value_name_get(val)) ? value_name_get(val) : "?");
        }
        /* the tokens are still consumed as the call this becomes -- the
         * error above already stopped the build, and leaving the stream
         * unconsumed would bury it under follow-on syntax diagnostics */
        parse_flags = JAL_PARSE_CALL_FLAG_GET;
      } else if (jvals[JAL_VAL_TYPE_BASE]) {
        val = jvals[JAL_VAL_TYPE_BASE];
      } else if ((JAL_PARSE_VALUE_TYPE_LVALUE_FOR_POINTER_IS == type)
          && jvals[JAL_VAL_TYPE_GET]) {
        /* `p is pv` where `pv` is pseudo: use GET slot for address-of, no call here. */
        val = jvals[JAL_VAL_TYPE_GET];
        if (VARIABLE_DEF_TYPE_POINTER == value_type_get(val)) {
          value_dereference(val);
        }
      } else if (jvals[JAL_VAL_TYPE_PUT]) {
        pfile_log(pf, PFILE_LOG_ERR, 
            "Attempted read from an OUT volatile parameter (%s)", ptr);
      }
      /* `p` bound to an INDEXED pseudo (`p is parr`, pointer-to-array):
       * route the rvalue to the linked 'get BEFORE postfix so `p[i]`
       * flows through the call machinery exactly like direct `parr[i]`
       * (const and runtime i, EOF tails, operator contexts -- shared).
       * Scalar pseudo links keep the post-postfix swap below. */
      if ((JAL_PARSE_VALUE_TYPE_RVALUE == type) && val
          && (VARIABLE_DEF_TYPE_POINTER == value_type_get(val))
          && !jal_value_points_to_callable_function(val)
          && !pfile_parse_call_data_ptr_arg(pf)
          && !pfile_parse_count_operand(pf)) {
        value_t igetv;

        igetv = jal_pointer_link_indexed_get_get(pf, value_variable_get(val));
        if (igetv) {
          /* take val's reference from jvals before replacing it (the
           * value_lock that would balance a plain release comes later) */
          if (jvals[JAL_VAL_TYPE_BASE] == val) {
            jvals[JAL_VAL_TYPE_BASE] = VALUE_NONE;
          }
          value_release(val);
          val         = igetv;
          parse_flags = JAL_PARSE_CALL_FLAG_GET;
        }
      }
    }
    if (val) {
      boolean_t want_call;

      value_lock(val);
      /* capture the identifier before the token buffer is overwritten
       * by pf_token_get below (hard-reserved cast names are <= 5 bytes) */
      if (jal_string_cast_hard_is(ptr)) {
        strcpy(hard_cast_nm, ptr);
      }
      pf_token_get(pf, PF_TOKEN_NEXT);
      /* hard-reserved text casts (2026-10-06): the `hex(` / `bin(` call
       * shape is ALWAYS the cast, even when a symbol of that name
       * resolves. Undefined names reach the cast through the
       * not-found hook below; this site defeats the one remaining
       * conflicting shape -- a user-defined function of that name being
       * called. Bare uses keep symbol semantics (library formals named
       * `bin`). The call is parsed anyway so tokens stay in sync. */
      if (hard_cast_nm[0]
          && (JAL_PARSE_VALUE_TYPE_RVALUE == type)
          && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "(")) {
        pfile_log(pf, PFILE_LOG_ERR,
            "'%s' is reserved for the text cast"
            " (a called name is always the cast)", hard_cast_nm);
      }
      /* Match **`jal_parse_assign`**: after the identifier, allow **`.member`** and **`[idx]`**
       * so **`p is arr[1]`** (POINTER_ASSIGN RHS) parses as an lvalue, not leaving **`[`** at
       * top level (would become "unexpected token" at EOF). */
      (void) jal_parse_postfix(pf, &val, jvals);
      /* A character through a string POINTER is a valid store target since
       * 2026-11-04: the assignment chain routes the element view to
       * `jal_string_subscript_write_emit`, which stores through the handle
       * and bounds-checks the index against the block's CAP (reporting
       * `_string_error_range`).  This used to be refused here because the
       * chain would reinterpret the element as a whole string (writing the
       * RHS as text) and, before read support, the store silently
       * overwrote the handle byte. */
      /* RVALUE heap-string subscript: str[i] must read the i-th
       * CHARACTER, not the handle's storage (off/cap/len) -- the normal
       * element view on a heap string would do exactly that. Swap the
       * view for the emitted payload load so the byte composes with
       * everything downstream (==, chains, call arguments). */
      if ((JAL_PARSE_VALUE_TYPE_RVALUE == type) && val
          && jal_string_fixed_index_p(val)) {
        value_t byte_val = jal_string_subscript_read_emit(pf, val);

        if (byte_val) {
          value_release(val);
          val = byte_val;
        }
      } else if ((JAL_PARSE_VALUE_TYPE_RVALUE == type) && val
          && jal_string_subscript_value_is(val)) {
        value_t byte_val = VALUE_NONE;

        {
          value_t sbase = VALUE_NONE;
          value_t sidx  = VALUE_NONE;

          if (jal_string_subscript_split_public(pf, val, &sbase, &sidx)) {
            variable_def_t bdef;
            value_t        dst;

            bdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
                VARIABLE_DEF_FLAG_NONE, 1);
            dst = bdef ? pfile_value_temp_get_from_def(pf, bdef)
              : VALUE_NONE;
            if (dst) {
              jal_sem_str_load_emit(pf, dst, sbase, sidx);
              byte_val = dst;
            }
            value_release(sbase);
            value_release(sidx);
          }
        }
        if (!byte_val) {
          byte_val = jal_string_subscript_read_emit(pf, val);
        }
        if (byte_val) {
          value_release(val);
          val = byte_val;
        }
      }
      /* RVALUE formal subscript: the read is deferred too.  A generic body
       * reads the formal's ARRAY element, but a clone re-flavored to a
       * string handle must read the heap PAYLOAD -- one node, lowered per
       * the active procedure (see jal_sem_lower). */
      if ((JAL_PARSE_VALUE_TYPE_RVALUE == type) && val) {
        value_t formal_byte;

        formal_byte = jal_sem_str_load_emit_formal(pf, val);
        if (formal_byte) {
          value_release(val);
          val = formal_byte;
        }
      }
      /* RVALUE: data pointer without a pseudo-GET reads through the slot (like *p in C).
       * Apply after `[` / `.` postfix so `p[i]` still parses on pointer-to-array. */
      if ((JAL_PARSE_VALUE_TYPE_RVALUE == type) && val
          && (VARIABLE_DEF_TYPE_POINTER == value_type_get(val))
          && !jal_value_points_to_callable_function(val)) {
        if (!pfile_parse_call_data_ptr_arg(pf)) {
          variable_t    rpv;
          variable_const_t rofs;

          /* through-read (`x = p`, `x = p[i]`, `x = slot[j]`): a USE of
           * the slot -- the must-bind check must not be silenced by the
           * assign bump store forms incur; const element offsets feed
           * the pointer-slot-array element check */
          rpv = value_variable_get(val);
          if (rpv) {
            jal_pointer_use_before_bind_check(pf, rpv, "data");
            variable_use_ct_bump(rpv, CTR_BUMP_INCR);
            if (jal_value_const_baseofs_get(val, &rofs)) {
              variable_pointer_slot_use_note(rpv, rofs);
            }
          }
          value_dereference(val);
        }
      }
      /* `p is sym` (data pointer): if `sym` has `'get`, scalar rvalue `p` uses GET like `sym`. */
      if ((JAL_PARSE_VALUE_TYPE_RVALUE == type) && val
          && value_is_indirect(val)
          && value_flag_test(val, VALUE_FLAG_POINTER)
          && !jal_value_points_to_callable_function(val)
          && !pfile_parse_call_data_ptr_arg(pf)
          && !value_is_array(val)) {
        variable_t    pv;
        const char   *nm;

        pv = value_variable_get(val);
        nm = (pv) ? variable_pointer_rvalue_link_name_get(pv) : 0;
        if (nm && nm[0]) {
          value_t jv[JAL_VAL_TYPE_CT];

          if (jal_value_find_by_name(pf, nm, jv) && jv[JAL_VAL_TYPE_GET]) {
            value_t getv;

            getv = jv[JAL_VAL_TYPE_GET];
            jv[JAL_VAL_TYPE_GET] = VALUE_NONE;
            jal_value_release(jv);
            value_release(val);
            val         = getv;
            parse_flags = JAL_PARSE_CALL_FLAG_GET;
            if (VARIABLE_DEF_TYPE_POINTER == value_type_get(val)) {
              value_dereference(val);
            }
          } else {
            jal_value_release(jv);
          }
        }
      }
      /* Functions used as rvalues should be called implicitly, matching original compiler behavior.
       * Procedure/function pointers: only treat as a call when `(` follows (e.g. fp(42)). */
      want_call = (parse_flags & JAL_PARSE_CALL_FLAG_GET)
          || ((JAL_PARSE_VALUE_TYPE_LVALUE_FOR_POINTER_IS != type)
              && (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(val)))
          || ((JAL_PARSE_VALUE_TYPE_RVALUE == type)
              && jal_value_points_to_callable_function(val)
              && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "("));
      if (want_call) {
        value_t tval;

        tval = jal_parse_call(pf, val, parse_flags);
        value_release(val);
        val = tval;
        if (!tval) {
          pfile_log(pf, PFILE_LOG_ERR, "no return value");
        }
      }
    }
    jal_value_release(jvals);
  }
  if (!val
    && (JAL_PARSE_VALUE_TYPE_RVALUE == type)
    && jal_string_cast_is(ptr)) {
    /* a text-cast name that resolved to no symbol: the identifier
     * token is still current (nothing was consumed on the not-found
     * path), so the cast shape `name(` is the one remaining meaning */
    val = jal_string_cast_parse_emit(pf);
  }
  if (val) {
    jal_string_error_rvalue_consumed(pf,
        (JAL_PARSE_VALUE_TYPE_RVALUE == type) ? 1 : 0, &val);
    jal_error_core_rvalue_consumed(pf,
        (JAL_PARSE_VALUE_TYPE_RVALUE == type) ? 1 : 0, &val);
  }
  return val;
}

/* the parse-time COUNT lowering: string length, array bound, or the
 * backing _name_count of a pointer.  Shared with the semantic pass so a
 * deferred COUNT node lowers exactly like the immediate path. */
static value_t jal_value_count_lower(pfile_t *pf, value_t tmp,
    boolean_t allow_scalar)
{
  value_t val;
  value_t v;

  val = VALUE_NONE;
  v = tmp;
  if (jal_pointer_var_is_pseudo_linked(pf, value_variable_get(v))) {
    /* the pseudo array has no bound; the pointee [N] would lie */
    pfile_log(pf, PFILE_LOG_ERR,
        "COUNT() of a pointer bound to a pseudo array is not known");
    v = VALUE_NONE;
  } else if (jal_string_is_dynamic(v)) {
    val = jal_string_length_value_get(pf, v);
  } else if (value_is_array(v)
      && value_def_get(v)
      && variable_def_flag_test(value_def_get(v), VARIABLE_DEF_FLAG_STRING)
      && !variable_def_flag_test(value_def_get(v),
           VARIABLE_DEF_FLAG_STRING_DYNAMIC)
      && value_variable_get(v)
      && variable_is_const(value_variable_get(v))) {
    /* a constant string is exactly its text: a zero-padded element of an
     * inferred constant string array counts only the characters */
    val = jal_string_const_text_len_value_get(pf, v);
  } else if (value_is_array(v)) {
    val = pfile_constant_get(pf,
        variable_def_member_ct_get(
          variable_def_member_get(
            value_def_get(
              v))),
        VARIABLE_DEF_NONE);
  } else if (value_is_pointer(v)
      || (value_flag_test(v, VALUE_FLAG_POINTER)
          && value_is_indirect(v))) {
    const char *vname;
    char       *ct_name;

    /* `jal_parse_value`(RVALUE) derefs data pointers to the pointee type;
     * COUNT still needs the backing `_name_count` slot. */
    vname = value_name_get(v);
    ct_name = MALLOC(8 + strlen(vname));
    if (!ct_name) {
      pfile_log_syserr(pf, ENOMEM);
    } else {
      sprintf(ct_name, "_%s_count", vname);
      val = pfile_value_find(pf, PFILE_LOG_NONE, ct_name);
      if (VALUE_NONE == val) {
        val = jal_value_find_open_array_count_param(pf, ct_name);
      }
      FREE(ct_name);
    }
  }
  if ((VALUE_NONE == val) && allow_scalar) {
    val = pfile_constant_get(pf, value_byte_sz_get(v),
        VARIABLE_DEF_NONE);
  }
  if (VALUE_NONE == val) {
    pfile_log(pf, PFILE_LOG_ERR, "\"%s\" is not an array",
        v ? value_name_get(v) : "?");
  }
  return val;
}

/* phase 2: the semantic pass lowers a deferred COUNT with the same rules */
value_t jal_sem_count_value_get(pfile_t *pf, value_t val)
{
  return jal_value_count_lower(pf, val, BOOLEAN_TRUE);
}

static value_t value_get_length_common(pfile_t *pf, boolean_t allow_scalar)
{
  value_t val;

  val = VALUE_NONE;
  if (pf_token_is(pf, PF_TOKEN_NEXT, PFILE_LOG_ERR, "(")) {
    value_t tmp;

    pf_token_get(pf, PF_TOKEN_NEXT);
    pfile_parse_count_operand_push(pf);
    tmp = jal_parse_expr(pf);
    pfile_parse_count_operand_pop(pf);
    if (VALUE_NONE != tmp) {
      if (jal_sem_count_wanted(pf, tmp)) {
        variable_def_t wdef;
        value_t        dst;

        wdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
            VARIABLE_DEF_FLAG_NONE, 2);
        dst = wdef ? pfile_value_temp_get_from_def(pf, wdef)
          : VALUE_NONE;
        if (dst) {
          jal_sem_count_emit(pf, dst, tmp);
          val = dst;
        } else {
          val = jal_value_count_lower(pf, tmp, allow_scalar);
        }
      } else {
        val = jal_value_count_lower(pf, tmp, allow_scalar);
      }
      value_release(tmp);
    }
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
      pf_token_get(pf, PF_TOKEN_NEXT);
    }
  }
  return val;
}

/* COUNT(...) — canonical length / element-count operator (same rules as _LENGTH). */
static value_t value_get_count(pfile_t *pf)
{
  return value_get_length_common(pf, BOOLEAN_TRUE);
}

/* _LENGTH(...) — legacy spelling of COUNT() */
static value_t value_get_length(pfile_t *pf)
{
  return value_get_length_common(pf, BOOLEAN_TRUE);
}

static value_t value_get_whereis(pfile_t *pf)
{
  value_t val;

  val = VALUE_NONE;
  if (pf_token_is(pf, PF_TOKEN_NEXT, PFILE_LOG_ERR, "(")) {
    pf_token_get(pf, PF_TOKEN_NEXT);
  }
  if (!jal_token_is_identifier(pf)) {
    pfile_log(pf, PFILE_LOG_ERR, "identifier expected");
  } else {
    const char *ptr;
    label_t     lbl;
    boolean_t   direct_result;
    boolean_t   root_pointer_slot;
    boolean_t   root_const_scalar;

    ptr = pf_token_get(pf, PF_TOKEN_CURRENT);
    lbl = pfile_label_find(pf, PFILE_LOG_NONE, ptr);
    direct_result = BOOLEAN_FALSE;
    root_pointer_slot = BOOLEAN_FALSE;
    root_const_scalar = BOOLEAN_FALSE;
    if (lbl) {
      pf_token_get(pf, PF_TOKEN_NEXT);
    } else {
      variable_t root_var;

      root_var = pfile_variable_find(pf, PFILE_LOG_NONE, ptr, 0);
      if (root_var) {
        root_pointer_slot = variable_is_pointer(root_var)
          || jal_variable_is_array_of_pointers(root_var)
          || jal_variable_tree_contains_pointer(root_var);
        root_const_scalar = variable_is_const(root_var)
          && !variable_is_array(root_var);
        variable_release(root_var);
      }
      val = jal_parse_value(pf, JAL_PARSE_VALUE_TYPE_LVALUE_FOR_POINTER_IS);
      if (val) {
        variable_t ptr_var;

        ptr_var = value_variable_get(val);
        if (root_const_scalar && value_is_const(val)
            && !value_baseofs_get(val) && !value_is_array(val)) {
          pfile_log(pf, PFILE_LOG_ERR, "Cannot use whereis() on a constant");
          value_release(val);
          val = VALUE_NONE;
        } else if (root_pointer_slot
            || (ptr_var
              && (variable_is_pointer(ptr_var)
                || jal_variable_is_array_of_pointers(ptr_var)
                || jal_variable_tree_contains_pointer(ptr_var)
                || value_is_pointer(val)
                || value_flag_test(val, VALUE_FLAG_POINTER)))) {
          value_t target;
          variable_const_t slot_ofs;

          target = VALUE_NONE;
          if (jal_value_const_baseofs_get(val, &slot_ofs)) {
            if (ptr_var && variable_is_pointer(ptr_var)) {
              target = variable_pointer_whereis_target_get(ptr_var);
            }
            if (!target && ptr_var) {
              target = variable_pointer_whereis_slot_target_get(ptr_var,
                  slot_ofs);
            }
          } else {
            value_t direct;

            direct = value_clone(val);
            if (direct) {
              variable_def_t def;

              def = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
                  VARIABLE_DEF_FLAG_NONE, 2);
              value_def_set(direct, def);
              value_indirect_clear(direct);
              value_flag_clr(direct, VALUE_FLAG_POINTER);
              value_flag_set(direct, VALUE_FLAG_PTR_SLOT_RAW);
              value_release(val);
              val = direct;
              direct_result = BOOLEAN_TRUE;
            }
          }
          if (target) {
            pfile_proc_t *proc;

            value_release(val);
            proc = value_is_function(target) ? value_proc_get(target)
              : PFILE_PROC_NONE;
            if (proc) {
              lbl = pfile_proc_label_get(proc);
              label_lock(lbl);
              val = VALUE_NONE;
            } else {
              val = value_clone(target);
            }
          } else if (!direct_result) {
            value_release(val);
            val = pfile_constant_get(pf, 0, VARIABLE_DEF_NONE);
            direct_result = BOOLEAN_TRUE;
          }
        }
      } else {
        pfile_log(pf, PFILE_LOG_ERR, "%s not found", ptr);
      }
    }
    if (lbl || (val && !direct_result)) {
      variable_def_t def;
      variable_t     var;

      def = variable_def_alloc(0, (lbl) ? VARIABLE_DEF_TYPE_LABEL
          : VARIABLE_DEF_TYPE_VALUE, VARIABLE_DEF_FLAG_VOLATILE, 2);
      var = variable_alloc(TAG_NONE, def);
      if (lbl) {
        variable_label_set(var, lbl);
      } else {
        variable_value_set(var, val);
      }
      value_release(val);
      val = value_alloc(var);
      variable_release(var);
      label_release(lbl);
    }
  }
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
    pf_token_get(pf, PF_TOKEN_NEXT);
  }
  return val;
}

/* `_task_core(proc())`: the core that last claimed the task's slot
 * (1 = PRO, 2 = APP, 0 = never ran).  `proc()` matches the task
 * statements' addressing. */
static value_t value_get_task_core(pfile_t *pf)
{
  value_t val;

  val = VALUE_NONE;
  if (pf_token_is(pf, PF_TOKEN_NEXT, PFILE_LOG_ERR, "(")) {
    pf_token_get(pf, PF_TOKEN_NEXT);       /* to the task name */
  }
  if (!jal_token_is_identifier(pf)) {
    pfile_log(pf, PFILE_LOG_ERR, "task name expected");
  } else {
    value_t   jvals[JAL_VAL_TYPE_CT];
    boolean_t found;

    found = jal_value_find(pf, pf_token_get(pf, PF_TOKEN_CURRENT), jvals);
    {
      pfile_proc_t *proc;

      proc = (found) ? value_proc_get(jvals[JAL_VAL_TYPE_BASE])
                     : PFILE_PROC_NONE;
      if (!found || !proc
          || !pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)) {
        pfile_log(pf, PFILE_LOG_ERR, "task name expected");
      } else {
        value_t cell;

        /* consume the task's `()` (also on the error path, so the
         * statement does not cascade) */
        pf_token_get(pf, PF_TOKEN_NEXT);
        if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "(")) {
          pf_token_get(pf, PF_TOKEN_NEXT);
        }
        if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, ")")) {
          pf_token_get(pf, PF_TOKEN_NEXT);
        }
        if (jal_target_enable_cores_get(pf) < 2U) {
          pfile_log(pf, PFILE_LOG_ERR,
              "_task_core needs `pragma target enable_cores 2`");
          cell = VALUE_NONE;
        } else {
          cell = jal_task_last_core_cell_get(pf);
        }
        if (cell) {
          value_t ofs;

          ofs = pfile_constant_get(pf,
              task_alg_slot_of(pf, proc), VARIABLE_DEF_NONE);
          jal_val_baseofs_add(pf, cell, ofs);
          value_release(ofs);
          if (value_is_array(cell)) {
            value_dereference(cell);
          }
          val = cell;
        }
      }
    }
    if (found) {
      jal_value_release(jvals);
    }
  }
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
    pf_token_get(pf, PF_TOKEN_NEXT);
  }
  return val;
}

static value_t value_get_defined(pfile_t *pf)
{
  value_t val;

  val = VALUE_NONE;
  if (pf_token_is(pf, PF_TOKEN_NEXT, PFILE_LOG_ERR, "(")) {
    pf_token_get(pf, PF_TOKEN_NEXT);
  }
  if (!jal_token_is_identifier(pf)) {
    pfile_log(pf, PFILE_LOG_ERR, "identifier expected");
  } else {
    const char      *ptr;
    label_t          lbl;
    value_t          tst_val;
    variable_def_t   vdef;

    vdef    = variable_def_alloc(0, VARIABLE_DEF_TYPE_BOOLEAN, 0, 1);
    ptr     = pf_token_get(pf, PF_TOKEN_CURRENT);
    lbl     = pfile_label_find(pf, PFILE_LOG_NONE, ptr);
    tst_val = pfile_value_find(pf, PFILE_LOG_NONE, ptr);
    /* Must test before release: tst_val/lbl handles are invalid after release. */
    val = pfile_constant_get(pf,
        (lbl != LABEL_NONE) || (tst_val != VALUE_NONE),
        vdef);
    value_release(tst_val);
    label_release(lbl);
    pf_token_get(pf, PF_TOKEN_NEXT);
  }
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
    pf_token_get(pf, PF_TOKEN_NEXT);
  }
  return val;
}

/*
 * Maximum nesting of jal_parse_expr.  The '(' case in value_get calls
 * jal_parse_expr again, so a left-parenthesis run recurses once per
 * character: before this cap, 50 000 nested '(' (a 100 kB input file)
 * overflowed the C stack and killed the process with SIGSEGV.  Real
 * programs nest a handful deep; 256 leaves two orders of magnitude of
 * headroom while keeping the worst-case stack use well under 64 kB.
 */
#define JAL_EXPR_MAX_DEPTH 256U

static unsigned jal_expr_depth; /* current jal_parse_expr nesting */

/*
 * NAME
 *   jal_expr_depth_error
 *
 * DESCRIPTION
 *   report the nesting-limit diagnostic (once; the caller resynchronises
 *   so the unwinding expression does not repeat it per level)
 */
static void jal_expr_depth_error(pfile_t *pf)
{
  /* force: the same suppression applies to a disabled region */
  pfile_log_force(pf, PFILE_LOG_ERR,
      "expression nested too deeply (limit %u); simplify the expression",
      JAL_EXPR_MAX_DEPTH);
}

/*
 * NAME
 *   jal_expr_skip_to_close
 *
 * DESCRIPTION
 *   consume tokens up to and including the ')' that closes a construct
 *   whose '(' has already been consumed.  Used only on the nesting-limit
 *   error path so the rest of the expression is parsed once, not once
 *   per abandoned level.
 */
static void jal_expr_skip_to_close(pfile_t *pf)
{
  unsigned depth;

  depth = 1U;
  while ((0U != depth) && !pf_token_is_eof(pf)) {
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "(")) {
      depth++;
    } else if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, ")")) {
      depth--;
    }
    if (0U != depth) {
      pf_token_get(pf, PF_TOKEN_NEXT);
    }
  }
  if (0U == depth) {
    pf_token_get(pf, PF_TOKEN_NEXT); /* step past the closing ')' */
  }
}

/* Hidden byref type tag predicates.  Each predicate takes one value:
 * `_is_byte(a)'.  When the value is a byref formal of the enclosing routine
 * its type is the caller's view, so the hidden runtime tag is tested; any
 * other value whose type is known at compile time folds to a constant (see
 * jal_value_type_tag).  The tag is a bitmask (see libcore/byref_tag.h); the
 * runtime form is `(tag & mask) == value', so the single-type fold can
 * replace the tag with its constant and the back end folds the AND/EQ
 * chain.  `_is_byte(a)' etc. ignore the SIGNED bit, keeping the old
 * size-based behaviour for sbyte/sword/sdword; the `_is_s*()' predicates
 * test it.  The array predicates test the matching element code;
 * `_is_array(a)'/`_is_string(a)' are the kind-only tests.  A pointer actual
 * carries its pointee code, so it is tested by the pointee predicates. */
typedef struct jal_byref_is_ {
  const char *name;
  unsigned    mask;
  unsigned    value;
} jal_byref_is_t;

static const jal_byref_is_t jal_byref_is[] = {
  { "_is_byte",            BYREF_TAG_SCALAR_MASK, BYREF_TAG_BYTE },
  { "_is_word",            BYREF_TAG_SCALAR_MASK, BYREF_TAG_WORD },
  { "_is_dword",           BYREF_TAG_SCALAR_MASK, BYREF_TAG_DWORD },
  { "_is_qword",           BYREF_TAG_SCALAR_MASK, BYREF_TAG_QWORD },
  { "_is_oword",           BYREF_TAG_SCALAR_MASK, BYREF_TAG_OWORD },
  { "_is_float",           BYREF_TAG_SCALAR_MASK, BYREF_TAG_FLOAT },
  { "_is_sbyte",           BYREF_TAG_SIGNED_MASK,
      BYREF_TAG_SIGNED | BYREF_TAG_BYTE },
  { "_is_sword",           BYREF_TAG_SIGNED_MASK,
      BYREF_TAG_SIGNED | BYREF_TAG_WORD },
  { "_is_sdword",          BYREF_TAG_SIGNED_MASK,
      BYREF_TAG_SIGNED | BYREF_TAG_DWORD },
  { "_is_sqword",          BYREF_TAG_SIGNED_MASK,
      BYREF_TAG_SIGNED | BYREF_TAG_QWORD },
  { "_is_soword",          BYREF_TAG_SIGNED_MASK,
      BYREF_TAG_SIGNED | BYREF_TAG_OWORD },
  { "_is_string",          BYREF_TAG_STRING_MASK, BYREF_TAG_STRING },
  { "_is_array",           BYREF_TAG_ARRAY, BYREF_TAG_ARRAY },
  { "_is_byte_array",      BYREF_TAG_SCALAR_MASK,
      BYREF_TAG_ARRAY | BYREF_TAG_BYTE },
  { "_is_word_array",      BYREF_TAG_SCALAR_MASK,
      BYREF_TAG_ARRAY | BYREF_TAG_WORD },
  { "_is_dword_array",     BYREF_TAG_SCALAR_MASK,
      BYREF_TAG_ARRAY | BYREF_TAG_DWORD },
  { "_is_qword_array",     BYREF_TAG_SCALAR_MASK,
      BYREF_TAG_ARRAY | BYREF_TAG_QWORD },
  { "_is_oword_array",     BYREF_TAG_SCALAR_MASK,
      BYREF_TAG_ARRAY | BYREF_TAG_OWORD },
  { "_is_float_array",     BYREF_TAG_SCALAR_MASK,
      BYREF_TAG_ARRAY | BYREF_TAG_FLOAT },
  { "_is_sbyte_array",     BYREF_TAG_SIGNED_MASK,
      BYREF_TAG_SIGNED | BYREF_TAG_ARRAY | BYREF_TAG_BYTE },
  { "_is_sword_array",     BYREF_TAG_SIGNED_MASK,
      BYREF_TAG_SIGNED | BYREF_TAG_ARRAY | BYREF_TAG_WORD },
  { "_is_sdword_array",    BYREF_TAG_SIGNED_MASK,
      BYREF_TAG_SIGNED | BYREF_TAG_ARRAY | BYREF_TAG_DWORD },
  { "_is_sqword_array",    BYREF_TAG_SIGNED_MASK,
      BYREF_TAG_SIGNED | BYREF_TAG_ARRAY | BYREF_TAG_QWORD },
  { "_is_soword_array",    BYREF_TAG_SIGNED_MASK,
      BYREF_TAG_SIGNED | BYREF_TAG_ARRAY | BYREF_TAG_OWORD }
};

/* A `pragma byref_clone on' body re-flavors a byref formal as a dynamic
 * string handle, so the clone has no hidden tag member for it.  When the
 * argument names that formal, `_is_string(arg)' is statically true and
 * every other predicate false. */
static boolean_t jal_proc_formal_is_dynamic_string(pfile_proc_t *proc,
    const char *name)
{
  variable_def_member_t mbr;

  if (!proc || (PFILE_PROC_NONE == proc) || !name) {
    return BOOLEAN_FALSE;
  }
  for (mbr = variable_def_member_get(pfile_proc_def_get(proc));
       mbr; mbr = variable_def_member_link_get(mbr)) {
    variable_def_t mdef;
    const char    *tag;
    flag_t         flags;

    tag  = variable_def_member_tag_get(mbr);
    mdef = variable_def_member_def_get(mbr);
    if (!tag || !mdef || strcmp(tag, name)) {
      continue;
    }
    flags = variable_def_flags_get_all(mdef);
    return ((flags & VARIABLE_DEF_FLAG_STRING)
        && (flags & VARIABLE_DEF_FLAG_STRING_DYNAMIC))
      ? BOOLEAN_TRUE : BOOLEAN_FALSE;
  }
  return BOOLEAN_FALSE;
}

/* member index of the hidden `_<name>_tag' parameter that marks the named
 * argument as a byref formal of the routine; FALSE when it is not one. */
static boolean_t jal_proc_byref_tag_index(pfile_proc_t *proc,
    const char *name, size_t *idx)
{
  variable_def_member_t mbr;
  char                 *want;
  size_t                ii;

  if (!proc || (PFILE_PROC_NONE == proc) || !name || !idx) {
    return BOOLEAN_FALSE;
  }
  want = MALLOC(strlen(name) + 6);
  if (!want) {
    return BOOLEAN_FALSE;
  }
  strcpy(want, "_");
  strcat(want, name);
  strcat(want, "_tag");
  for (ii = 0, mbr = variable_def_member_get(pfile_proc_def_get(proc));
       mbr;
       ii++, mbr = variable_def_member_link_get(mbr)) {
    const char *tag;

    tag = variable_def_member_tag_get(mbr);
    if (tag && !strcmp(tag, want)) {
      *idx = ii;
      FREE(want);
      return BOOLEAN_TRUE;
    }
  }
  FREE(want);
  return BOOLEAN_FALSE;
}

/* the boolean constant a statically folded or refused predicate yields */
static value_t jal_byref_is_const(pfile_t *pf, boolean_t truth)
{
  variable_def_t bdef;

  bdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_BOOLEAN,
      VARIABLE_DEF_FLAG_NONE, 1);
  return pfile_constant_get(pf, truth ? 1 : 0, bdef);
}

/* the constant a statically known type yields for one predicate */
static value_t jal_byref_is_eval(pfile_t *pf, int tag, unsigned mask,
    unsigned value)
{
  boolean_t truth;

  truth = BOOLEAN_FALSE;
  if (JAL_VALUE_TAG_ARRAY_OTHER == tag) {
    /* an array whose element type has no code: only `_is_array' is true */
    truth = ((BYREF_TAG_ARRAY == mask) && (BYREF_TAG_ARRAY == value))
      ? BOOLEAN_TRUE : BOOLEAN_FALSE;
  } else if ((tag >= 0) && ((((unsigned) tag) & mask) == value)) {
    truth = BOOLEAN_TRUE;
  }
  return jal_byref_is_const(pf, truth);
}

static value_t value_get_byref_is(pfile_t *pf, const char *name,
    unsigned mask, unsigned value)
{
  pfile_proc_t *proc;
  char         *formal;
  const char   *tok;
  size_t        tag_ix;
  value_t       pv;
  value_t       val;
  value_t       tval;
  value_t       maskval;
  value_t       cval;
  value_t       andval;
  value_t       dst;
  int           tag;

  pf_token_get(pf, PF_TOKEN_NEXT);              /* the predicate name */
  if (!pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, "(")) {
    return jal_byref_is_const(pf, BOOLEAN_FALSE);
  }
  pf_token_get(pf, PF_TOKEN_NEXT);              /* step past '(' */
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, ")")) {
    pfile_log(pf, PFILE_LOG_ERR,
      "`%s()` requires a value as its argument", name);
    jal_expr_skip_to_close(pf);
    return jal_byref_is_const(pf, BOOLEAN_FALSE);
  }
  proc = pfile_proc_active_get(pf);
  if (jal_token_is_identifier(pf)) {
    tok = pf_token_get(pf, PF_TOKEN_CURRENT);
    formal = MALLOC(strlen(tok) + 1);
    if (!formal) {
      pfile_log_syserr(pf, ENOMEM);
      jal_expr_skip_to_close(pf);
      return jal_byref_is_const(pf, BOOLEAN_FALSE);
    }
    strcpy(formal, tok);
    pf_token_get(pf, PF_TOKEN_NEXT);            /* step past the name */
    if (jal_proc_byref_tag_index(proc, formal, &tag_ix)) {
      /* a byref formal: its type is the caller's view, so test the hidden
       * tag (single-type call sites fold it in the back end) */
      FREE(formal);
      if (!pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
        jal_expr_skip_to_close(pf);
        return jal_byref_is_const(pf, BOOLEAN_FALSE);
      }
      pf_token_get(pf, PF_TOKEN_NEXT);          /* step past ')' */
      pv = (tag_ix < pfile_proc_param_ct_get(proc))
        ? pfile_proc_param_get(proc, tag_ix)
        : VALUE_NONE;
      if (!pv) {
        pfile_log(pf, PFILE_LOG_ERR, "byref type tag is not available");
        return jal_byref_is_const(pf, BOOLEAN_FALSE);
      }
      tval    = value_clone(pv);
      maskval = pfile_constant_get(pf, mask, VARIABLE_DEF_NONE);
      cval    = pfile_constant_get(pf, value, VARIABLE_DEF_NONE);
      andval  = VALUE_NONE;
      dst     = VALUE_NONE;
      if (tval && maskval && cval) {
        pfile_cmd_op_add(pf, OPERATOR_ANDB, &andval, tval, maskval);
        if (andval) {
          pfile_cmd_op_add(pf, OPERATOR_EQ, &dst, andval, cval);
        }
      }
      value_release(tval);
      value_release(maskval);
      value_release(cval);
      value_release(andval);
      return dst;
    }
    if (jal_proc_formal_is_dynamic_string(proc, formal)) {
      boolean_t truth;

      truth = (BYREF_TAG_STRING == value) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
      FREE(formal);
      if (!pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
        jal_expr_skip_to_close(pf);
        return jal_byref_is_const(pf, BOOLEAN_FALSE);
      }
      pf_token_get(pf, PF_TOKEN_NEXT);          /* step past ')' */
      return jal_byref_is_const(pf, truth);
    }
    if (!pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, ")")) {
      pfile_log(pf, PFILE_LOG_ERR,
        "`%s()` takes a value name, not a call or subscript", name);
      FREE(formal);
      jal_expr_skip_to_close(pf);
      return jal_byref_is_const(pf, BOOLEAN_FALSE);
    }
    /* any other value with a type known at compile time folds to a
     * constant; a name that is not a value reports the lookup miss */
    val = pfile_value_find(pf, PFILE_LOG_ERR, formal);
    FREE(formal);
    if (!val) {
      jal_expr_skip_to_close(pf);
      return jal_byref_is_const(pf, BOOLEAN_FALSE);
    }
    pf_token_get(pf, PF_TOKEN_NEXT);            /* step past ')' */
    tag = jal_value_type_tag(val);
    value_release(val);
    return jal_byref_is_eval(pf, tag, mask, value);
  }
  /* a literal constant has a known type too */
  val = jal_token_to_constant(pf, PFILE_LOG_NONE);
  if (!val) {
    pfile_log(pf, PFILE_LOG_ERR,
      "value expected in `%s(...)`", name);
    jal_expr_skip_to_close(pf);
    return jal_byref_is_const(pf, BOOLEAN_FALSE);
  }
  pf_token_get(pf, PF_TOKEN_NEXT);              /* step past the literal */
  if (!pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
    value_release(val);
    jal_expr_skip_to_close(pf);
    return jal_byref_is_const(pf, BOOLEAN_FALSE);
  }
  pf_token_get(pf, PF_TOKEN_NEXT);              /* step past ')' */
  tag = jal_value_type_tag(val);
  value_release(val);
  return jal_byref_is_eval(pf, tag, mask, value);
}

static value_t value_get_byref_is_named(pfile_t *pf)
{
  size_t ii;

  for (ii = 0; ii < COUNT(jal_byref_is); ii++) {
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE,
          jal_byref_is[ii].name)) {
      return value_get_byref_is(pf, jal_byref_is[ii].name,
          jal_byref_is[ii].mask, jal_byref_is[ii].value);
    }
  }
  return VALUE_NONE;
}

/*
 * NAME
 *   value_get
 *
 * DESCRIPTION
 *   get an expression's value
 *
 * RETURN
 *   the parsed value
 */
static value_t value_get(pfile_t *pf)
{
  value_t     val;

  /* valid values: 
       constant ('%' or '$' or decimal #)
       variable name (alpha + alpha|digit|'_')
       '(' -- subfunction
       '!' -- logical NOT
       '-' -- negation (two's complement)
       '~' -- complement (one's complement) */
  val = VALUE_NONE;
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "count")) {
    val = value_get_count(pf);
  } else if (VALUE_NONE != (val = value_get_byref_is_named(pf))) {
    /* the predicate built `(tag & mask) == value' */
  } else if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "_length")) {
    val = value_get_length(pf);
  } else if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "whereis")) {
    val = value_get_whereis(pf);
  } else if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "defined")) {
    val = value_get_defined(pf);
  } else if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE,
        "_task_core")) {
    val = value_get_task_core(pf);
  } else {
    const char *ptr;
    operator_t  op;

    ptr = pf_token_get(pf, PF_TOKEN_CURRENT);
    op = OPERATOR_NULL;
    switch (*ptr) {
      case '!':
        op = ('!' == ptr[1]) ? OPERATOR_LOGICAL : OPERATOR_CMPB;
        /* fall through */
      case '-':
      case '+':
        if ('-' == *ptr) {
          op = OPERATOR_NEG;
        }
        pf_token_get(pf, PF_TOKEN_NEXT); /* this one's done */
        if (jal_expr_depth >= JAL_EXPR_MAX_DEPTH) {
          jal_expr_depth_error(pf);
          /* swallow the rest of the unary chain so the unwind does not
           * re-report the limit once per level (mirrors the '(' skip) */
          while (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "!")
              || pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "-")
              || pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "+")) {
            pf_token_get(pf, PF_TOKEN_NEXT);
          }
          val = VALUE_NONE;
        } else {
          jal_expr_depth++;
          val = value_get(pf);   /* var is the next value */
          jal_expr_depth--;
        }
        /* create the expression:
         *   _t# = var op
         *   and return _t#
         */
        if (val && (OPERATOR_NULL != op)) {
          value_t tmp;

          if ((OPERATOR_NEG == op) && value_is_const(val)) {
            if (value_is_float(val)) {
              tmp = pfile_constant_float_get(pf,
                -value_const_float_get(val), VARIABLE_DEF_NONE);
            } else {
              variable_def_t      def;
              variable_sz_t       sz;
              variable_def_type_t type;
              flag_t              flags;
              variable_const_t    n;

              n = -value_const_get(val);

              if (value_name_get(val)) {
                sz    = value_sz_get(val);
                type  = VARIABLE_DEF_TYPE_INTEGER;
                flags = VARIABLE_DEF_FLAG_SIGNED;
              } else {
                variable_calc_sz_min(n, &sz, &type, &flags);
              }
              if (value_is_universal(val)) {
                flags |= VARIABLE_DEF_FLAG_UNIVERSAL;
              }
              def = variable_def_alloc(0, type, flags, sz);
              tmp = pfile_constant_get(pf, n, def);
            }
            value_release(val);
            val = tmp;
          } else {
            tmp = VALUE_NONE;
            pfile_cmd_op_add(pf, op, &tmp, val, 0);
            value_release(val);
            val = tmp;
          }
        }
        break;
      case '(':
        pf_token_get(pf, PF_TOKEN_NEXT);
        if (jal_expr_depth >= JAL_EXPR_MAX_DEPTH) {
          /* The recursion guard would fire one level down; report it here,
           * once, and swallow the rest of the parenthesised construct so
           * the unwind does not emit "')' expected" once per level. */
          jal_expr_depth_error(pf);
          jal_expr_skip_to_close(pf);
          val = VALUE_NONE;
        } else {
          val = jal_parse_expr(pf);
          /* prepend the existing result to the new result */
          if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
            pf_token_get(pf, PF_TOKEN_NEXT);
          }
        }
        break;
      default:
        if (jal_token_is_identifier(pf)) {
          val = jal_parse_value(pf, JAL_PARSE_VALUE_TYPE_RVALUE);
        } else {
          val = jal_token_to_constant(pf, PFILE_LOG_ERR);
          if (val) {
            pf_token_get(pf, PF_TOKEN_NEXT);
          }
        }
        break;
    }
  }
  (void) jal_parse_postfix(pf, &val, NULL);
  return val;
}

/*
 * NAME
 *   operator_get
 *
 * DESCRIPTION
 *   get an operator
 *
 * RETURN
 *   the operator for the current token
 */
static operator_t operator_get(pfile_t *pf)
{
  static const struct {
    const char *token;
    operator_t     op;
  } operator_token_map[] = {
    {"*",    OPERATOR_MUL},
    {"/",    OPERATOR_DIV},
    {"%",    OPERATOR_MOD},
    {"+",    OPERATOR_ADD},
    {"-",    OPERATOR_SUB},
    {"<<",   OPERATOR_SHIFT_LEFT},
    {">>",   OPERATOR_SHIFT_RIGHT},
    {"<",    OPERATOR_LT},
    {"<=",   OPERATOR_LE},
    {"==",   OPERATOR_EQ},
    {"!=",   OPERATOR_NE},
    {">=",   OPERATOR_GE},
    {">",    OPERATOR_GT},
    {"&",    OPERATOR_ANDB},
    {"|",    OPERATOR_ORB},
    {"^",    OPERATOR_XORB},
    {"!!",   OPERATOR_LOGICAL},
    {".",    OPERATOR_DOT},
    {"[",    OPERATOR_SUBSCRIPT},
  };
  size_t ii;
  operator_t op;

  for (ii = 0; 
       (ii < COUNT(operator_token_map))
        && !pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE,
          operator_token_map[ii].token); 
        ii++)
    ;
  if (ii == COUNT(operator_token_map)) {
    op = OPERATOR_NULL;
  } else {
    op = operator_token_map[ii].op;
    pf_token_get(pf, PF_TOKEN_NEXT);
  }
  return op;
}

/*
 * NAME
 *   jal_expr_state_reset
 *
 * DESCRIPTION
 *   clear the parser's nesting counter so a second compile in the same
 *   process starts at depth 0 (see jal_reset_between_compiles).
 */
void jal_expr_state_reset(void)
{
  jal_expr_depth = 0U;
}

/*
 * NAME
 *   jal_parse_expr
 *
 * DESCRIPTION
 *   parse an expression
 *
 * RETURN
 *   the parsed expression value, or VALUE_NONE when the expression is
 *   nested deeper than JAL_EXPR_MAX_DEPTH
 */
value_t jal_parse_expr(pfile_t *pf)
{
  operator_t  op;
  operator_t  prev_op;
  expr_t     *exprstk;
  value_t     val;

  if (jal_expr_depth >= JAL_EXPR_MAX_DEPTH) {
    jal_expr_depth_error(pf);
    return VALUE_NONE;
  }
  jal_expr_depth++;

  exprstk  = 0;
  op       = OPERATOR_NULL;
  prev_op  = OPERATOR_NULL;
  do {
    val = value_get(pf);
    if (val && jal_string_ragged_array_p(val)
        && !(pfile_parse_count_operand(pf)
          && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, ")"))) {
      /* a ragged constant string array has no whole-value meaning */
      pfile_log(pf, PFILE_LOG_ERR,
          "a ragged constant string array cannot be used as a whole; "
          "index one element");
    }
    if (val
        && (OPERATOR_NULL == prev_op
          || !operator_is_relation(prev_op))
        && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "&")
        && jal_string_is_source(val)) {
      /* String-typed `&` in expression position: evaluate the concat
       * chain into a heap cell (stage 1 of the generalized `&` plan);
       * the chain takes ownership of `val`.  Suppressed when this
       * primary is the RHS of a relation -- `c1 == "a" & c2 == "b"` is
       * the bitwise-AND-of-conditions idiom (JAL has no `and`). */
      value_t temp;

      temp = jal_string_concat_chain_emit(pf, val);
      val = temp;
    }
    if (val && (jal_string_is_dynamic(val)
          || (value_is_array(val) && value_is_string(val)))
        && (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "==")
          || pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "!="))) {
      operator_t string_op;
      value_t    rel;

      string_op = pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "==")
        ? OPERATOR_EQ : OPERATOR_NE;
      pf_token_get(pf, PF_TOKEN_NEXT);
      {
        value_t right;

        right = jal_string_relation_operand_parse(pf);
        /* The left operand is a string, so a `&` after the right operand
         * belongs to the comparison's right-hand side: `s == 5 & "a"`
         * compares against "5a".  A string compared with a number is an
         * error anyway, so the numeric `(s == 5) & ...` reading cannot be
         * what was meant here (unlike the numeric `(c1 == 1) & (c2 == 2)`
         * idiom, which never enters this string path). */
        if (right
            && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "&")) {
          right = jal_string_concat_chain_emit(pf, right);
        }
        if (!right) {
          rel = VALUE_NONE;
        } else if (jal_string_is_dynamic(val)
            || jal_string_is_dynamic(right)) {
          /* the clone's operands are heap handles at parse: compare now
           * (`jal_string_relation_emit`); the deferred node exists for the
           * generic array body's relation, whose representation is unknown
           * until the lowering pass */
          rel = jal_string_relation_emit(pf, val, right, string_op);
        } else {
          /* neither operand is a heap handle, so the representation is
           * known here: compare NOW (a deferred node for a formless
           * relation only re-ran the operand type check later, doubling
           * its diagnostic).  A whole FORMAL relation is still deferred--
           * by the `jal_sem_formal_reflavor_p` capture below. */
          rel = jal_string_relation_emit(pf, val, right, string_op);
        }
      }
      value_release(val);
      val = rel;
    }
    op = operator_get(pf);
    /* A relation whose LEFT operand is a whole FORMAL is deferred: its
     * semantics follow the formal's representation in the lowering
     * procedure (`x == y` compares heap strings CONTENT-wise in a string
     * clone but only the first byte in a generic array body).  The capture
     * happens AFTER the operator is consumed, so an operand this cannot
     * take as one value (`x == y + 1`) simply keeps the ordinary operator
     * path -- the expression machinery has not been bypassed. */
    if (val && ((OPERATOR_EQ == op) || (OPERATOR_NE == op))
        && !jal_string_is_dynamic(val)
        && jal_sem_formal_reflavor_p(pf, val)) {
      value_t right;

      right = jal_string_relation_operand_probe(pf);
      if (right) {
        variable_def_t bdef;
        value_t        rel_dst;

        bdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_BOOLEAN,
            VARIABLE_DEF_FLAG_NONE, 1);
        rel_dst = bdef ? pfile_value_temp_get_from_def(pf, bdef)
          : VALUE_NONE;
        if (rel_dst) {
          jal_sem_relation_emit(pf, rel_dst, val, right, op);
          value_release(val);
          value_release(right);
          val = rel_dst;
          op  = operator_get(pf);
        } else {
          value_release(right);
        }
      }
    }
    if (val) {
      pfile_expr_push(pf, &exprstk, val, op);
      value_release(val);
    }
    prev_op = op;
  } while (OPERATOR_NULL != op);
  if (exprstk) {
    val = expr_val_get(exprstk);
    value_lock(val);
    expr_list_free(&exprstk);
  }
  jal_expr_depth--;
  return val;
}

