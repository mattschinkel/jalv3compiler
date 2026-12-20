/************************************************************
 **
 ** pf_alias.c : whole-program alias/escape summary (Phase 1)
 **
 ** Phase 1 skeleton: a flow-insensitive per-procedure read/write
 ** variable summary over the final p-code.  The direct call graph is
 ** the proc->calls list the parser already builds; this module adds
 ** the variable sets and a dump.  Phase 3 adds the dump-only points-to
 ** probe at the end of this file (JALV2_ALIAS_DUMP).  No codegen change.
 **
 ** Copyright (c) 2026, Matthew Schinkel
 ** All rights reserved
 **
 ************************************************************/

#include <stdlib.h>
#include <string.h>

#include "../libutils/mem.h"
#include "../libutils/types.h"
#include "cmd.h"
#include "cmd_asm.h"
#include "cmd_brch.h"
#include "cmd_op.h"
#include "pf_alias.h"
#include "pf_proc.h"
#include "pfile.h"
#include "value.h"
#include "variable.h"

/* per-procedure summary: distinct variables read / written (direct and
 * transitive through the call graph) */
typedef struct {
  pfile_proc_t *proc;
  variable_t   *reads;
  size_t        reads_ct;
  size_t        reads_alloc;
  variable_t   *writes;
  size_t        writes_ct;
  size_t        writes_alloc;
  variable_t   *reads_trans;
  size_t        reads_trans_ct;
  size_t        reads_trans_alloc;
  variable_t   *writes_trans;
  size_t        writes_trans_ct;
  size_t        writes_trans_alloc;
} pfile_alias_proc_t;

static pfile_alias_proc_t *alias_tab;
static size_t              alias_tab_used;
static size_t              alias_tab_alloc;
static boolean_t           alias_dump_checked;
static boolean_t           alias_dump_on;
/* variables whose address escapes (pointer-bound or byref/open-array actual) */
static variable_t         *escaped_vars;
static size_t              escaped_vars_ct;
static size_t              escaped_vars_alloc;

/* Phase 3 probe state (points-to + candidate counts), defined at the end of
 * this file; torn down with the summary state between compiles. */
static void alias_pts_state_reset(void);
/* Phase 0 devirt probe state (function-value call sites). */
static void alias_fn_state_reset(void);
/* Phase 2b drop-argument state. */
static void alias_droparg_state_reset(void);
/* Phase 2c INDIRECT/FRAME clearing state. */
static void alias_ind_state_reset(void);

/* accepted switch words (same rule as the access recorder) */
static boolean_t alias_env_on(const char *name)
{
  const char *v;
  char        buf[16];
  size_t      n;
  size_t      ii;

  v = getenv(name);
  if ((0 == v) || (0 == *v)) {
    return BOOLEAN_FALSE;
  }
  n = strlen(v);
  if (n >= sizeof(buf)) {
    n = sizeof(buf) - 1;
  }
  for (ii = 0; ii < n; ii++) {
    char c;

    c = v[ii];
    buf[ii] = ((c >= 'A') && (c <= 'Z')) ? (char) (c + ('a' - 'A')) : c;
  }
  buf[n] = 0;
  if ((0 == strcmp(buf, "1")) || (0 == strcmp(buf, "true"))
      || (0 == strcmp(buf, "yes")) || (0 == strcmp(buf, "on"))) {
    return BOOLEAN_TRUE;
  }
  if ((0 == strcmp(buf, "0")) || (0 == strcmp(buf, "false"))
      || (0 == strcmp(buf, "no")) || (0 == strcmp(buf, "off"))) {
    return BOOLEAN_FALSE;
  }
  return BOOLEAN_FALSE;
}

/* strict parse with a default: unset/empty means `def`, an explicit
 * 1/true/yes/on or 0/false/no/off selects the side. */
static boolean_t alias_env_on_default(const char *name, boolean_t def)
{
  const char *v;

  v = getenv(name);
  if ((0 == v) || (0 == *v)) {
    return def;
  }
  return alias_env_on(name);
}

boolean_t pfile_alias_dump_enabled(void)
{
  if (!alias_dump_checked) {
    alias_dump_checked = BOOLEAN_TRUE;
    alias_dump_on      = alias_env_on("JALV2_ALIAS_DUMP");
  }
  return alias_dump_on;
}

void pfile_alias_state_reset(void)
{
  size_t ii;

  alias_pts_state_reset();
  alias_fn_state_reset();
  alias_droparg_state_reset();
  alias_ind_state_reset();
  for (ii = 0; ii < alias_tab_used; ii++) {
    FREE(alias_tab[ii].reads);
    FREE(alias_tab[ii].writes);
    FREE(alias_tab[ii].reads_trans);
    FREE(alias_tab[ii].writes_trans);
  }
  FREE(alias_tab);
  FREE(escaped_vars);
  alias_tab          = 0;
  alias_tab_used     = 0;
  alias_tab_alloc    = 0;
  escaped_vars       = 0;
  escaped_vars_ct    = 0;
  escaped_vars_alloc = 0;
  alias_dump_checked = BOOLEAN_FALSE;
  alias_dump_on      = BOOLEAN_FALSE;
}

/* find the summary slot for proc (NONE when unrecorded) */
static pfile_alias_proc_t *alias_proc_find(pfile_proc_t *proc)
{
  size_t ii;

  for (ii = 0; ii < alias_tab_used; ii++) {
    if (alias_tab[ii].proc == proc) {
      return &alias_tab[ii];
    }
  }
  return 0;
}

/* find or create the summary slot for proc */
static pfile_alias_proc_t *alias_proc_get(pfile_proc_t *proc)
{
  pfile_alias_proc_t *slot;

  slot = alias_proc_find(proc);
  if (slot) {
    return slot;
  }
  if (alias_tab_used == alias_tab_alloc) {
    size_t              n;
    pfile_alias_proc_t *t;

    n = alias_tab_alloc ? (2 * alias_tab_alloc) : 16;
    t = REALLOC(alias_tab, n * sizeof(*t));
    if (!t) {
      return 0;
    }
    alias_tab       = t;
    alias_tab_alloc = n;
  }
  slot                = &alias_tab[alias_tab_used++];
  slot->proc          = proc;
  slot->reads         = 0;
  slot->reads_ct      = 0;
  slot->reads_alloc   = 0;
  slot->writes        = 0;
  slot->writes_ct     = 0;
  slot->writes_alloc  = 0;
  slot->reads_trans       = 0;
  slot->reads_trans_ct    = 0;
  slot->reads_trans_alloc = 0;
  slot->writes_trans       = 0;
  slot->writes_trans_ct    = 0;
  slot->writes_trans_alloc = 0;
  return slot;
}

/* add var to a deduped set */
static void alias_var_add(variable_t **set, size_t *ct, size_t *alloc,
    variable_t var)
{
  size_t ii;

  for (ii = 0; ii < *ct; ii++) {
    if ((*set)[ii] == var) {
      return;
    }
  }
  if (*ct == *alloc) {
    size_t      n;
    variable_t *t;

    n = *alloc ? (2 * (*alloc)) : 16;
    t = REALLOC(*set, n * sizeof(*t));
    if (!t) {
      return;
    }
    *set   = t;
    *alloc = n;
  }
  (*set)[(*ct)++] = var;
}

/* union src into *dst; TRUE when *dst gained an element */
static boolean_t alias_set_union(variable_t **dst, size_t *dst_ct,
    size_t *dst_alloc, variable_t *src, size_t src_ct)
{
  boolean_t changed;
  size_t    ii;

  changed = BOOLEAN_FALSE;
  for (ii = 0; ii < src_ct; ii++) {
    size_t jj;

    for (jj = 0; jj < *dst_ct; jj++) {
      if ((*dst)[jj] == src[ii]) {
        break;
      }
    }
    if (jj == *dst_ct) {
      alias_var_add(dst, dst_ct, dst_alloc, src[ii]);
      changed = BOOLEAN_TRUE;
    }
  }
  return changed;
}

/* Phase 2: transitive read/write closure through the call graph, to a
 * fixpoint (sets only grow, so it converges; the round cap bounds a
 * pathological cycle). */
#define JAL_ALIAS_FIX_ROUNDS 64

static void alias_trans_close(void)
{
  unsigned round;
  boolean_t changed;
  size_t   ii;

  /* seed: trans(P) = direct(P) */
  for (ii = 0; ii < alias_tab_used; ii++) {
    pfile_alias_proc_t *slot;

    slot = &alias_tab[ii];
    (void) alias_set_union(&slot->reads_trans, &slot->reads_trans_ct,
        &slot->reads_trans_alloc, slot->reads, slot->reads_ct);
    (void) alias_set_union(&slot->writes_trans, &slot->writes_trans_ct,
        &slot->writes_trans_alloc, slot->writes, slot->writes_ct);
  }
  for (round = 0; round < JAL_ALIAS_FIX_ROUNDS; round++) {
    changed = BOOLEAN_FALSE;
    for (ii = 0; ii < alias_tab_used; ii++) {
      pfile_alias_proc_t *slot;
      size_t              ct;
      size_t              jj;

      slot = &alias_tab[ii];
      ct   = pfile_proc_calls_ct_get(slot->proc);
      for (jj = 0; jj < ct; jj++) {
        pfile_proc_t       *callee;
        pfile_alias_proc_t *cslot;

        callee = pfile_proc_calls_get(slot->proc, jj);
        cslot  = alias_proc_find(callee);
        if (!cslot) {
          continue;
        }
        if (alias_set_union(&slot->reads_trans, &slot->reads_trans_ct,
              &slot->reads_trans_alloc, cslot->reads_trans,
              cslot->reads_trans_ct)) {
          changed = BOOLEAN_TRUE;
        }
        if (alias_set_union(&slot->writes_trans, &slot->writes_trans_ct,
              &slot->writes_trans_alloc, cslot->writes_trans,
              cslot->writes_trans_ct)) {
          changed = BOOLEAN_TRUE;
        }
      }
    }
    if (!changed) {
      break;
    }
  }
}

/* record a value's variable as a read (write=0) or write (write!=0) */
static void alias_value_note(pfile_alias_proc_t *slot, value_t val,
    boolean_t write)
{
  variable_t var;

  if (!val || value_is_temp(val) || value_is_const(val)) {
    return;
  }
  var = value_variable_get(val);
  if (!var) {
    return;
  }
  if (write) {
    alias_var_add(&slot->writes, &slot->writes_ct, &slot->writes_alloc, var);
  } else {
    alias_var_add(&slot->reads, &slot->reads_ct, &slot->reads_alloc, var);
  }
}

#define JAL_ALIAS_PROC_STACK 128

/* mark a variable as address-escaped (deduped) */
static void alias_var_escaped_note(variable_t var)
{
  alias_var_add(&escaped_vars, &escaped_vars_ct, &escaped_vars_alloc, var);
}

void pfile_alias_summary_build(pfile_t *pf)
{
  pfile_proc_t *proc_stack[JAL_ALIAS_PROC_STACK];
  unsigned      depth;
  cmd_t         cmd;

  pfile_alias_state_reset();
  /* the root proc's body has no PROC_ENTER: top-level commands are at
   * depth 0, so start the stack on the root */
  proc_stack[0] = pfile_proc_root_get(pf);
  depth = 1;
  for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    cmd_type_t type;

    type = cmd_type_get(cmd);
    if (CMD_TYPE_PROC_ENTER == type) {
      if (depth < JAL_ALIAS_PROC_STACK) {
        proc_stack[depth++] = cmd_proc_get(cmd);
      }
    } else if (CMD_TYPE_PROC_LEAVE == type) {
      if (depth) {
        depth--;
      }
    } else if ((CMD_TYPE_OPERATOR == type) && depth) {
      pfile_alias_proc_t *slot;

      slot = alias_proc_get(proc_stack[depth - 1]);
      if (!slot) {
        return;
      }
      alias_value_note(slot, cmd_opdst_get(cmd), BOOLEAN_TRUE);
      alias_value_note(slot, cmd_opval1_get(cmd), BOOLEAN_FALSE);
      alias_value_note(slot, cmd_opval2_get(cmd), BOOLEAN_FALSE);
      /* a pointer bind (`p is x`) takes x's address */
      if ((OPERATOR_POINTER_ASSIGN == cmd_optype_get(cmd))
          && cmd_opval1_get(cmd)) {
        variable_t target;

        target = value_variable_get(cmd_opval1_get(cmd));
        if (target) {
          alias_var_escaped_note(target);
        }
      }
    } else if ((CMD_TYPE_BRANCH == type)
        && (CMD_BRANCHTYPE_CALL == cmd_brtype_get(cmd))) {
      /* an open-array/byref actual has its address passed to the callee */
      cmd_branch_pair_t *pairs;
      size_t             pct;
      size_t             pi;

      pairs = cmd_brpairs_get(cmd);
      pct   = cmd_brpairs_ct_get(cmd);
      for (pi = 0; pi < pct; pi++) {
        if (pairs[pi].actual) {
          alias_var_escaped_note(pairs[pi].actual);
        }
      }
    }
  }
  alias_trans_close();
}

