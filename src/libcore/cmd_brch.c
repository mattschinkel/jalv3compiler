/**********************************************************
 **
 ** cmd_brch.c : the CMD_TYPE_BRANCH functions
 **
 ** Copyright (c) 2004-2005, Kyle A. York
 ** All rights reserved
 **
 ** Original Author: Kyle A. York
 ** Author: Matthew Schinkel, 2026
 ** Changes: minor fork edits
 **
 ***********************************************************/
#include <assert.h>
#include <string.h>
#include "../libutils/mem.h"
#include "cmdd.h"
#include "cmd_brch.h"

static variable_def_t cmd_branch_callable_def_get(value_t proc)
{
  variable_def_t def;

  def = value_def_get(proc);
  if (def && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))) {
    variable_def_member_t mbr;

    mbr = variable_def_member_get(def);
    if (mbr) {
      variable_def_t target_def;

      target_def = variable_def_member_def_get(mbr);
      if (target_def
          && (VARIABLE_DEF_TYPE_FUNCTION == variable_def_type_get(target_def))) {
        def = target_def;
      }
    }
  }
  return def;
}

static void cmd_branch_dump(cmd_t cmd, FILE *dst)
{
  const char *tstr;
  const char *cstr;

  tstr = "{unknown}";
  switch (cmd_brtype_get(cmd)) {
    case CMD_BRANCHTYPE_NONE:         tstr = "{none}";       break;
    case CMD_BRANCHTYPE_GOTO:         tstr = "goto";         break;
    case CMD_BRANCHTYPE_CALL:         tstr = "call";         break;
    case CMD_BRANCHTYPE_RETURN:       tstr = "return";       break;
    case CMD_BRANCHTYPE_TASK_START:   tstr = "task_start";   break;
    case CMD_BRANCHTYPE_TASK_YIELD: tstr = "task_yield"; break;
    case CMD_BRANCHTYPE_TASK_END:     tstr = "task_end";     break;
    case CMD_BRANCHTYPE_TASK_SUSPEND: tstr = "task_suspend"; break;
    case CMD_BRANCHTYPE_TASK_RESUME:  tstr = "task_resume";  break;
    case CMD_BRANCHTYPE_TASK_KILL:    tstr = "task_kill";    break;
    case CMD_BRANCHTYPE_TASK_RESTART: tstr = "task_restart"; break;
  }
  cstr = "{unknown}";
  switch (cmd_brcond_get(cmd)) {
    case CMD_BRANCHCOND_NONE:   cstr = 0 ;      break;
    case CMD_BRANCHCOND_TRUE:   cstr = "true";  break;
    case CMD_BRANCHCOND_FALSE:  cstr = "false"; break;
  }
  fprintf(dst, "%s ", tstr);
  if (cstr) {
    fprintf(dst, "%s ? ", cstr);
    value_dump(cmd_brval_get(cmd), dst);
  }
  if (cmd_brdst_get(cmd)) {
    if (cstr) {
      fprintf(dst, "-->");
    }
    fprintf(dst, "%s", label_name_get(cmd_brdst_get(cmd)));
  } else if (cmd_brproc_get(cmd)) {
    variable_def_t        vdef;
    variable_def_member_t mbr;
    size_t                ii;
    value_t              *params;
    value_t               proc;

    proc   = cmd_brproc_get(cmd);
    params = cmd_brproc_params_get(cmd);

    if (cstr) {
      fprintf(dst, "-->");
    }
    fprintf(dst, "%s%s(", value_is_indirect(proc)
      ? "&" : "", value_name_get(proc));
    vdef = cmd_branch_callable_def_get(proc);
    for (mbr = variable_def_member_get(vdef), ii = 0;
         mbr;
         mbr = variable_def_member_link_get(mbr), ii++) {
      if (ii) {
        fputc(',', dst);
      }
      value_dump(params[ii], dst);
    }
    fprintf(dst, ")");
    /* U3: the call's open-array pairs, so a plan/IR dump explains what the
     * record site attached */
    if (cmd_brpairs_ct_get(cmd)) {
      cmd_branch_pair_t *pairs;
      size_t             pi;

      pairs = cmd_brpairs_get(cmd);
      fprintf(dst, " pairs=%u[", (unsigned) cmd_brpairs_ct_get(cmd));
      for (pi = 0; pi < cmd_brpairs_ct_get(cmd); pi++) {
        if (pi) {
          fputc(',', dst);
        }
        fprintf(dst, "%s->%s%s%s",
            variable_name_get(pairs[pi].actual)
              ? variable_name_get(pairs[pi].actual) : "?",
            variable_name_get(pairs[pi].formal)
              ? variable_name_get(pairs[pi].formal) : "?",
            (pairs[pi].flags & CMD_BRANCH_PAIR_FLAG_PASSON) ? ":passon" : "",
            (pairs[pi].flags & CMD_BRANCH_PAIR_FLAG_STRVIEW) ? ":sv" : "");
      }
      fputc(']', dst);
    }
  }
}

static void cmd_branch_free(cmd_t cmd)
{
  struct cmd_ *ptr;

  cmd_brval_set(cmd, 0);
  cmd_brdst_set(cmd, 0);

  ptr = cmd_element_seek(cmd, BOOLEAN_TRUE);
  if (ptr) {
    if (ptr->u.br.pairs) {
      FREE(ptr->u.br.pairs);
      ptr->u.br.pairs      = 0;
      ptr->u.br.pair_ct    = 0;
      ptr->u.br.pair_alloc = 0;
    }
    if (ptr->u.br.proc) {
      value_t              *params;
      variable_def_t        def;
      variable_def_member_t mbr;
      size_t                ii;
      pfile_proc_t         *proc_ptr;

      value_use_ct_bump(ptr->u.br.proc, CTR_BUMP_DECR);
      def    = cmd_branch_callable_def_get(ptr->u.br.proc);
      params = ptr->u.br.proc_params;
      for (ii = 0, mbr = variable_def_member_get(def);
           mbr;
           ii++, mbr = variable_def_member_link_get(mbr)) {
        variable_def_t mdef;

        mdef = variable_def_member_def_get(mbr);
        if (mdef && variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_IN)) {
          value_use_ct_bump(params[ii], CTR_BUMP_DECR);
        }
        /* if ii == 0 this is the return value, which is an implied OUT */
        if (!ii || (mdef && variable_def_flag_test(mdef,
            VARIABLE_DEF_FLAG_OUT))) {
          value_assign_ct_bump(params[ii], CTR_BUMP_DECR);
        }
        value_release(params[ii]);
      }
      FREE(ptr->u.br.proc_params);
      proc_ptr = value_proc_get(ptr->u.br.proc);
      if (proc_ptr) {
        label_usage_bump(pfile_proc_label_get(proc_ptr), CTR_BUMP_DECR);
      }
      value_release(ptr->u.br.proc);
    }
  }
}

static cmd_t cmd_branch_dup(const cmd_t cmd)
{
  value_t *dup_params;
  value_t *params;
  cmd_t    dup;

  params = cmd_brproc_params_get(cmd);
  if (params) {
    dup_params = CALLOC(cmd_brproc_param_ct_get(cmd), sizeof(*dup_params));
    if (dup_params) {
      size_t ii;

      for (ii = 0; ii < cmd_brproc_param_ct_get(cmd); ii++) {
        dup_params[ii] = params[ii];
        value_lock(dup_params[ii]);
      }
    }
  } else {
    dup_params = 0;
  }

  dup = cmd_branch_alloc(cmd_brtype_get(cmd),
      cmd_brcond_get(cmd), cmd_brdst_get(cmd),
      cmd_brval_get(cmd), cmd_brproc_get(cmd),
      dup_params);
  /* U3: the pair list is plain data (variable handles and captured layout);
   * deep-copy it so a duplicated CALL owns its own pairs.  In this tree the
   * body clone happens before code generation, so the list is normally
   * empty here -- the copy exists so that invariant is not load-bearing. */
  if (dup && cmd_brpairs_ct_get(cmd)) {
    struct cmd_ *src;
    struct cmd_ *dst;
    size_t       ct;

    src = cmd_element_seek(cmd, BOOLEAN_FALSE);
    dst = cmd_element_seek(dup, BOOLEAN_TRUE);
    ct  = src ? src->u.br.pair_ct : 0;
    if (dst && ct) {
      dst->u.br.pairs = CALLOC(ct, sizeof(*dst->u.br.pairs));
      if (dst->u.br.pairs) {
        memcpy(dst->u.br.pairs, src->u.br.pairs,
            ct * sizeof(*dst->u.br.pairs));
        dst->u.br.pair_ct    = ct;
        dst->u.br.pair_alloc = ct;
      }
    }
  }
  return dup;
}