variable_t *pfile_alias_proc_reads_get(pfile_proc_t *proc)
{
  pfile_alias_proc_t *slot;

  slot = alias_proc_find(proc);
  return (slot) ? slot->reads : 0;
}

size_t pfile_alias_proc_reads_ct(pfile_proc_t *proc)
{
  pfile_alias_proc_t *slot;

  slot = alias_proc_find(proc);
  return (slot) ? slot->reads_ct : 0;
}

variable_t *pfile_alias_proc_writes_get(pfile_proc_t *proc)
{
  pfile_alias_proc_t *slot;

  slot = alias_proc_find(proc);
  return (slot) ? slot->writes : 0;
}

size_t pfile_alias_proc_writes_ct(pfile_proc_t *proc)
{
  pfile_alias_proc_t *slot;

  slot = alias_proc_find(proc);
  return (slot) ? slot->writes_ct : 0;
}

variable_t *pfile_alias_proc_reads_trans_get(pfile_proc_t *proc)
{
  pfile_alias_proc_t *slot;

  slot = alias_proc_find(proc);
  return (slot) ? slot->reads_trans : 0;
}

size_t pfile_alias_proc_reads_trans_ct(pfile_proc_t *proc)
{
  pfile_alias_proc_t *slot;

  slot = alias_proc_find(proc);
  return (slot) ? slot->reads_trans_ct : 0;
}

variable_t *pfile_alias_proc_writes_trans_get(pfile_proc_t *proc)
{
  pfile_alias_proc_t *slot;

  slot = alias_proc_find(proc);
  return (slot) ? slot->writes_trans : 0;
}

size_t pfile_alias_proc_writes_trans_ct(pfile_proc_t *proc)
{
  pfile_alias_proc_t *slot;

  slot = alias_proc_find(proc);
  return (slot) ? slot->writes_trans_ct : 0;
}