static void cmd_branch_label_remap(cmd_t cmd, const label_map_t *map)
{
  cmd_label_remap2(cmd, map, cmd_brdst_get, cmd_brdst_set);
}

static void cmd_branch_variable_remap(cmd_t cmd, const variable_map_t *map)
{
  size_t        ii;
  value_t      *params;

  cmd_variable_remap2(cmd, map, cmd_brval_get, cmd_brval_set);
  cmd_variable_remap2(cmd, map, cmd_brproc_get, cmd_brproc_set);
  params = cmd_brproc_params_get(cmd);
  for (ii = 0; ii < cmd_brproc_param_ct_get(cmd); ii++) {
    value_t tmp;

    tmp = value_variable_remap(params[ii], map);
    if (tmp) {
      cmd_brproc_param_set(cmd, ii, tmp);
      value_release(tmp);
    }
  }
}

static void cmd_branch_value_remap(cmd_t cmd, const value_map_t *map)
{
  size_t   ii;
  value_t *params;

  cmd_value_remap2(cmd, map, cmd_brval_get, cmd_brval_set);
  cmd_value_remap2(cmd, map, cmd_brproc_get, cmd_brproc_set);
  params = cmd_brproc_params_get(cmd);
  for (ii = 0; ii < cmd_brproc_param_ct_get(cmd); ii++) {
    value_t tmp;

    tmp = value_map_find(map, params[ii]);
    if (tmp) {
      cmd_brproc_param_set(cmd, ii, tmp);
    }
  }
}

static flag_t cmd_branch_variable_accessed(const cmd_t cmd, variable_t var)
{
  flag_t                flags;
  size_t                ii;
  variable_def_t        def;
  variable_def_member_t mbr;
  value_t              *params;

  flags = CMD_VARIABLE_ACCESS_FLAG_NONE;
  if (value_variable_get(cmd_brval_get(cmd)) == var) {
    flags |= CMD_VARIABLE_ACCESS_FLAG_READ;
  }
  def = cmd_branch_callable_def_get(cmd_brproc_get(cmd));
  params = cmd_brproc_params_get(cmd);
  for (ii = 0, mbr = variable_def_member_get(def);
       mbr;
       ii++, mbr = variable_def_member_link_get(mbr)) {
    if (var == value_variable_get(params[ii])) {
      if (variable_def_flag_test(variable_def_member_def_get(mbr),
        VARIABLE_DEF_FLAG_IN)) {
        flags |= CMD_VARIABLE_ACCESS_FLAG_READ;
      }
      if (variable_def_flag_test(variable_def_member_def_get(mbr),
        VARIABLE_DEF_FLAG_OUT)) {
        flags |= CMD_VARIABLE_ACCESS_FLAG_WRITTEN;
      }
    }
  }
  return flags;
}

static flag_t cmd_branch_value_accessed(const cmd_t cmd, value_t val)
{
  flag_t                flags;
  size_t                ii;
  variable_def_t        def;
  variable_def_member_t mbr;
  value_t              *params;

  flags = CMD_VARIABLE_ACCESS_FLAG_NONE;
  if (cmd_brval_get(cmd) == val) {
    flags |= CMD_VARIABLE_ACCESS_FLAG_READ;
  }
  def = cmd_branch_callable_def_get(cmd_brproc_get(cmd));
  params = cmd_brproc_params_get(cmd);
  for (ii = 0, mbr = variable_def_member_get(def);
       mbr;
       ii++, mbr = variable_def_member_link_get(mbr)) {
    if (val == params[ii]) {
      if (variable_def_flag_test(variable_def_member_def_get(mbr),
        VARIABLE_DEF_FLAG_IN)) {
        flags |= CMD_VARIABLE_ACCESS_FLAG_READ;
      }
      if (variable_def_flag_test(variable_def_member_def_get(mbr),
        VARIABLE_DEF_FLAG_OUT)) {
        flags |= CMD_VARIABLE_ACCESS_FLAG_WRITTEN;
      }
    }
  }
  return flags;
}

static void cmd_branch_assigned_used_set(cmd_t cmd)
{
  size_t        ct;
  pfile_proc_t *proc;
  
  cmd_gen_add(cmd, value_variable_get(cmd_brval_get(cmd)));
  ct = cmd_brproc_param_ct_get(cmd);
  if (ct) {
    size_t   ii;
    value_t *vals;

    vals = cmd_brproc_params_get(cmd);
    for (ii = 0; ii < ct; ii++) {
      cmd_gen_add(cmd, value_variable_get(vals[ii]));
      cmd_kill_add(cmd, value_variable_get(vals[ii]));
    }
  }
  proc = value_proc_get(cmd_brproc_get(cmd));
  if (proc) {
    /* make sure the proc's exit knows we've called it */
    pfile_proc_successor_add(proc, cmd_link_get(cmd));
  }
}

static cmd_successor_rc_t cmd_branch_successor_get(cmd_t cmd, size_t ix,
  cmd_t *dst)
{
  cmd_successor_rc_t rc;

  rc = CMD_SUCCESSOR_RC_IX_BAD;
  if ((CMD_BRANCHTYPE_CALL == cmd_brtype_get(cmd))
    || (CMD_BRANCHTYPE_GOTO == cmd_brtype_get(cmd))) {
    cmd_t  brdst;

    brdst = label_cmd_get(cmd_brdst_get(cmd));
    /* brdst may not exist (indirect call) */
    if ((0 == ix) && (CMD_NONE != brdst)) {
      *dst = brdst;
      rc = CMD_SUCCESSOR_RC_MORE;
    } else if ((CMD_BRANCHTYPE_CALL == cmd_brtype_get(cmd))
      || (CMD_BRANCHCOND_NONE != cmd_brcond_get(cmd))) {
      /* if this is a conditional goto, or a call, the next
       * command is also a successor */
      *dst = cmd_link_get(cmd);
      rc = CMD_SUCCESSOR_RC_DONE;
    }
  }
  return rc;
}

static const cmd_vtbl_t cmd_br_vtbl = {
  cmd_branch_free,
  cmd_branch_dump,
  cmd_branch_dup,
  cmd_branch_label_remap,
  cmd_branch_variable_remap,
  cmd_branch_value_remap,
  cmd_branch_variable_accessed,
  cmd_branch_value_accessed,
  cmd_branch_assigned_used_set,
  cmd_branch_successor_get
};

/* proc_params[0] = where to put the return value */
cmd_t cmd_branch_alloc(
  cmd_branchtype_t type,
  cmd_branchcond_t cond, label_t dst, value_t val,
  value_t proc, value_t *proc_params)
{
  cmd_t cmd;

  if (CMD_BRANCHTYPE_CALL == type) {
    assert(dst == LABEL_NONE);
    assert(proc != VALUE_NONE);
  }
  if (proc && (0 == proc_params)) {
    /* The callee's member list indexes proc_params[] here and in the
     * dump, remap and free paths; a command built without the actuals
     * array would dereference NULL later.  Refuse it here, before there
     * is anything to unwind. */
    return CMD_NONE;
  }
  cmd = cmd_alloc(CMD_TYPE_BRANCH, &cmd_br_vtbl);
  if (cmd) {
    struct cmd_ *ptr;

    ptr = cmd_element_seek(cmd, BOOLEAN_TRUE);
    if (ptr) {
      ptr->u.br.type        = type;
      ptr->u.br.cond        = cond;
      ptr->u.br.dst         = 0;
      ptr->u.br.var         = 0;
      ptr->u.br.proc        = proc;
      ptr->u.br.proc_params = proc_params;
      ptr->u.br.pairs       = 0;
      ptr->u.br.pair_ct     = 0;
      ptr->u.br.pair_alloc  = 0;

      cmd_brdst_set(cmd, dst);
      cmd_brval_set(cmd, val);
      if (proc) {
        pfile_proc_t         *proc_ptr;
        variable_def_t        def;
        variable_def_member_t mbr;
        size_t                ii;

        value_lock(proc);

        def = cmd_branch_callable_def_get(proc);
        /* assert(VARIABLE_DEF_TYPE_FUNCTION == variable_def_type_get(def)); */
        value_use_ct_bump(proc, CTR_BUMP_INCR);
        for (mbr = variable_def_member_get(def), ii = 0;
             mbr;
             mbr = variable_def_member_link_get(mbr), ii++) {
          variable_def_t mdef;

          mdef = variable_def_member_def_get(mbr);
          if (mdef) {
            /* if ii == 0 this is the return value. we'll assume it's used */
            if (!ii || variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_IN)) {
              value_use_ct_bump(proc_params[ii], CTR_BUMP_INCR);
            }
            if (variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_OUT)
              || ((!value_is_const(proc_params[ii])
                && (VARIABLE_DEF_TYPE_POINTER 
                  == variable_def_type_get(mdef))))) {
              value_assign_ct_bump(proc_params[ii], CTR_BUMP_INCR);
            }
            proc_ptr = value_proc_get(proc_params[ii]);
            if (proc_ptr) {
              pfile_proc_flag_set(proc_ptr, PFILE_PROC_FLAG_INDIRECT);
              label_usage_bump(pfile_proc_label_get(proc_ptr), CTR_BUMP_INCR);
            }
          }
        }
        proc_ptr = value_proc_get(proc);
        if (proc_ptr) {
          label_usage_bump(pfile_proc_label_get(proc_ptr), CTR_BUMP_INCR);
        }
      }
    }
  }
  return cmd;
}