boolean_t pfile_alias_var_escaped(variable_t var)
{
  size_t ii;

  for (ii = 0; ii < escaped_vars_ct; ii++) {
    if (escaped_vars[ii] == var) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* print one comma-separated variable name list */
static void alias_varlist_dump(FILE *out, variable_t *set, size_t ct)
{
  size_t ii;

  for (ii = 0; ii < ct; ii++) {
    const char *name;

    name = variable_name_get(set[ii]);
    fprintf(out, "%s%s", (0 == ii) ? "" : ",", name ? name : "?");
  }
}

void pfile_alias_summary_dump(pfile_t *pf, FILE *out)
{
  pfile_proc_t *proc;

  fprintf(out, "# alias summary (phase 2): per-procedure reads/writes "
      "(direct + transitive)\n");
  for (proc = pfile_proc_root_get(pf); proc; proc = pfile_proc_next(proc)) {
    const char *name;
    size_t      ct;
    size_t      ii;

    name = pfile_proc_tag_get(proc);
    if (!name) {
      name = "?";
    }
    fprintf(out, "proc %s calls[", name);
    ct = pfile_proc_calls_ct_get(proc);
    for (ii = 0; ii < ct; ii++) {
      pfile_proc_t *callee;
      const char   *cname;

      callee = pfile_proc_calls_get(proc, ii);
      cname  = (callee) ? pfile_proc_tag_get(callee) : "?";
      fprintf(out, "%s%s", (0 == ii) ? "" : ",", cname ? cname : "?");
    }
    fprintf(out, "] reads[");
    alias_varlist_dump(out, pfile_alias_proc_reads_get(proc),
        pfile_alias_proc_reads_ct(proc));
    fprintf(out, "] writes[");
    alias_varlist_dump(out, pfile_alias_proc_writes_get(proc),
        pfile_alias_proc_writes_ct(proc));
    fprintf(out, "] t_reads[");
    alias_varlist_dump(out, pfile_alias_proc_reads_trans_get(proc),
        pfile_alias_proc_reads_trans_ct(proc));
    fprintf(out, "] t_writes[");
    alias_varlist_dump(out, pfile_alias_proc_writes_trans_get(proc),
        pfile_alias_proc_writes_trans_ct(proc));
    fprintf(out, "]\n");
  }
  fprintf(out, "escaped[");
  alias_varlist_dump(out, escaped_vars, escaped_vars_ct);
  fprintf(out, "]\n");
}

/* ------------------------------------------------------------------
 * Phase 3 probe: flow-insensitive may-alias points-to (dump only).
 *
 * For every pointer variable the probe records the master variables the
 * pointer can designate:
 *
 *   p is x        -> { master(x) }
 *   p is q        -> q's targets (a pointer-to-pointer bind)
 *   p = &x        -> { master(x) }  (OPERATOR_REFERENCE)
 *   call(..., p)  -> the callee formal gets p's targets; a return/out slot
 *                    is the one direction the pair order cannot express, so
 *                    a pointer coming back from a callee stays unresolved
 *
 * A pointer with no recorded edge is unresolved, not empty: runtime binds
 * (`p is a[i]`), pointer returns, indirect calls and inline asm have no
 * static target, and the dump must not claim precision it does not have.
 *
 * The same walk counts the two shapes a dead-store / store-to-load
 * consumer would collect: a store through a pointer overwritten before any
 * read, and a load through a pointer with a store since.  It resets at
 * every label, branch, call, asm, task and procedure boundary, so the
 * count is a lower bound on headroom, never an upper one; volatile targets
 * are excluded because their stores are observable.
 * ------------------------------------------------------------------ */

typedef struct {
  variable_t  pvar;
  variable_t *tgts;
  size_t      ct;
  size_t      alloc;
} alias_pts_t;

typedef struct {
  variable_t       tgt;
  variable_const_t ofs;
  variable_sz_t    sz;
  boolean_t        ofs_known;
  boolean_t        is_store;
} alias_pts_mark_t;

/* the pointer's most recent `is` bind inside the current barrier-free
 * region: without it a re-bound pointer (`q is a; q = 1; q is b; q = 2`)
 * would look like two stores to one object and inflate the dead-store
 * count; the flow-insensitive set is the fallback */
typedef struct {
  variable_t pvar;
  variable_t tgt;
  boolean_t  valid;
} alias_pts_bind_t;

typedef struct {
  const char *proc;
  unsigned    line;
  variable_t  ptr;
  boolean_t   store;
} alias_pts_cand_t;

#define JAL_PTS_ROUNDS   32
#define JAL_PTS_CAND_MAX 40

static alias_pts_t      *pts_tab;
static size_t            pts_tab_used;
static size_t            pts_tab_alloc;
static alias_pts_mark_t *pts_marks;
static size_t            pts_marks_used;
static size_t            pts_marks_alloc;
static alias_pts_bind_t *pts_binds;
static size_t            pts_binds_used;
static size_t            pts_binds_alloc;
static alias_pts_cand_t  pts_cands[JAL_PTS_CAND_MAX];
static size_t            pts_cand_ct;
static size_t            pts_store_ct;
static size_t            pts_store_res_ct;
static size_t            pts_load_ct;
static size_t            pts_load_res_ct;
static size_t            pts_dead_ct;
static size_t            pts_fwd_ct;

static void alias_pts_state_reset(void)
{
  size_t ii;

  for (ii = 0; ii < pts_tab_used; ii++) {
    FREE(pts_tab[ii].tgts);
  }
  FREE(pts_tab);
  FREE(pts_marks);
  FREE(pts_binds);
  pts_tab          = 0;
  pts_tab_used     = 0;
  pts_tab_alloc    = 0;
  pts_marks        = 0;
  pts_marks_used   = 0;
  pts_marks_alloc  = 0;
  pts_binds        = 0;
  pts_binds_used   = 0;
  pts_binds_alloc  = 0;
  pts_cand_ct      = 0;
  pts_store_ct     = 0;
  pts_store_res_ct = 0;
  pts_load_ct      = 0;
  pts_load_res_ct  = 0;
  pts_dead_ct      = 0;
  pts_fwd_ct       = 0;
}

static alias_pts_t *alias_pts_find(variable_t pvar)
{
  size_t ii;

  for (ii = 0; ii < pts_tab_used; ii++) {
    if (pts_tab[ii].pvar == pvar) {
      return &pts_tab[ii];
    }
  }
  return 0;
}

static alias_pts_t *alias_pts_get(variable_t pvar)
{
  alias_pts_t *slot;

  slot = alias_pts_find(pvar);
  if (slot) {
    return slot;
  }
  if (pts_tab_used == pts_tab_alloc) {
    size_t       n;
    alias_pts_t *t;

    n = pts_tab_alloc ? (2 * pts_tab_alloc) : 16;
    t = REALLOC(pts_tab, n * sizeof(*t));
    if (!t) {
      return 0;
    }
    pts_tab       = t;
    pts_tab_alloc = n;
  }
  slot        = &pts_tab[pts_tab_used++];
  slot->pvar  = pvar;
  slot->tgts  = 0;
  slot->ct    = 0;
  slot->alloc = 0;
  return slot;
}

/* add one target; TRUE when it was new */
static boolean_t alias_pts_add(alias_pts_t *slot, variable_t tgt)
{
  size_t ii;

  for (ii = 0; ii < slot->ct; ii++) {
    if (slot->tgts[ii] == tgt) {
      return BOOLEAN_FALSE;
    }
  }
  if (slot->ct == slot->alloc) {
    size_t      n;
    variable_t *t;

    n = slot->alloc ? (2 * slot->alloc) : 4;
    t = REALLOC(slot->tgts, n * sizeof(*t));
    if (!t) {
      return BOOLEAN_FALSE;
    }
    slot->tgts  = t;
    slot->alloc = n;
  }
  slot->tgts[slot->ct++] = tgt;
  return BOOLEAN_TRUE;
}

/* the storage object a variable belongs to (alias groups / `at` overlays) */
static variable_t alias_pts_master(variable_t var)
{
  variable_t master;

  master = variable_master_get(var);
  return (master) ? master : var;
}

/* the variable a pointer value reads through/designates, if any */
static variable_t alias_pts_var_of(value_t val)
{
  if (!val) {
    return VARIABLE_NONE;
  }
  if (value_is_temp(val) || value_is_const(val)) {
    return VARIABLE_NONE;
  }
  return value_variable_get(val);
}

static boolean_t alias_pts_target_add(variable_t pvar, variable_t tgt)
{
  alias_pts_t *slot;

  if ((VARIABLE_NONE == pvar) || (VARIABLE_NONE == tgt)) {
    return BOOLEAN_FALSE;
  }
  slot = alias_pts_get(pvar);
  if (!slot) {
    return BOOLEAN_FALSE;
  }
  return alias_pts_add(slot, alias_pts_master(tgt));
}

static boolean_t alias_pts_union(variable_t pvar, variable_t src)
{
  alias_pts_t *dst;
  alias_pts_t *sslot;
  boolean_t    changed;
  size_t       ii;

  if ((VARIABLE_NONE == pvar) || (VARIABLE_NONE == src)) {
    return BOOLEAN_FALSE;
  }
  sslot = alias_pts_find(src);
  if (!sslot) {
    return BOOLEAN_FALSE;
  }
  dst = alias_pts_get(pvar);
  if (!dst) {
    return BOOLEAN_FALSE;
  }
  changed = BOOLEAN_FALSE;
  for (ii = 0; ii < sslot->ct; ii++) {
    if (alias_pts_add(dst, sslot->tgts[ii])) {
      changed = BOOLEAN_TRUE;
    }
  }
  return changed;
}

/* one sweep of the fact rules; TRUE when any set grew */
static boolean_t alias_pts_facts_once(pfile_t *pf)
{
  cmd_t     cmd;
  boolean_t changed;

  changed = BOOLEAN_FALSE;
  for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    cmd_type_t type;

    type = cmd_type_get(cmd);
    if (CMD_TYPE_OPERATOR == type) {
      operator_t op;
      value_t    dst;
      value_t    val1;
      variable_t pvar;
      variable_t tvar;

      op   = cmd_optype_get(cmd);
      dst  = cmd_opdst_get(cmd);
      val1 = cmd_opval1_get(cmd);
      if (OPERATOR_POINTER_ASSIGN == op) {
        pvar = alias_pts_var_of(dst);
        if (VARIABLE_NONE != pvar) {
          if (val1 && value_is_pointer(val1)) {
            tvar = alias_pts_var_of(val1);
            if (alias_pts_union(pvar, tvar)) {
              changed = BOOLEAN_TRUE;
            }
          } else {
            tvar = alias_pts_var_of(val1);
            if (alias_pts_target_add(pvar, tvar)) {
              changed = BOOLEAN_TRUE;
            }
          }
        }
      } else if (OPERATOR_REFERENCE == op) {
        pvar = alias_pts_var_of(dst);
        tvar = alias_pts_var_of(val1);
        if (alias_pts_target_add(pvar, tvar)) {
          changed = BOOLEAN_TRUE;
        }
      }
    } else if ((CMD_TYPE_BRANCH == type)
        && (CMD_BRANCHTYPE_CALL == cmd_brtype_get(cmd))) {
      cmd_branch_pair_t *pairs;
      size_t             ct;
      size_t             ii;

      pairs = cmd_brpairs_get(cmd);
      ct    = cmd_brpairs_ct_get(cmd);
      for (ii = 0; ii < ct; ii++) {
        variable_t formal;
        variable_t actual;

        formal = pairs[ii].formal;
        actual = pairs[ii].actual;
        if ((VARIABLE_NONE == formal) || (VARIABLE_NONE == actual)) {
          continue;
        }
        if (VARIABLE_DEF_TYPE_POINTER == variable_type_get(actual)) {
          if (alias_pts_union(formal, actual)) {
            changed = BOOLEAN_TRUE;
          }
        } else if (alias_pts_target_add(formal, actual)) {
          changed = BOOLEAN_TRUE;
        }
      }
    }
  }
  return changed;
}

static void alias_pts_marks_clear(void)
{
  pts_marks_used = 0;
  pts_binds_used = 0;
}

/* byte ranges [ofs, ofs+sz) overlap; an unknown offset or size overlaps */
static boolean_t alias_pts_overlap(variable_const_t a_ofs, boolean_t a_known,
    variable_sz_t a_sz, variable_const_t b_ofs, boolean_t b_known,
    variable_sz_t b_sz)
{
  if (!a_known || !b_known || (0 == a_sz) || (0 == b_sz)) {
    return BOOLEAN_TRUE;
  }
  return (a_ofs < (b_ofs + b_sz)) && (b_ofs < (a_ofs + a_sz));
}

/* the newest mark for tgt that overlaps the access; TRUE when it is a
 * store (a read in between means the earlier store was not dead) */
static boolean_t alias_pts_marks_last(variable_t tgt, variable_const_t ofs,
    boolean_t ofs_known, variable_sz_t sz, boolean_t *found)
{
  size_t ii;

  *found = BOOLEAN_FALSE;
  ii = pts_marks_used;
  while (ii) {
    ii--;
    if (pts_marks[ii].tgt != tgt) {
      continue;
    }
    if (!alias_pts_overlap(ofs, ofs_known, sz, pts_marks[ii].ofs,
          pts_marks[ii].ofs_known, pts_marks[ii].sz)) {
      continue;
    }
    *found = BOOLEAN_TRUE;
    return pts_marks[ii].is_store;
  }
  return BOOLEAN_FALSE;
}

static void alias_pts_mark_add(variable_t tgt, variable_const_t ofs,
    boolean_t ofs_known, variable_sz_t sz, boolean_t is_store)
{
  if (pts_marks_used == pts_marks_alloc) {
    size_t            n;
    alias_pts_mark_t *t;

    n = pts_marks_alloc ? (2 * pts_marks_alloc) : 16;
    t = REALLOC(pts_marks, n * sizeof(*t));
    if (!t) {
      return;
    }
    pts_marks       = t;
    pts_marks_alloc = n;
  }
  pts_marks[pts_marks_used].tgt       = tgt;
  pts_marks[pts_marks_used].ofs       = ofs;
  pts_marks[pts_marks_used].sz        = sz;
  pts_marks[pts_marks_used].ofs_known = ofs_known;
  pts_marks[pts_marks_used].is_store  = is_store;
  pts_marks_used++;
}

static void alias_pts_mark_slot(const alias_pts_t *slot, variable_const_t ofs,
    boolean_t ofs_known, variable_sz_t sz, boolean_t is_store)
{
  size_t ii;

  for (ii = 0; ii < slot->ct; ii++) {
    alias_pts_mark_add(slot->tgts[ii], ofs, ofs_known, sz, is_store);
  }
}

/* TRUE when some non-volatile target has an overlapping store as its
 * newest access */
static boolean_t alias_pts_prior_store(const alias_pts_t *slot,
    variable_const_t ofs, boolean_t ofs_known, variable_sz_t sz)
{
  size_t ii;

  for (ii = 0; ii < slot->ct; ii++) {
    boolean_t found;
    boolean_t is_store;

    if (variable_is_volatile(slot->tgts[ii])) {
      continue;
    }
    is_store = alias_pts_marks_last(slot->tgts[ii], ofs, ofs_known, sz,
        &found);
    if (found && is_store) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

static alias_pts_bind_t *alias_pts_bind_slot(variable_t pvar)
{
  size_t ii;

  for (ii = 0; ii < pts_binds_used; ii++) {
    if (pts_binds[ii].pvar == pvar) {
      return &pts_binds[ii];
    }
  }
  if (pts_binds_used == pts_binds_alloc) {
    size_t            n;
    alias_pts_bind_t *t;

    n = pts_binds_alloc ? (2 * pts_binds_alloc) : 16;
    t = REALLOC(pts_binds, n * sizeof(*t));
    if (!t) {
      return 0;
    }
    pts_binds       = t;
    pts_binds_alloc = n;
  }
  pts_binds[pts_binds_used].pvar  = pvar;
  pts_binds[pts_binds_used].tgt   = VARIABLE_NONE;
  pts_binds[pts_binds_used].valid = BOOLEAN_FALSE;
  return &pts_binds[pts_binds_used++];
}

/* the local bind target of pvar, if the current region has a usable one */
static boolean_t alias_pts_bind_get(variable_t pvar, variable_t *tgt)
{
  size_t ii;

  for (ii = 0; ii < pts_binds_used; ii++) {
    if (pts_binds[ii].pvar != pvar) {
      continue;
    }
    if (pts_binds[ii].valid) {
      *tgt = pts_binds[ii].tgt;
      return BOOLEAN_TRUE;
    }
    return BOOLEAN_FALSE;   /* aggregate: fall back to the points-to set */
  }
  return BOOLEAN_FALSE;
}

/* record `p is x` (or `p is q`) in the current region */
static void alias_pts_bind_note(value_t dst, value_t val1)
{
  alias_pts_bind_t *slot;
  variable_t        pvar;
  variable_t        tgt;

  pvar = alias_pts_var_of(dst);
  if (VARIABLE_NONE == pvar) {
    return;
  }
  slot = alias_pts_bind_slot(pvar);
  if (!slot) {
    return;
  }
  if (val1 && value_is_pointer(val1)) {
    slot->valid = BOOLEAN_FALSE;   /* p is q: use q's points-to set */
    return;
  }
  tgt = alias_pts_var_of(val1);
  if (VARIABLE_NONE == tgt) {
    slot->valid = BOOLEAN_FALSE;
    return;
  }
  slot->tgt   = alias_pts_master(tgt);
  slot->valid = BOOLEAN_TRUE;
}

/* print a variable as the p-code dump spells it: __name_n for a generated
 * instance, name for a user variable (two formals both called q exist) */
static void alias_pts_name_dump(FILE *out, variable_t var)
{
  const char *name;
  unsigned    n;

  name = variable_name_get(var);
  if (!name) {
    fprintf(out, "?");
    return;
  }
  n = variable_tag_n_get(var);
  if (n) {
    fprintf(out, "__%s_%u", name, n);
  } else {
    fprintf(out, "%s", name);
  }
}

static void alias_pts_cand_note(pfile_proc_t *proc, cmd_t cmd,
    variable_t pvar, boolean_t store)
{
  const char *proc_name;

  if (pts_cand_ct >= JAL_PTS_CAND_MAX) {
    return;
  }
  proc_name = (proc) ? pfile_proc_tag_get(proc) : 0;
  pts_cands[pts_cand_ct].proc  = proc_name ? proc_name : "(root)";
  pts_cands[pts_cand_ct].line  = cmd_line_get(cmd);
  pts_cands[pts_cand_ct].ptr   = pvar;
  pts_cands[pts_cand_ct].store = store;
  pts_cand_ct++;
}

/* a store THROUGH a pointer: either the pointer-typed destination of
 * `p = value` (not dereferenced at this level) or an indirect destination
 * whose pre-dereference kind was a pointer (`var byte v at p`). */
static boolean_t alias_pts_pointer_store(value_t dst)
{
  if (!dst) {
    return BOOLEAN_FALSE;
  }
  if (value_is_pointer(dst)) {
    return !value_flag_test(dst, VALUE_FLAG_INDIRECT);
  }
  return value_flag_test(dst, VALUE_FLAG_INDIRECT)
    && value_flag_test(dst, VALUE_FLAG_POINTER);
}

/* a read THROUGH a pointer: dereferenced pointer-typed operand */
static boolean_t alias_pts_pointer_load(value_t val)
{
  return val
    && value_flag_test(val, VALUE_FLAG_INDIRECT)
    && value_flag_test(val, VALUE_FLAG_POINTER);
}

/* the constant byte offset of an access: baseofs + baseofs2 (the latter
 * carries a subscript on an array-of-pointers element); FALSE when either
 * is dynamic */
static boolean_t alias_pts_offset_get(value_t val, variable_const_t *ofs)
{
  variable_const_t o1;
  value_t          b2;

  *ofs = 0;
  if (!value_baseofs_const_get(val, &o1)) {
    return BOOLEAN_FALSE;
  }
  *ofs = o1;
  b2   = value_baseofs2_get(val);
  if (b2) {
    variable_const_t o2;

    if (!value_is_const(b2)) {
      return BOOLEAN_FALSE;
    }
    o2   = value_const_get(b2);
    *ofs = o1 + o2;
  }
  return BOOLEAN_TRUE;
}

/* the byte offset and size of the object an access touches */
static void alias_pts_access_facts(value_t val, boolean_t direct,
    variable_const_t *ofs, boolean_t *ofs_known, variable_sz_t *sz)
{
  *ofs       = 0;
  *ofs_known = BOOLEAN_TRUE;
  *sz        = 0;
  if (direct) {
    variable_def_t        def;
    variable_def_member_t mbr;

    /* `p = value` stores one pointee element at the pointee base */
    def = value_def_get(val);
    if (def) {
      mbr = variable_def_member_get(def);
      if (mbr) {
        variable_def_t pdef;

        pdef = variable_def_member_def_get(mbr);
        if (pdef) {
          *sz = variable_def_sz_get(pdef);
        }
      }
    }
    return;
  }
  *ofs_known = alias_pts_offset_get(val, ofs);
  *sz        = value_sz_get(val);
}

static void alias_pts_scan_store(pfile_proc_t *proc, cmd_t cmd, value_t dst)
{
  variable_t       pvar;
  variable_t       ltgt;
  variable_const_t ofs;
  variable_sz_t    sz;
  boolean_t        ofs_known;
  boolean_t        have_bind;
  boolean_t        cand;
  alias_pts_t     *slot;

  pvar = alias_pts_var_of(dst);
  if (VARIABLE_NONE == pvar) {
    return;
  }
  pts_store_ct++;
  alias_pts_access_facts(dst, value_is_pointer(dst), &ofs, &ofs_known, &sz);
  have_bind = alias_pts_bind_get(pvar, &ltgt);
  if (have_bind) {
    pts_store_res_ct++;
    cand = BOOLEAN_FALSE;
    if (!variable_is_volatile(ltgt)) {
      boolean_t found;
      boolean_t is_store;

      is_store = alias_pts_marks_last(ltgt, ofs, ofs_known, sz, &found);
      if (found && is_store) {
        cand = BOOLEAN_TRUE;
      }
    }
    if (cand) {
      pts_dead_ct++;
      alias_pts_cand_note(proc, cmd, pvar, BOOLEAN_TRUE);
    }
    alias_pts_mark_add(ltgt, ofs, ofs_known, sz, BOOLEAN_TRUE);
    return;
  }
  slot = alias_pts_find(pvar);
  if (!slot || !slot->ct) {
    /* an unknown target may have written anything */
    alias_pts_marks_clear();
    return;
  }
  pts_store_res_ct++;
  if (alias_pts_prior_store(slot, ofs, ofs_known, sz)) {
    pts_dead_ct++;
    alias_pts_cand_note(proc, cmd, pvar, BOOLEAN_TRUE);
  }
  alias_pts_mark_slot(slot, ofs, ofs_known, sz, BOOLEAN_TRUE);
}

static void alias_pts_scan_load(pfile_proc_t *proc, cmd_t cmd, value_t val)
{
  variable_t       pvar;
  variable_t       ltgt;
  variable_const_t ofs;
  variable_sz_t    sz;
  boolean_t        ofs_known;
  boolean_t        have_bind;
  alias_pts_t     *slot;

  if (!alias_pts_pointer_load(val)) {
    return;
  }
  pvar = alias_pts_var_of(val);
  if (VARIABLE_NONE == pvar) {
    return;
  }
  pts_load_ct++;
  alias_pts_access_facts(val, BOOLEAN_FALSE, &ofs, &ofs_known, &sz);
  have_bind = alias_pts_bind_get(pvar, &ltgt);
  if (have_bind) {
    boolean_t found;
    boolean_t is_store;

    pts_load_res_ct++;
    is_store = alias_pts_marks_last(ltgt, ofs, ofs_known, sz, &found);
    if (found && is_store && !variable_is_volatile(ltgt)) {
      pts_fwd_ct++;
      alias_pts_cand_note(proc, cmd, pvar, BOOLEAN_FALSE);
    }
    alias_pts_mark_add(ltgt, ofs, ofs_known, sz, BOOLEAN_FALSE);
    return;
  }
  slot = alias_pts_find(pvar);
  if (!slot || !slot->ct) {
    return;   /* an unknown read changes no storage */
  }
  pts_load_res_ct++;
  if (alias_pts_prior_store(slot, ofs, ofs_known, sz)) {
    pts_fwd_ct++;
    alias_pts_cand_note(proc, cmd, pvar, BOOLEAN_FALSE);
  }
  alias_pts_mark_slot(slot, ofs, ofs_known, sz, BOOLEAN_FALSE);
}

static void alias_pts_scan_operator(pfile_proc_t *proc, cmd_t cmd)
{
  operator_t op;
  value_t    dst;
  value_t    val1;
  value_t    val2;

  op = cmd_optype_get(cmd);
  if (OPERATOR_POINTER_ASSIGN == op) {
    alias_pts_bind_note(cmd_opdst_get(cmd), cmd_opval1_get(cmd));
    return;
  }
  dst  = cmd_opdst_get(cmd);
  val1 = cmd_opval1_get(cmd);
  val2 = cmd_opval2_get(cmd);
  if (alias_pts_pointer_store(dst)) {
    alias_pts_scan_store(proc, cmd, dst);
    return;
  }
  alias_pts_scan_load(proc, cmd, val1);
  alias_pts_scan_load(proc, cmd, val2);
}

static void alias_pts_scan(pfile_t *pf)
{
  pfile_proc_t *proc_stack[JAL_ALIAS_PROC_STACK];
  unsigned      depth;
  cmd_t         cmd;

  proc_stack[0] = pfile_proc_root_get(pf);
  depth = 1;
  alias_pts_marks_clear();
  for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    cmd_type_t type;

    type = cmd_type_get(cmd);
    switch (type) {
    case CMD_TYPE_PROC_ENTER:
      if (depth < JAL_ALIAS_PROC_STACK) {
        proc_stack[depth++] = cmd_proc_get(cmd);
      }
      alias_pts_marks_clear();
      break;
    case CMD_TYPE_PROC_LEAVE:
      if (depth) {
        depth--;
      }
      alias_pts_marks_clear();
      break;
    case CMD_TYPE_OPERATOR:
      alias_pts_scan_operator(proc_stack[depth ? (depth - 1) : 0], cmd);
      break;
    case CMD_TYPE_NOP:
    case CMD_TYPE_STATEMENT_END:
    case CMD_TYPE_BLOCK_START:
    case CMD_TYPE_BLOCK_END:
    case CMD_TYPE_COMMENT:
      break;
    default:
      alias_pts_marks_clear();
      break;
    }
  }
}

void pfile_alias_points_to_build(pfile_t *pf)
{
  unsigned round;

  alias_pts_state_reset();
  if (!pf) {
    return;
  }
  for (round = 0; round < JAL_PTS_ROUNDS; round++) {
    if (!alias_pts_facts_once(pf)) {
      break;
    }
  }
  alias_pts_scan(pf);
}

static int alias_pts_id_cmp(const void *a, const void *b)
{
  const alias_pts_t *pa;
  const alias_pts_t *pb;
  unsigned           ia;
  unsigned           ib;

  pa = (const alias_pts_t *) a;
  pb = (const alias_pts_t *) b;
  ia = variable_id_get(pa->pvar);
  ib = variable_id_get(pb->pvar);
  if (ia < ib) {
    return -1;
  }
  if (ia > ib) {
    return 1;
  }
  return 0;
}

void pfile_alias_points_to_dump(pfile_t *pf, FILE *out)
{
  size_t ii;
  size_t resolved;
  size_t unresolved;

  UNUSED(pf);
  resolved   = 0;
  unresolved = 0;
  if (pts_tab_used > 1) {
    qsort(pts_tab, pts_tab_used, sizeof(*pts_tab), alias_pts_id_cmp);
  }
  for (ii = 0; ii < pts_tab_used; ii++) {
    if (pts_tab[ii].ct) {
      resolved++;
    } else {
      unresolved++;
    }
  }
  fprintf(out, "# points-to probe: %u pointer(s), %u resolved, %u unresolved\n",
      (unsigned) pts_tab_used, (unsigned) resolved, (unsigned) unresolved);
  for (ii = 0; ii < pts_tab_used; ii++) {
    fprintf(out, "[pts] ");
    alias_pts_name_dump(out, pts_tab[ii].pvar);
    fprintf(out, " -> ");
    if (pts_tab[ii].ct) {
      alias_varlist_dump(out, pts_tab[ii].tgts, pts_tab[ii].ct);
    } else {
      fprintf(out, "?");
    }
    fprintf(out, "\n");
  }
  fprintf(out, "# deref sites: %u store(s) (%u resolved, %u unresolved), "
      "%u load(s) (%u resolved, %u unresolved)\n",
      (unsigned) pts_store_ct, (unsigned) pts_store_res_ct,
      (unsigned) (pts_store_ct - pts_store_res_ct),
      (unsigned) pts_load_ct, (unsigned) pts_load_res_ct,
      (unsigned) (pts_load_ct - pts_load_res_ct));
  fprintf(out, "# candidates: %u dead store(s), %u load(s) after store "
      "(volatile targets excluded; scan resets at labels/branches/calls/"
      "asm/tasks; call pairs propagate into the callee formal only)\n",
      (unsigned) pts_dead_ct, (unsigned) pts_fwd_ct);
  fprintf(out, "# note: facts come from `is` binds, address-of and the CALL "
      "actual/formal pairs, which the classic PIC codegen attaches; other "
      "back ends leave pointer formals unresolved\n");
  for (ii = 0; ii < pts_cand_ct; ii++) {
    fprintf(out, "[cand] %s %s:%u ",
        pts_cands[ii].store ? "dead-store" : "load-after-store",
        pts_cands[ii].proc, pts_cands[ii].line);
    alias_pts_name_dump(out, pts_cands[ii].ptr);
    fprintf(out, "\n");
  }
}

/* ------------------------------------------------------------------
 * Phase 0 devirt probe: singleton function-value call sites, count only.
 *
 * The facts come from the CALL parameters, not the U3 pairs: for a direct
 * call, parameter i maps to the callee's formal i (index 0 is the return
 * slot), so every call site contributes its actual even when the pair
 * capture skipped the callee (INDIRECT/FRAME/REENTRANT/TASK).
 *
 * Per indirect call the probe prints one verdict:
 *   devirt       the target variable's set is exactly one procedure and
 *                the parameter count matches;
 *   skip:multi   two or more procedures;
 *   skip:unknown empty or TOP (pointer-to-function, array slot, an actual
 *                that is not a function value);
 *   skip:sig     the parameter counts differ.
 * Nothing is rewritten; with JALV2_ALIAS_DUMP off this code never runs.
 * ------------------------------------------------------------------ */

typedef enum {
  ALIAS_DEV_OK,
  ALIAS_DEV_MULTI,
  ALIAS_DEV_UNKNOWN,
  ALIAS_DEV_SIG,
  ALIAS_DEV_UNDEF
} alias_dev_kind_t;

/* one possible target: the procedure and the function-value variable that
 * carries it (the value the rewrite installs at a devirtualized call) */
typedef struct {
  pfile_proc_t *proc;
  variable_t    car;
} alias_fn_ent_t;

typedef struct {
  variable_t      var;
  alias_fn_ent_t *ents;
  size_t          ct;
  size_t          alloc;
  boolean_t       top;
} alias_fn_t;

typedef struct {
  const char      *proc;
  unsigned         line;
  variable_t       var;
  pfile_proc_t    *target;
  alias_dev_kind_t kind;
  boolean_t        rewritten;
} alias_dev_site_t;

#define JAL_DEV_SITE_MAX 60

static alias_fn_t      *fn_tab;
static size_t           fn_tab_used;
static size_t           fn_tab_alloc;
static alias_dev_site_t dev_sites[JAL_DEV_SITE_MAX];
static pfile_proc_t    **dev_seen;
static size_t            dev_seen_ct;
static size_t            dev_seen_alloc;
/* Phase 2b estimate: (owner, formal) pairs whose formal is only used as a
 * devirtualized call target, and the call sites that would drop it */
static pfile_proc_t    **dev_drop_owner;
static variable_t       *dev_drop_formal;
static size_t            dev_drop_ct;
static size_t            dev_drop_alloc;
static size_t            dev_drop_sites;
static size_t            dev_drop_words;
static size_t            dev_drop_passon;
static size_t            dev_drop_other;
static size_t           dev_site_ct;
static size_t           dev_ok_ct;
static size_t           dev_multi_ct;
static size_t           dev_unknown_ct;
static size_t           dev_sig_ct;
static size_t           dev_undef_ct;
static size_t           dev_rewrite_ct;
static size_t           dev_nocar_ct;
static boolean_t        devirt_checked;
static boolean_t        devirt_on;
static boolean_t        droparg_checked;
static boolean_t        droparg_on;

static void alias_fn_state_reset(void)
{
  size_t ii;

  for (ii = 0; ii < fn_tab_used; ii++) {
    FREE(fn_tab[ii].ents);
  }
  FREE(fn_tab);
  FREE(dev_seen);
  FREE(dev_drop_owner);
  FREE(dev_drop_formal);
  dev_drop_owner      = 0;
  dev_drop_formal     = 0;
  dev_drop_ct         = 0;
  dev_drop_alloc      = 0;
  dev_drop_sites      = 0;
  dev_drop_words      = 0;
  dev_drop_passon     = 0;
  dev_drop_other      = 0;
  dev_seen            = 0;
  dev_seen_ct         = 0;
  dev_seen_alloc      = 0;
  fn_tab              = 0;
  fn_tab_used         = 0;
  fn_tab_alloc        = 0;
  dev_site_ct         = 0;
  dev_ok_ct           = 0;
  dev_multi_ct        = 0;
  dev_unknown_ct      = 0;
  dev_sig_ct          = 0;
  dev_undef_ct        = 0;
  dev_rewrite_ct      = 0;
  dev_nocar_ct        = 0;
  devirt_checked      = BOOLEAN_FALSE;
  devirt_on           = BOOLEAN_FALSE;
  droparg_checked     = BOOLEAN_FALSE;
  droparg_on          = BOOLEAN_FALSE;
}

static alias_fn_t *alias_fn_find(variable_t var)
{
  size_t ii;

  for (ii = 0; ii < fn_tab_used; ii++) {
    if (fn_tab[ii].var == var) {
      return &fn_tab[ii];
    }
  }
  return 0;
}

static alias_fn_t *alias_fn_get(variable_t var)
{
  alias_fn_t *slot;

  slot = alias_fn_find(var);
  if (slot) {
    return slot;
  }
  if (fn_tab_used == fn_tab_alloc) {
    size_t       n;
    alias_fn_t  *t;

    n = fn_tab_alloc ? (2 * fn_tab_alloc) : 16;
    t = REALLOC(fn_tab, n * sizeof(*t));
    if (!t) {
      return 0;
    }
    fn_tab       = t;
    fn_tab_alloc = n;
  }
  slot        = &fn_tab[fn_tab_used++];
  slot->var   = var;
  slot->ents  = 0;
  slot->ct    = 0;
  slot->alloc = 0;
  slot->top   = BOOLEAN_FALSE;
  return slot;
}

static boolean_t alias_fn_proc_add(alias_fn_t *slot, pfile_proc_t *proc,
    variable_t car)
{
  size_t ii;

  if (!slot || !proc) {
    return BOOLEAN_FALSE;
  }
  for (ii = 0; ii < slot->ct; ii++) {
    if (slot->ents[ii].proc == proc) {
      if ((VARIABLE_NONE == slot->ents[ii].car)
          && (VARIABLE_NONE != car)) {
        slot->ents[ii].car = car;
      }
      return BOOLEAN_FALSE;
    }
  }
  if (slot->ct == slot->alloc) {
    size_t          n;
    alias_fn_ent_t *t;

    n = slot->alloc ? (2 * slot->alloc) : 4;
    t = REALLOC(slot->ents, n * sizeof(*t));
    if (!t) {
      return BOOLEAN_FALSE;
    }
    slot->ents  = t;
    slot->alloc = n;
  }
  slot->ents[slot->ct].proc = proc;
  slot->ents[slot->ct].car  = car;
  slot->ct++;
  return BOOLEAN_TRUE;
}

static boolean_t alias_fn_mark_top(alias_fn_t *slot)
{
  if (!slot || slot->top) {
    return BOOLEAN_FALSE;
  }
  slot->top = BOOLEAN_TRUE;
  return BOOLEAN_TRUE;
}

static boolean_t alias_fn_var_union(variable_t dst, variable_t src)
{
  alias_fn_t *d;
  alias_fn_t *s;
  boolean_t   changed;
  size_t      ii;

  if ((VARIABLE_NONE == dst) || (VARIABLE_NONE == src)) {
    return BOOLEAN_FALSE;
  }
  s = alias_fn_find(src);
  if (!s) {
    return BOOLEAN_FALSE;
  }
  d = alias_fn_get(dst);
  if (!d) {
    return BOOLEAN_FALSE;
  }
  /* alias_fn_get may have grown fn_tab and moved the array: re-find the
   * source slot before reading its entries (ASan: heap-use-after-free). */
  s = alias_fn_find(src);
  if (!s) {
    return BOOLEAN_FALSE;
  }
  changed = BOOLEAN_FALSE;
  for (ii = 0; ii < s->ct; ii++) {
    if (alias_fn_proc_add(d, s->ents[ii].proc, s->ents[ii].car)) {
      changed = BOOLEAN_TRUE;
    }
  }
  if (s->top && alias_fn_mark_top(d)) {
    changed = BOOLEAN_TRUE;
  }
  return changed;
}

/* TRUE for a function-value variable: a FUNCTION, or a POINTER whose
 * pointee is a FUNCTION (the shape a function-valued formal has) */
static boolean_t alias_fn_is_fn_var(variable_t var)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        mdef;

  if (VARIABLE_NONE == var) {
    return BOOLEAN_FALSE;
  }
  if (VARIABLE_DEF_TYPE_FUNCTION == variable_type_get(var)) {
    return BOOLEAN_TRUE;
  }
  if (VARIABLE_DEF_TYPE_POINTER != variable_type_get(var)) {
    return BOOLEAN_FALSE;
  }
  def = variable_def_get(var);
  if (!def) {
    return BOOLEAN_FALSE;
  }
  mbr = variable_def_member_get(def);
  if (!mbr) {
    return BOOLEAN_FALSE;
  }
  mdef = variable_def_member_def_get(mbr);
  return (mdef && (VARIABLE_DEF_TYPE_FUNCTION == variable_def_type_get(mdef)))
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* one sweep of the formal<-actual rules; TRUE when any set grew */
static boolean_t alias_fn_facts_once(pfile_t *pf)
{
  cmd_t     cmd;
  boolean_t changed;

  changed = BOOLEAN_FALSE;
  for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    pfile_proc_t *callee;
    size_t        ct;
    size_t        formal_ct;
    size_t        ii;

    if ((CMD_TYPE_OPERATOR == cmd_type_get(cmd))
        && (OPERATOR_POINTER_ASSIGN == cmd_optype_get(cmd))) {
      value_t    dst;
      value_t    val1;
      variable_t dvar;

      dst  = cmd_opdst_get(cmd);
      val1 = cmd_opval1_get(cmd);
      dvar = (dst) ? value_variable_get(dst) : VARIABLE_NONE;
      if (VARIABLE_NONE != dvar) {
        pfile_proc_t *proc;

        proc = (val1) ? value_proc_get(val1) : 0;
        if (proc) {
          if (alias_fn_proc_add(alias_fn_get(dvar), proc,
                value_variable_get(val1))) {
            changed = BOOLEAN_TRUE;
          }
        } else {
          variable_t svar;

          svar = (val1) ? value_variable_get(val1) : VARIABLE_NONE;
          if (alias_fn_is_fn_var(svar)) {
            if (alias_fn_var_union(dvar, svar)) {
              changed = BOOLEAN_TRUE;
            }
          } else if (alias_fn_mark_top(alias_fn_get(dvar))) {
            changed = BOOLEAN_TRUE;
          }
        }
      }
      continue;
    }
    if ((CMD_TYPE_BRANCH != cmd_type_get(cmd))
        || (CMD_BRANCHTYPE_CALL != cmd_brtype_get(cmd))) {
      continue;
    }
    callee = value_proc_get(cmd_brproc_get(cmd));
    if (!callee) {
      continue;   /* indirect call: no formal mapping */
    }
    ct        = cmd_brproc_param_ct_get(cmd);
    formal_ct = pfile_proc_param_ct_get(callee);
    if (formal_ct < ct) {
      ct = formal_ct;
    }
    for (ii = 1; ii < ct; ii++) {
      value_t       fval;
      value_t       aval;
      variable_t    fvar;
      pfile_proc_t *proc;

      fval = pfile_proc_param_get(callee, ii);
      fvar = (fval) ? value_variable_get(fval) : VARIABLE_NONE;
      if (VARIABLE_NONE == fvar) {
        continue;
      }
      aval = cmd_brproc_param_get(cmd, ii);
      if (!aval) {
        if (alias_fn_mark_top(alias_fn_get(fvar))) {
          changed = BOOLEAN_TRUE;
        }
        continue;
      }
      proc = value_proc_get(aval);
      if (proc) {
        if (alias_fn_proc_add(alias_fn_get(fvar), proc,
              value_variable_get(aval))) {
          changed = BOOLEAN_TRUE;
        }
        continue;
      }
      {
        variable_t avar;

        avar = value_variable_get(aval);
        if (alias_fn_is_fn_var(avar)) {
          if (alias_fn_var_union(fvar, avar)) {
            changed = BOOLEAN_TRUE;
          }
        } else {
          if (alias_fn_mark_top(alias_fn_get(fvar))) {
            changed = BOOLEAN_TRUE;
          }
        }
      }
    }
  }
  return changed;
}

static boolean_t alias_devirt_sig_ok(pfile_proc_t *target, cmd_t cmd)
{
  size_t want;

  if (!target) {
    return BOOLEAN_FALSE;
  }
  want = cmd_brproc_param_ct_get(cmd);
  if (0 == want) {
    return BOOLEAN_TRUE;   /* no recorded parameter list: let the call stand */
  }
  return (pfile_proc_param_ct_get(target) == want)
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

static void alias_devirt_site_note(pfile_proc_t *proc, cmd_t cmd,
    variable_t var, pfile_proc_t *target, alias_dev_kind_t kind,
    boolean_t rewritten)
{
  alias_dev_site_t *site;
  const char       *proc_name;

  if (dev_site_ct >= JAL_DEV_SITE_MAX) {
    return;
  }
  site       = &dev_sites[dev_site_ct++];
  proc_name  = (proc) ? pfile_proc_tag_get(proc) : 0;
  site->proc = proc_name ? proc_name : "(root)";
  site->line = cmd_line_get(cmd);
  site->var  = var;
  site->target   = target;
  site->kind     = kind;
  site->rewritten = rewritten;
  switch (kind) {
  case ALIAS_DEV_OK:      dev_ok_ct++; break;
  case ALIAS_DEV_MULTI:   dev_multi_ct++; break;
  case ALIAS_DEV_UNKNOWN: dev_unknown_ct++; break;
  case ALIAS_DEV_SIG:     dev_sig_ct++; break;
  case ALIAS_DEV_UNDEF:   dev_undef_ct++; break;
  }
}

/* replace the CALL's target value with the carrier of the singleton
 * procedure; cmd_brproc_set maintains the value use count and the callee
 * label's usage, and releases the old target */
static boolean_t alias_devirt_rewrite(cmd_t cmd, pfile_proc_t *target,
    variable_t car)
{
  value_t val;

  if ((VARIABLE_NONE == car) || (variable_proc_get(car) != target)) {
    return BOOLEAN_FALSE;
  }
  val = value_alloc(car);
  if (!val) {
    return BOOLEAN_FALSE;
  }
  cmd_brproc_set(cmd, val);
  value_release(val);
  return BOOLEAN_TRUE;
}

/* a proc with a PROC_ENTER in the program has a parsed body */
static boolean_t alias_devirt_proc_seen(pfile_proc_t *proc)
{
  size_t ii;

  for (ii = 0; ii < dev_seen_ct; ii++) {
    if (dev_seen[ii] == proc) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

static void alias_devirt_proc_note(pfile_proc_t *proc)
{
  if (!proc || alias_devirt_proc_seen(proc)) {
    return;
  }
  if (dev_seen_ct == dev_seen_alloc) {
    size_t         n;
    pfile_proc_t **t;

    n = dev_seen_alloc ? (2 * dev_seen_alloc) : 32;
    t = REALLOC(dev_seen, n * sizeof(*t));
    if (!t) {
      return;
    }
    dev_seen       = t;
    dev_seen_alloc = n;
  }
  dev_seen[dev_seen_ct++] = proc;
}

/* The parse-time LABEL_FLAG_DEFINED bookkeeping is missing on some
 * synthesized accessor procedures (the pseudo-variable getters), though
 * their bodies are parsed and enter through PROC_ENTER.  Mark such a label
 * defined so the codegen check (pfile.c "declared but not defined") sees
 * the truth; a forward declaration has no PROC_ENTER and is refused. */
static boolean_t alias_devirt_label_defined(pfile_proc_t *target)
{
  label_t lbl;

  if (!target) {
    return BOOLEAN_FALSE;
  }
  lbl = pfile_proc_label_get(target);
  if (!lbl) {
    return BOOLEAN_FALSE;
  }
  if (label_flag_test(lbl, LABEL_FLAG_DEFINED)) {
    return BOOLEAN_TRUE;
  }
  if (alias_devirt_proc_seen(target)) {
    label_flag_set(lbl, LABEL_FLAG_DEFINED);
    return BOOLEAN_TRUE;
  }
  return BOOLEAN_FALSE;
}

boolean_t pfile_alias_devirt_enabled(void)
{
  if (!devirt_checked) {
    devirt_checked = BOOLEAN_TRUE;
    devirt_on      = alias_env_on_default("JALV2_ALIAS_DEVIRT",
        BOOLEAN_TRUE);
  }
  return devirt_on;
}

boolean_t pfile_alias_droparg_enabled(void)
{
  if (!droparg_checked) {
    droparg_checked = BOOLEAN_TRUE;
    droparg_on      = alias_env_on_default("JALV2_ALIAS_DROPARG",
        BOOLEAN_TRUE);
  }
  return droparg_on;
}

/* ------------------------------------------------------------------
 * Phase 2b: drop a parameter that devirtualization made dead.
 *
 * A function-valued formal with no remaining use at all (the only calls
 * through it were rewritten) is removed from the owner's signature: every
 * direct call to the owner loses that argument, then the def member, the
 * proc param and the formal's block variable go.  Only owners whose
 * address is not taken (INDIRECT) are eligible, so no function value
 * shares the def and the calls to update are exactly the direct ones.
 * Bodies with inline asm, assert or log commands are refused (their
 * operands are not modelled here).
 * ------------------------------------------------------------------ */

#define DROPARG_ROUNDS 8
#define DROPARG_OTHER  0x01U
#define DROPARG_PASSON 0x02U
#define DROPARG_TARGET 0x04U

typedef struct {
  pfile_proc_t  *proc;
  unsigned char *flags;   /* [param_ct], index 0 unused */
} alias_droparg_t;

/* one removed (owner, formal) pair; the JALV2_ALIAS_DUMP report lists them
 * so a layout regression can be traced to the parameter that freed the slot */
typedef struct {
  const char   *owner;
  char         *name;
  variable_sz_t sz;
  size_t        ix;
  size_t        sites;
} alias_droparg_log_t;

static alias_droparg_t *droparg_tab;
static size_t           droparg_tab_ct;
static size_t           droparg_tab_alloc;
static size_t           droparg_removed;
static size_t           droparg_calls;
static alias_droparg_log_t *droparg_log;
static size_t           droparg_log_ct;
static size_t           droparg_log_alloc;

/* record one removal; the name is copied because the def member (and its
 * inline tag) is released by the removal itself */
static void alias_droparg_log_add(pfile_proc_t *owner, size_t ix,
    const char *name, variable_sz_t sz, size_t sites)
{
  alias_droparg_log_t *t;

  if (droparg_log_ct == droparg_log_alloc) {
    size_t               n;
    alias_droparg_log_t *nt;

    n = droparg_log_alloc ? (2 * droparg_log_alloc) : 16;
    nt = REALLOC(droparg_log, n * sizeof(*nt));
    if (!nt) {
      return;
    }
    droparg_log       = nt;
    droparg_log_alloc = n;
  }
  t        = &droparg_log[droparg_log_ct++];
  t->owner = pfile_proc_tag_get(owner);
  t->name  = (name) ? STRDUP(name) : 0;
  t->sz    = sz;
  t->ix    = ix;
  t->sites = sites;
}

static alias_droparg_t *alias_droparg_find(pfile_proc_t *proc)
{
  size_t ii;

  for (ii = 0; ii < droparg_tab_ct; ii++) {
    if (droparg_tab[ii].proc == proc) {
      return &droparg_tab[ii];
    }
  }
  return 0;
}

static alias_droparg_t *alias_droparg_get(pfile_proc_t *proc)
{
  alias_droparg_t *slot;
  size_t           ct;

  slot = alias_droparg_find(proc);
  if (slot) {
    return slot;
  }
  ct = pfile_proc_param_ct_get(proc);
  if (ct < 2) {
    return 0;
  }
  if (droparg_tab_ct == droparg_tab_alloc) {
    size_t            n;
    alias_droparg_t  *t;

    n = droparg_tab_alloc ? (2 * droparg_tab_alloc) : 16;
    t = REALLOC(droparg_tab, n * sizeof(*t));
    if (!t) {
      return 0;
    }
    droparg_tab       = t;
    droparg_tab_alloc = n;
  }
  slot        = &droparg_tab[droparg_tab_ct++];
  slot->proc  = proc;
  slot->flags = CALLOC(ct, sizeof(*slot->flags));
  if (!slot->flags) {
    droparg_tab_ct--;
    return 0;
  }
  return slot;
}

static void alias_droparg_state_reset(void)
{
  size_t ii;

  for (ii = 0; ii < droparg_tab_ct; ii++) {
    FREE(droparg_tab[ii].flags);
  }
  FREE(droparg_tab);
  droparg_tab       = 0;
  droparg_tab_ct    = 0;
  droparg_tab_alloc = 0;
  droparg_removed   = 0;
  droparg_calls     = 0;
  for (ii = 0; ii < droparg_log_ct; ii++) {
    FREE(droparg_log[ii].name);
  }
  FREE(droparg_log);
  droparg_log       = 0;
  droparg_log_ct    = 0;
  droparg_log_alloc = 0;
}

/* a function-valued parameter: FUNCTION, or POINTER to FUNCTION */
static boolean_t alias_droparg_fn_param(value_t pval)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        mdef;

  if (!pval) {
    return BOOLEAN_FALSE;
  }
  def = value_def_get(pval);
  if (!def) {
    return BOOLEAN_FALSE;
  }
  if (VARIABLE_DEF_TYPE_FUNCTION == variable_def_type_get(def)) {
    return BOOLEAN_TRUE;
  }
  if (VARIABLE_DEF_TYPE_POINTER != variable_def_type_get(def)) {
    return BOOLEAN_FALSE;
  }
  mbr = variable_def_member_get(def);
  if (!mbr) {
    return BOOLEAN_FALSE;
  }
  mdef = variable_def_member_def_get(mbr);
  return (mdef && (VARIABLE_DEF_TYPE_FUNCTION == variable_def_type_get(mdef)))
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* a scalar parameter (integer or float) -- the E2 candidate kind.
 * Booleans (bits) are excluded: they pack and lower differently. */
static boolean_t alias_droparg_scalar_param(value_t pval)
{
  variable_def_t     def;
  variable_def_type_t ty;

  if (!pval) {
    return BOOLEAN_FALSE;
  }
  def = value_def_get(pval);
  if (!def) {
    return BOOLEAN_FALSE;
  }
  ty = variable_def_type_get(def);
  return (VARIABLE_DEF_TYPE_INTEGER == ty)
      || (VARIABLE_DEF_TYPE_FLOAT == ty);
}

/* a hidden byref/open-array member (_<formal>_count / _<formal>_tag): part
 * of the marshalling triple, never a removable call-only scalar */
static boolean_t alias_droparg_hidden_param(value_t pval)
{
  variable_t var;
  const char *name;
  size_t      n;

  var = value_variable_get(pval);
  if (!var) {
    return BOOLEAN_FALSE;
  }
  name = variable_name_get(var);
  if (!name) {
    return BOOLEAN_FALSE;
  }
  n = strlen(name);
  return ((n >= 6) && (0 == strcmp(name + n - 6, "_count")))
      || ((n >= 4) && (0 == strcmp(name + n - 4, "_tag")));
}

/* is `used` the formal `formal` itself or an alias/slice of it?  The
 * accessor bodies split a word parameter into `_lo`/`_hi`/`section`
 * variables with the formal as master, so an exact-variable match would
 * treat the parameter as dead. */
static boolean_t alias_droparg_var_is(variable_t used, variable_t formal)
{
  unsigned depth;

  for (depth = 0; used && (depth < 8); depth++) {
    if (used == formal) {
      return BOOLEAN_TRUE;
    }
    used = variable_master_get(used);
  }
  return BOOLEAN_FALSE;
}

static void alias_droparg_mark(pfile_proc_t *proc, value_t val,
    unsigned char bit)
{
  alias_droparg_t *slot;
  value_t          chain;
  unsigned         depth;
  size_t           ii;

  if (!val) {
    return;
  }
  slot = alias_droparg_find(proc);
  if (!slot) {
    return;
  }
  /* the value itself plus its subscript chains: x[i] reads i, and a
   * pointer subscript's index rides in baseofs2.  Depth-capped like the
   * canonical cmd_op_value_accessed walk. */
  for (chain = val, depth = 0; chain && (depth < 4);
      chain = value_baseofs_get(chain), depth++) {
    variable_t var;

    var = value_variable_get(chain);
    if (VARIABLE_NONE == var) {
      continue;
    }
    for (ii = 1; ii < pfile_proc_param_ct_get(proc); ii++) {
      value_t pval;

      pval = pfile_proc_param_get(proc, ii);
      if (pval && alias_droparg_var_is(var, value_variable_get(pval))) {
        slot->flags[ii] |= bit;
      }
    }
  }
  for (chain = value_baseofs2_get(val), depth = 0;
      chain && (depth < 4);
      chain = value_baseofs_get(chain), depth++) {
    variable_t var;

    var = value_variable_get(chain);
    if (VARIABLE_NONE == var) {
      continue;
    }
    for (ii = 1; ii < pfile_proc_param_ct_get(proc); ii++) {
      value_t pval;

      pval = pfile_proc_param_get(proc, ii);
      if (pval && alias_droparg_var_is(var, value_variable_get(pval))) {
        slot->flags[ii] |= bit;
      }
    }
  }
}

static void alias_droparg_flags_clear(void)
{
  size_t ii;

  for (ii = 0; ii < droparg_tab_ct; ii++) {
    memset(droparg_tab[ii].flags, 0,
        pfile_proc_param_ct_get(droparg_tab[ii].proc));
  }
}

/* mark a use against every procedure whose formals are in scope.  A nested
 * procedure can read, assign or call through an enclosing procedure's formal
 * (JAL closures), and that is a use of the enclosing formal -- scanning only
 * the innermost proc dropped a captured formal as if it were dead. */
static void alias_droparg_mark_stack(pfile_proc_t **stack, unsigned depth,
    value_t val, unsigned char bit)
{
  unsigned d;

  for (d = depth; d-- > 0; ) {
    alias_droparg_mark(stack[d], val, bit);
  }
}

/* one command-list pass: flag every use of every eligible formal */
static void alias_droparg_scan(pfile_t *pf)
{
  pfile_proc_t *stack[JAL_ALIAS_PROC_STACK];
  unsigned      depth;
  cmd_t         cmd;

  stack[0] = pfile_proc_root_get(pf);
  depth = 1;
  for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    cmd_type_t    type;

    type = cmd_type_get(cmd);
    if (CMD_TYPE_PROC_ENTER == type) {
      if (depth < JAL_ALIAS_PROC_STACK) {
        stack[depth++] = cmd_proc_get(cmd);
      }
      continue;
    }
    if (CMD_TYPE_PROC_LEAVE == type) {
      if (depth) {
        depth--;
      }
      continue;
    }
    if (!depth) {
      continue;
    }
    switch (type) {
    case CMD_TYPE_OPERATOR:
      alias_droparg_mark_stack(stack, depth, cmd_opdst_get(cmd),
          DROPARG_OTHER);
      alias_droparg_mark_stack(stack, depth, cmd_opval1_get(cmd),
          DROPARG_OTHER);
      alias_droparg_mark_stack(stack, depth, cmd_opval2_get(cmd),
          DROPARG_OTHER);
      break;
    case CMD_TYPE_BRANCH: {
      size_t ct;
      size_t ii;

      /* a fused tail transfer is a GOTO that still carries the callee's
       * actuals (cmd_opt_tail_return), so params are marked on any branch
       * with a callable proc, not just CMD_BRANCHTYPE_CALL */
      alias_droparg_mark_stack(stack, depth, cmd_brproc_get(cmd),
          DROPARG_TARGET);
      ct = cmd_brproc_param_ct_get(cmd);
      /* parameter 0 is the return slot: a call that returns directly into
       * an out formal writes that formal even when its owner never reads
       * it.  Mark it like any other assignment; the argument loop below
       * starts at 1 for the same reason. */
      alias_droparg_mark_stack(stack, depth,
          cmd_brproc_param_get(cmd, 0), DROPARG_OTHER);
      for (ii = 1; ii < ct; ii++) {
        alias_droparg_mark_stack(stack, depth,
            cmd_brproc_param_get(cmd, ii), DROPARG_PASSON);
      }
      alias_droparg_mark_stack(stack, depth, cmd_brval_get(cmd),
          DROPARG_OTHER);
      break;
    }
    case CMD_TYPE_ASM:
    case CMD_TYPE_ASSERT:
    case CMD_TYPE_LOG: {
      unsigned d;

      /* operand modelling stops at inline asm/assert/log: no formal in
       * scope (including an enclosing proc's) is provably unused */
      for (d = 0; d < depth; d++) {
        alias_droparg_t *slot;
        size_t           ii;

        slot = alias_droparg_find(stack[d]);
        for (ii = 1; (slot) && (ii < pfile_proc_param_ct_get(stack[d]));
            ii++) {
          slot->flags[ii] |= DROPARG_OTHER;
        }
      }
      break;
    }
    default:
      break;
    }
  }
}

/* drop param ix from the owner and from every direct call to it */
static void alias_droparg_remove_one(pfile_t *pf, pfile_proc_t *owner,
    size_t ix)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        mdef;
  cmd_t                 cmd;

  def = pfile_proc_def_get(owner);
  if (!def) {
    return;
  }
  mbr = variable_def_member_get(def);
  {
    size_t ii;

    for (ii = 0; (ii < ix) && mbr; ii++) {
      mbr = variable_def_member_link_get(mbr);
    }
  }
  mdef = (mbr) ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  if (pfile_alias_dump_enabled()) {
    size_t  sites;
    value_t pval;
    size_t  sz;

    sites = 0;
    for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
      if ((CMD_TYPE_BRANCH == cmd_type_get(cmd))
          && (CMD_BRANCHTYPE_CALL == cmd_brtype_get(cmd))
          && (value_proc_get(cmd_brproc_get(cmd)) == owner)) {
        sites++;
      }
    }
    pval = pfile_proc_param_get(owner, ix);
    sz   = (pval) ? (size_t) variable_def_sz_get(value_def_get(pval)) : 0;
    alias_droparg_log_add(owner, ix, (pval) ? value_name_get(pval) : 0,
        (variable_sz_t) sz, sites);
  }
  for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    value_t val;

    if ((CMD_TYPE_BRANCH != cmd_type_get(cmd))
        || (CMD_BRANCHTYPE_CALL != cmd_brtype_get(cmd))
        || (value_proc_get(cmd_brproc_get(cmd)) != owner)) {
      continue;
    }
    val = cmd_brproc_param_get(cmd, ix);
    if (val && mdef) {
      if (variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_IN)) {
        value_use_ct_bump(val, CTR_BUMP_DECR);
      }
      if (variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_OUT)) {
        value_assign_ct_bump(val, CTR_BUMP_DECR);
      }
    }
    cmd_brparam_remove(cmd, ix);
    droparg_calls++;
  }
  variable_def_member_remove(def, ix);
  pfile_proc_param_remove(owner, ix);
  droparg_removed++;
}