cmd_branchtype_t cmd_brtype_get(const cmd_t cmd)
{
  struct cmd_ *ptr;
  
  ptr = cmd_element_seek(cmd, BOOLEAN_FALSE);

  return (ptr && (CMD_TYPE_BRANCH == cmd_type_get(cmd)))
    ? ptr->u.br.type
    : CMD_BRANCHTYPE_NONE;
}

void cmd_brtype_set(cmd_t cmd, cmd_branchtype_t brtype)
{
  if (CMD_TYPE_BRANCH == cmd_type_get(cmd)) {
    struct cmd_ *ptr;

    ptr = cmd_element_seek(cmd, BOOLEAN_TRUE);
    if (ptr) {
      ptr->u.br.type = brtype;
    }
  }
}

cmd_branchcond_t cmd_brcond_get(const cmd_t cmd)
{
  struct cmd_ *ptr;

  ptr = cmd_element_seek(cmd, BOOLEAN_FALSE);
  return (ptr && (CMD_TYPE_BRANCH == cmd_type_get(cmd)))
    ? ptr->u.br.cond
    : CMD_BRANCHCOND_NONE;
}

void cmd_brcond_set(cmd_t cmd, cmd_branchcond_t brcond)
{
  if (CMD_TYPE_BRANCH == cmd_type_get(cmd)) {
    struct cmd_ *ptr;

    ptr = cmd_element_seek(cmd, BOOLEAN_TRUE);
    if (ptr) {
      ptr->u.br.cond = brcond;
    }
  }
}

label_t cmd_brdst_get(const cmd_t cmd)
{
  const struct cmd_ *ptr;

  ptr = cmd_element_seek(cmd, BOOLEAN_FALSE);
  return (CMD_TYPE_BRANCH == cmd_type_get(cmd))
    ? ptr->u.br.dst
    : 0;
}

void cmd_brdst_set(cmd_t cmd, label_t dst)
{
  if (CMD_TYPE_BRANCH == cmd_type_get(cmd)) {
    struct cmd_ *ptr;

    ptr = cmd_element_seek(cmd, BOOLEAN_TRUE);
    if (ptr) {
      if (dst) {
        label_lock(dst);
        label_usage_bump(dst, CTR_BUMP_INCR);
      }
      if (ptr->u.br.dst) {
        label_usage_bump(ptr->u.br.dst, CTR_BUMP_DECR);
        label_release(ptr->u.br.dst);
      }
      ptr->u.br.dst = dst;
    }
  }
}

value_t cmd_brval_get(const cmd_t cmd)
{
  const struct cmd_ *ptr;

  ptr = cmd_element_seek(cmd, BOOLEAN_FALSE);
  return (cmd && (CMD_TYPE_BRANCH == cmd_type_get(cmd)))
    ? ptr->u.br.var
    : 0;
}

void cmd_brval_set(cmd_t cmd, value_t val)
{
  if (CMD_TYPE_BRANCH == cmd_type_get(cmd)) {
    struct cmd_ *ptr;

    ptr = cmd_element_seek(cmd, BOOLEAN_TRUE);

    if (ptr) {
      if (val) {
        value_lock(val);
        value_use_ct_bump(val, CTR_BUMP_INCR);
      }
      if (ptr->u.br.var) {
        value_use_ct_bump(ptr->u.br.var, CTR_BUMP_DECR);
        value_release(ptr->u.br.var);
      }
      ptr->u.br.var = val;
    }
  }
}

value_t cmd_brproc_get(const cmd_t cmd)
{
  value_t proc;

  proc = VALUE_NONE;
  if (CMD_TYPE_BRANCH == cmd_type_get(cmd)) {
    struct cmd_ *ptr;

    ptr = cmd_element_seek(cmd, BOOLEAN_FALSE);

    if (ptr) {
      proc = ptr->u.br.proc;
    }
  }
  return proc;
}

void cmd_brproc_set(cmd_t cmd, value_t proc)
{
  if (CMD_TYPE_BRANCH == cmd_type_get(cmd)) {
    struct cmd_ *ptr;

    ptr = cmd_element_seek(cmd, BOOLEAN_TRUE);

    if (ptr) {
      value_lock(proc);
      value_use_ct_bump(proc, CTR_BUMP_INCR);
      label_usage_bump(pfile_proc_label_get(value_proc_get(proc)),
        CTR_BUMP_INCR);

      value_use_ct_bump(ptr->u.br.proc, CTR_BUMP_DECR);
      label_usage_bump(pfile_proc_label_get(value_proc_get(ptr->u.br.proc)),
        CTR_BUMP_DECR);
      value_release(ptr->u.br.proc);
      ptr->u.br.proc = proc;
    }
  }
}

value_t *cmd_brproc_params_get(const cmd_t cmd)
{
  value_t *params;

  params = 0;
  if (CMD_TYPE_BRANCH == cmd_type_get(cmd)) {
    struct cmd_ *ptr;

    ptr = cmd_element_seek(cmd, BOOLEAN_FALSE);

    if (ptr) {
      params = ptr->u.br.proc_params;
    }
  }
  return params;
}

size_t cmd_brproc_param_ct_get(const cmd_t cmd)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  size_t                ct;

  def = cmd_branch_callable_def_get(cmd_brproc_get(cmd));
  for (ct = 0, mbr = variable_def_member_get(def);
       mbr;
       ct++, mbr = variable_def_member_link_get(mbr))
    ; /* null body */
  return ct;
}

void cmd_brproc_param_set(cmd_t cmd, size_t ix, value_t val)
{
  value_t *params;

  params = cmd_brproc_params_get(cmd);
  if (params && (ix <= cmd_brproc_param_ct_get(cmd))) {
    variable_def_t        def;
    variable_def_member_t mbr;
    value_t               old_val;
    
    old_val = params[ix];
    params[ix] = val;
    def = cmd_branch_callable_def_get(cmd_brproc_get(cmd));
    for (mbr = variable_def_member_get(def);
         mbr && ix;
         mbr = variable_def_member_link_get(mbr), ix--)
      ;
    if (variable_def_flag_test(variable_def_member_def_get(mbr),
          VARIABLE_DEF_FLAG_IN)) {
      value_use_ct_bump(val, CTR_BUMP_INCR);
      value_use_ct_bump(old_val, CTR_BUMP_DECR);
    }
    if (variable_def_flag_test(variable_def_member_def_get(mbr),
          VARIABLE_DEF_FLAG_OUT)) {
      value_assign_ct_bump(val, CTR_BUMP_INCR);
      value_assign_ct_bump(old_val, CTR_BUMP_DECR);
    }
    value_lock(val);
    value_release(old_val);
  }
}

void cmd_brparam_remove(cmd_t cmd, size_t ix)
{
  value_t *params;
  size_t   ct;
  size_t   ii;

  if (CMD_TYPE_BRANCH != cmd_type_get(cmd)) {
    return;
  }
  params = cmd_brproc_params_get(cmd);
  ct     = cmd_brproc_param_ct_get(cmd);
  if (!params || (ix >= ct)) {
    return;
  }
  if (params[ix]) {
    value_release(params[ix]);
  }
  for (ii = ix; (ii + 1) < ct; ii++) {
    params[ii] = params[ii + 1];
  }
  params[ct - 1] = VALUE_NONE;
}