static void alias_droparg_run(pfile_t *pf)
{
  unsigned round;

  alias_droparg_state_reset();
  if (!pf) {
    return;
  }
  for (round = 0; round < DROPARG_ROUNDS; round++) {
    pfile_proc_t *proc;
    size_t        removed;

    for (proc = pfile_proc_root_get(pf); proc; proc = pfile_proc_next(proc)) {
      if ((proc == pfile_proc_root_get(pf))
          || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INDIRECT)
          || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)) {
        continue;
      }
      (void) alias_droparg_get(proc);
    }
    alias_droparg_flags_clear();
    alias_droparg_scan(pf);
    removed = 0;
    {
      size_t ii;

      for (ii = 0; ii < droparg_tab_ct; ii++) {
        alias_droparg_t *slot;
        size_t           ix;

        slot = &droparg_tab[ii];
        for (ix = pfile_proc_param_ct_get(slot->proc); ix-- > 1; ) {
          value_t pval;

          if (slot->flags[ix] != 0) {
            continue;
          }
          pval = pfile_proc_param_get(slot->proc, ix);
          /* E2: function-valued (Phase 2b) or scalar call-only formal,
           * never a hidden byref/open-array _count/_tag member */
          if (alias_droparg_hidden_param(pval)) {
            continue;
          }
          if (!alias_droparg_fn_param(pval)
              && !alias_droparg_scalar_param(pval)) {
            continue;
          }
          alias_droparg_remove_one(pf, slot->proc, ix);
          removed++;
        }
      }
    }
    if (!removed) {
      break;
    }
  }
}