value_t cmd_brproc_param_get(const cmd_t cmd, size_t ix)
{
  value_t *params;

  params = cmd_brproc_params_get(cmd);
  return (params && (ix < cmd_brproc_param_ct_get(cmd))) 
    ? params[ix]
    : VALUE_NONE;
}


/*
 * U3: the open-array pair list attached to a CALL command.
 *
 * The list is call-site state, not compiler-wide state: a pair is recorded
 * in pass 1, captured after placement, and read by the call-site descriptor
 * store in pass 2 -- everything through the CALL that owns it.  A list miss
 * is not an error: most calls have no open-array actuals.
 */
cmd_branch_pair_t *cmd_brpairs_get(const cmd_t cmd)
{
  struct cmd_ *ptr;

  ptr = cmd_element_seek(cmd, BOOLEAN_FALSE);
  return (ptr && (CMD_TYPE_BRANCH == cmd_type_get(cmd)))
    ? ptr->u.br.pairs
    : 0;
}

size_t cmd_brpairs_ct_get(const cmd_t cmd)
{
  struct cmd_ *ptr;

  ptr = cmd_element_seek(cmd, BOOLEAN_FALSE);
  return (ptr && (CMD_TYPE_BRANCH == cmd_type_get(cmd)))
    ? ptr->u.br.pair_ct
    : 0;
}

cmd_branch_pair_t *cmd_brpair_find(const cmd_t cmd, variable_t actual,
    variable_t formal)
{
  cmd_branch_pair_t *pairs;
  size_t             ii;

  pairs = cmd_brpairs_get(cmd);
  if (!pairs) {
    return 0;
  }
  for (ii = 0; ii < cmd_brpairs_ct_get(cmd); ii++) {
    if ((pairs[ii].actual == actual) && (pairs[ii].formal == formal)) {
      return &pairs[ii];
    }
  }
  return 0;
}

boolean_t cmd_brpair_add(cmd_t cmd, variable_t actual, variable_t formal,
    flag_t flags)
{
  struct cmd_ *ptr;
  cmd_branch_pair_t *tmp;
  size_t             resize;
  size_t             ii;

  if ((CMD_TYPE_BRANCH != cmd_type_get(cmd))
      || !actual || !formal || (VARIABLE_NONE == actual)
      || (VARIABLE_NONE == formal)) {
    return BOOLEAN_TRUE; /* nothing to attach */
  }
  ptr = cmd_element_seek(cmd, BOOLEAN_TRUE);
  if (!ptr) {
    return BOOLEAN_FALSE;
  }
  for (ii = 0; ii < ptr->u.br.pair_ct; ii++) {
    if ((ptr->u.br.pairs[ii].actual == actual)
        && (ptr->u.br.pairs[ii].formal == formal)) {
      ptr->u.br.pairs[ii].flags |= flags;
      return BOOLEAN_TRUE;
    }
  }
  if (ptr->u.br.pair_ct == ptr->u.br.pair_alloc) {
    resize = ptr->u.br.pair_alloc ? 2 * ptr->u.br.pair_alloc : 4;
    tmp = REALLOC(ptr->u.br.pairs, resize * sizeof(*tmp));
    if (!tmp) {
      return BOOLEAN_FALSE;
    }
    ptr->u.br.pairs      = tmp;
    ptr->u.br.pair_alloc = resize;
  }
  tmp = &ptr->u.br.pairs[ptr->u.br.pair_ct++];
  tmp->actual     = actual;
  tmp->formal     = formal;
  tmp->flags      = flags;
  tmp->chunk_ct   = 0;
  tmp->chain_src  = VARIABLE_NONE;
  tmp->chain_sz   = 0;
  for (ii = 0; ii < CMD_BRANCH_PAIR_CHUNK_MAX; ii++) {
    tmp->chunk_sz[ii]   = 0;
    tmp->chunk_base[ii] = 0;
  }
  return BOOLEAN_TRUE;
}

void cmd_brpair_drop_last(cmd_t cmd)
{
  struct cmd_ *ptr;

  ptr = cmd_element_seek(cmd, BOOLEAN_TRUE);
  if (ptr && (CMD_TYPE_BRANCH == cmd_type_get(cmd)) && ptr->u.br.pair_ct) {
    ptr->u.br.pair_ct--;
  }
}