/* ------------------------------------------------------------------
 * Phase 2c (E1): clear INDIRECT where the address is no longer taken
 * once the dead actual is gone.
 *
 * INDIRECT is set in exactly two places: cmd_opval1_set (a function value
 * in an operator operand) and cmd_branch_alloc (a function-valued call
 * actual).  After the drop the call no longer carries the actual, so a
 * procedure whose last address use was that argument can only be reached
 * by direct calls; the flag is stale and the back end can emit the direct
 * protocol.
 *
 * FRAME is deliberately not cleared.  pic_cmd_optimize auto-sets it from
 * REENTRANT||INDIRECT before this pass, but the overlay/liveness
 * analyses run before the pass too; clearing the flag afterwards lets
 * codegen overlay variables those analyses assumed permanently allocated
 * while they are still live across the call.  Measured: 14 larger
 * samples and a corrupt 18f4620 print_float run.  Dropping the frame
 * needs a placement re-run, not a flag write.
 *
 * The walk reads the final command list (post-clone/inline), the same
 * list codegen emits; a pre-clone scan can disagree with it.
 * ------------------------------------------------------------------ */

typedef struct {
  pfile_proc_t *proc;
} alias_ind_clear_t;

typedef struct {
  pfile_proc_t **p;
  size_t         ct;
  size_t         alloc;
} alias_ind_keep_t;

static alias_ind_clear_t *ind_cleared;
static size_t             ind_cleared_ct;
static size_t             ind_cleared_alloc;

static boolean_t alias_ind_keep_test(const alias_ind_keep_t *keep,
    pfile_proc_t *proc)
{
  size_t ii;

  for (ii = 0; ii < keep->ct; ii++) {
    if (keep->p[ii] == proc) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

static void alias_ind_keep_add(alias_ind_keep_t *keep, pfile_proc_t *proc)
{
  pfile_proc_t **p;
  size_t         n;

  if (!proc || alias_ind_keep_test(keep, proc)) {
    return;
  }
  if (keep->ct == keep->alloc) {
    n = keep->alloc ? (2 * keep->alloc) : 16;
    p = REALLOC(keep->p, n * sizeof(*p));
    if (!p) {
      return;
    }
    keep->p     = p;
    keep->alloc = n;
  }
  keep->p[keep->ct++] = proc;
}

static void alias_ind_clear_note(pfile_proc_t *proc)
{
  alias_ind_clear_t *p;
  size_t             n;

  if (ind_cleared_ct == ind_cleared_alloc) {
    n = ind_cleared_alloc ? (2 * ind_cleared_alloc) : 16;
    p = REALLOC(ind_cleared, n * sizeof(*p));
    if (!p) {
      return;
    }
    ind_cleared       = p;
    ind_cleared_alloc = n;
  }
  ind_cleared[ind_cleared_ct++].proc = proc;
}

static void alias_ind_state_reset(void)
{
  FREE(ind_cleared);
  ind_cleared       = 0;
  ind_cleared_ct    = 0;
  ind_cleared_alloc = 0;
}

static void alias_indirect_clear_run(pfile_t *pf)
{
  alias_ind_keep_t keep;
  pfile_proc_t    *proc;
  cmd_t            cmd;

  alias_ind_state_reset();
  if (!pf) {
    return;
  }
  memset(&keep, 0, sizeof(keep));
  for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    cmd_type_t type;

    type = cmd_type_get(cmd);
    if (CMD_TYPE_OPERATOR == type) {
      /* the setters watch val1 only; the clear watches every operand so
       * a use the setters missed cannot be cleared out from under */
      alias_ind_keep_add(&keep, value_proc_get(cmd_opdst_get(cmd)));
      alias_ind_keep_add(&keep, value_proc_get(cmd_opval1_get(cmd)));
      alias_ind_keep_add(&keep, value_proc_get(cmd_opval2_get(cmd)));
    } else if (CMD_TYPE_BRANCH == type) {
      size_t ct;
      size_t ii;

      alias_ind_keep_add(&keep, value_proc_get(cmd_brval_get(cmd)));
      ct = cmd_brproc_param_ct_get(cmd);
      for (ii = 0; ii < ct; ii++) {
        alias_ind_keep_add(&keep,
            value_proc_get(cmd_brproc_param_get(cmd, ii)));
      }
    } else if (CMD_TYPE_ASM == type) {
      /* operands are not modelled: keep whatever they name */
      alias_ind_keep_add(&keep, value_proc_get(cmd_asm_val_get(cmd)));
      alias_ind_keep_add(&keep, value_proc_get(cmd_asm_n_get(cmd)));
    } else if (CMD_TYPE_ASSERT == type) {
      alias_ind_keep_add(&keep, value_proc_get(cmd_assert_value_get(cmd)));
    }
  }
  for (proc = pfile_proc_root_get(pf); proc; proc = pfile_proc_next(proc)) {
    if ((proc == pfile_proc_root_get(pf))
        || !pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INDIRECT)
        || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)
        || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INTERRUPT)) {
      continue;
    }
    if (alias_ind_keep_test(&keep, proc)) {
      continue;
    }
    pfile_proc_flag_clr(proc, PFILE_PROC_FLAG_INDIRECT);
    /* FRAME is deliberately kept: the overlay/liveness analyses ran
     * before this pass, so dropping a frame that the placement model
     * assumed permanent lets codegen overlay variables that are still
     * live across the call (measured: 14 larger samples and a corrupt
     * 18f4620 print_float run).  Clearing it needs a placement re-run,
     * not a flag write. */
    alias_ind_clear_note(proc);
  }
  FREE(keep.p);
}

/* how the formal is used inside its owner: as a devirtualized call target
 * only, passed on to another call, or in any other expression */
typedef enum {
  DEV_USE_CALL,
  DEV_USE_PASSON,
  DEV_USE_OTHER
} dev_use_t;

static dev_use_t alias_devirt_formal_use(pfile_t *pf, pfile_proc_t *owner,
    variable_t formal)
{
  pfile_proc_t *stack[JAL_ALIAS_PROC_STACK];
  unsigned      depth;
  cmd_t         cmd;

  stack[0] = pfile_proc_root_get(pf);
  depth = 1;
  for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    cmd_type_t type;

    type = cmd_type_get(cmd);
    if (CMD_TYPE_PROC_ENTER == type) {
      if (depth < JAL_ALIAS_PROC_STACK) {
        stack[depth++] = cmd_proc_get(cmd);
      }
      continue;
    }
    if (CMD_TYPE_PROC_LEAVE == type) {
      if (depth) {
        depth--;
      }
      continue;
    }
    if (!depth || (stack[depth - 1] != owner)) {
      continue;
    }
    if (CMD_TYPE_OPERATOR == type) {
      if ((value_variable_get(cmd_opdst_get(cmd)) == formal)
          || (value_variable_get(cmd_opval1_get(cmd)) == formal)
          || (value_variable_get(cmd_opval2_get(cmd)) == formal)) {
        return DEV_USE_OTHER;
      }
    } else if ((CMD_TYPE_BRANCH == type)
        && (CMD_BRANCHTYPE_CALL == cmd_brtype_get(cmd))) {
      size_t ct;
      size_t ii;

      if (value_variable_get(cmd_brproc_get(cmd)) == formal) {
        continue;   /* the call target itself: the use we collect */
      }
      ct = cmd_brproc_param_ct_get(cmd);
      for (ii = 0; ii < ct; ii++) {
        value_t pval;

        pval = cmd_brproc_param_get(cmd, ii);
        if (pval && (value_variable_get(pval) == formal)) {
          return DEV_USE_PASSON;
        }
      }
    }
  }
  return DEV_USE_CALL;
}

static size_t alias_devirt_call_sites(pfile_t *pf, pfile_proc_t *owner)
{
  cmd_t  cmd;
  size_t ct;

  ct = 0;
  for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    if ((CMD_TYPE_BRANCH == cmd_type_get(cmd))
        && (CMD_BRANCHTYPE_CALL == cmd_brtype_get(cmd))
        && (value_proc_get(cmd_brproc_get(cmd)) == owner)) {
      ct++;
    }
  }
  return ct;
}

static boolean_t alias_devirt_drop_seen(pfile_proc_t *owner, variable_t formal)
{
  size_t ii;

  for (ii = 0; ii < dev_drop_ct; ii++) {
    if ((dev_drop_owner[ii] == owner) && (dev_drop_formal[ii] == formal)) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* count an (owner, formal) pair once; a call-only formal would let every
 * direct call site drop its argument (2 words per pointer byte) */
static void alias_devirt_drop_note(pfile_t *pf, pfile_proc_t *owner,
    variable_t formal)
{
  dev_use_t use;

  if (!owner || (VARIABLE_NONE == formal)
      || alias_devirt_drop_seen(owner, formal)) {
    return;
  }
  if (dev_drop_ct == dev_drop_alloc) {
    size_t         n;
    pfile_proc_t **po;
    variable_t    *pfv;

    n = dev_drop_alloc ? (2 * dev_drop_alloc) : 16;
    po = REALLOC(dev_drop_owner, n * sizeof(*po));
    if (!po) {
      return;
    }
    dev_drop_owner = po;
    pfv = REALLOC(dev_drop_formal, n * sizeof(*pfv));
    if (!pfv) {
      return;
    }
    dev_drop_formal = pfv;
    dev_drop_alloc  = n;
  }
  dev_drop_owner[dev_drop_ct]  = owner;
  dev_drop_formal[dev_drop_ct] = formal;
  dev_drop_ct++;
  use = alias_devirt_formal_use(pf, owner, formal);
  if (DEV_USE_CALL == use) {
    variable_sz_t psz;
    variable_def_t def;
    size_t        sites;

    def = variable_def_get(formal);
    psz = (def) ? variable_def_sz_get(def) : 0;
    if (0 == psz) {
      psz = 3;   /* 14H fat pointer default */
    }
    sites = alias_devirt_call_sites(pf, owner);
    dev_drop_sites += sites;
    dev_drop_words += sites * 2 * psz;
  } else if (DEV_USE_PASSON == use) {
    dev_drop_passon++;
  } else {
    dev_drop_other++;
  }
}

static void alias_devirt_scan(pfile_t *pf)
{
  pfile_proc_t *proc_stack[JAL_ALIAS_PROC_STACK];
  unsigned      depth;
  cmd_t         cmd;

  for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    if (CMD_TYPE_PROC_ENTER == cmd_type_get(cmd)) {
      alias_devirt_proc_note(cmd_proc_get(cmd));
    }
  }
  proc_stack[0] = pfile_proc_root_get(pf);
  depth = 1;
  for (cmd = pfile_cmd_head_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    cmd_type_t type;

    type = cmd_type_get(cmd);
    if (CMD_TYPE_PROC_ENTER == type) {
      if (depth < JAL_ALIAS_PROC_STACK) {
        proc_stack[depth++] = cmd_proc_get(cmd);
      }
    } else if (CMD_TYPE_PROC_LEAVE == type) {
      if (depth) {
        depth--;
      }
    } else if ((CMD_TYPE_BRANCH == type)
        && (CMD_BRANCHTYPE_CALL == cmd_brtype_get(cmd))) {
      value_t          pv;
      variable_t       var;
      variable_t       car;
      alias_fn_t      *slot;
      alias_dev_kind_t kind;
      pfile_proc_t    *target;
      boolean_t        rewritten;

      pv     = cmd_brproc_get(cmd);
      if (!pv || value_proc_get(pv)) {
        continue;   /* already a direct call */
      }
      var = value_variable_get(pv);
      if (VARIABLE_NONE == var) {
        continue;
      }
      target = 0;
      car    = VARIABLE_NONE;
      slot   = alias_fn_find(var);
      if (!slot || slot->top || (0 == slot->ct)) {
        kind = ALIAS_DEV_UNKNOWN;
      } else if (slot->ct > 1) {
        kind = ALIAS_DEV_MULTI;
      } else {
        target = slot->ents[0].proc;
        car    = slot->ents[0].car;
        if (!alias_devirt_sig_ok(target, cmd)) {
          kind   = ALIAS_DEV_SIG;
          target = 0;
        } else {
          kind = ALIAS_DEV_OK;
        }
      }
      if ((ALIAS_DEV_OK == kind) && target) {
        if (!alias_devirt_label_defined(target)) {
          kind   = ALIAS_DEV_UNDEF;
          target = 0;
        }
      }
      if ((ALIAS_DEV_OK == kind) && pfile_alias_dump_enabled()) {
        /* measurement only: the pass itself must not pay for it */
        alias_devirt_drop_note(pf, proc_stack[depth ? (depth - 1) : 0], var);
      }
      rewritten = BOOLEAN_FALSE;
      if ((ALIAS_DEV_OK == kind)
          && (pfile_alias_devirt_enabled()
            || pfile_alias_droparg_enabled())) {
        rewritten = alias_devirt_rewrite(cmd, target, car);
        if (rewritten) {
          pfile_proc_t *caller;
          pfile_proc_t *callee;
          boolean_t     have;
          size_t        ci;

          /* the rewrite turns an indirect call into a direct one; the
           * call graph must learn the edge (the frame allocator walks it
           * to keep callees' locals permanent), once only so the ret
           * pointer's counters are not double-bumped */
          caller = proc_stack[depth ? (depth - 1) : 0];
          have   = BOOLEAN_FALSE;
          for (ci = 0; caller && (callee = pfile_proc_calls_get(caller, ci));
              ci++) {
            if (callee == target) {
              have = BOOLEAN_TRUE;
              break;
            }
          }
          if (caller && !have) {
            (void) pfile_proc_call_add(caller, target);
          }
          dev_rewrite_ct++;
        } else {
          dev_nocar_ct++;
        }
      }
      alias_devirt_site_note(proc_stack[depth ? (depth - 1) : 0], cmd, var,
          target, kind, rewritten);
    }
  }
}

void pfile_alias_devirt_build(pfile_t *pf)
{
  unsigned round;

  alias_fn_state_reset();
  if (!pf) {
    return;
  }
  for (round = 0; round < JAL_PTS_ROUNDS; round++) {
    if (!alias_fn_facts_once(pf)) {
      break;
    }
  }
  alias_devirt_scan(pf);
  if (pfile_alias_droparg_enabled()) {
    alias_droparg_run(pf);
  }
  /* after the dead actuals are gone: clear the flags that only that
   * address use kept alive.  Dump-only builds stay codegen-neutral. */
  if (pfile_alias_devirt_enabled() || pfile_alias_droparg_enabled()) {
    alias_indirect_clear_run(pf);
  }
}

void pfile_alias_devirt_dump(pfile_t *pf, FILE *out)
{
  size_t ii;
  size_t pair_ct;
  size_t pair_missing;
  size_t pair_missing_ok;

  UNUSED(pf);
  pair_ct         = 0;
  pair_missing    = 0;
  pair_missing_ok = 0;
  for (ii = 0; ii < dev_site_ct; ii++) {
    alias_pts_t *ps;

    ps = alias_pts_find(dev_sites[ii].var);
    if (ps && ps->ct) {
      pair_ct++;
    } else {
      pair_missing++;
      if (ALIAS_DEV_OK == dev_sites[ii].kind) {
        pair_missing_ok++;
      }
    }
  }
  fprintf(out, "# devirt probe: %u site(s): %u devirt, %u multi, %u unknown, "
      "%u sig, %u undef (rewritten %u, no-carrier %u; pair facts on %u, "
      "missing on %u; %u pair-missing resolve)\n",
      (unsigned) (dev_ok_ct + dev_multi_ct + dev_unknown_ct + dev_sig_ct
        + dev_undef_ct),
      (unsigned) dev_ok_ct, (unsigned) dev_multi_ct,
      (unsigned) dev_unknown_ct, (unsigned) dev_sig_ct,
      (unsigned) dev_undef_ct,
      (unsigned) dev_rewrite_ct, (unsigned) dev_nocar_ct,
      (unsigned) pair_ct, (unsigned) pair_missing,
      (unsigned) pair_missing_ok);
  fprintf(out, "# droparg: %u param(s) dropped over %u call site(s)\n",
      (unsigned) droparg_removed, (unsigned) droparg_calls);
  for (ii = 0; ii < droparg_log_ct; ii++) {
    const alias_droparg_log_t *lg = &droparg_log[ii];

    if (0 == lg->sz) {
      fprintf(out, "# droparg remove: %s[%u] %s (function value, "
          "%u call site(s))\n",
          lg->owner ? lg->owner : "?",
          (unsigned) lg->ix,
          lg->name ? lg->name : "?",
          (unsigned) lg->sites);
    } else {
      fprintf(out, "# droparg remove: %s[%u] %s (%lu byte(s), "
          "%u call site(s))\n",
          lg->owner ? lg->owner : "?",
          (unsigned) lg->ix,
          lg->name ? lg->name : "?",
          (unsigned long) lg->sz,
          (unsigned) lg->sites);
    }
  }
  fprintf(out, "# indirect clear: %u proc(s) to direct\n",
      (unsigned) ind_cleared_ct);
  for (ii = 0; ii < ind_cleared_ct; ii++) {
    const char *tag;

    tag = pfile_proc_tag_get(ind_cleared[ii].proc);
    fprintf(out, "# indirect clear: %s (frame kept)\n", tag ? tag : "?");
  }
  fprintf(out, "# drop-param probe: %u call-only formal(s), %u direct call "
      "site(s), ~%u words; %u pass-on, %u other-use\n",
      (unsigned) (dev_drop_ct - dev_drop_passon - dev_drop_other),
      (unsigned) dev_drop_sites, (unsigned) dev_drop_words,
      (unsigned) dev_drop_passon, (unsigned) dev_drop_other);
  for (ii = 0; ii < dev_site_ct; ii++) {
    const char *kind;

    switch (dev_sites[ii].kind) {
    case ALIAS_DEV_OK:      kind = "devirt";       break;
    case ALIAS_DEV_MULTI:   kind = "skip:multi";   break;
    case ALIAS_DEV_UNKNOWN: kind = "skip:unknown"; break;
    case ALIAS_DEV_SIG:     kind = "skip:sig";     break;
    case ALIAS_DEV_UNDEF:   kind = "skip:undef";   break;
    default:                kind = "?";            break;
    }
    fprintf(out, "[%s] %s:%u ", kind, dev_sites[ii].proc,
        dev_sites[ii].line);
    alias_pts_name_dump(out, dev_sites[ii].var);
    if ((ALIAS_DEV_OK == dev_sites[ii].kind) && dev_sites[ii].target) {
      const char *tname;

      tname = pfile_proc_tag_get(dev_sites[ii].target);
      fprintf(out, " -> %s", tname ? tname : "?");
    }
    {
      alias_pts_t *ps;

      ps = alias_pts_find(dev_sites[ii].var);
      fprintf(out, " (pair=%u)%s", (unsigned) ((ps) ? ps->ct : 0),
          dev_sites[ii].rewritten ? " rewritten" : "");
    }
    fprintf(out, "\n");
  }
}
