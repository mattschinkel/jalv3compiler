/**********************************************************
 **
 ** jal_proc.c : JAL proc parsing
 **
 ** Copyright (c) 2005, Kyle A. York
 **               2021..2021, Rob Jansen
 **
 ** All rights reserved
 **
 ** Original Authors: Kyle A. York, Rob Jansen
 ** Author: Matthew Schinkel, 2026
 ** Changes: fork extensions (heavy rework)
 **
 ***********************************************************/
#include <errno.h>
#include <string.h>
#include <assert.h>
#include "../libutils/mem.h"
#include "../libcore/cmd_brch.h"
#include "../libcore/cmd_op.h"
#include "../libcore/pf_msg.h"
#include "../libcore/pf_cmd.h"
#include "../libcore/pfile.h"
#include "../libcore/pf_expr.h"
#include "../libcore/pf_proc.h"
#include "../libcore/pf_procd.h"
#include "../libcore/vardef.h"
#include "../libcore/byref_tag.h"
#include "../libcore/task_alg.h"
#include "../libpic12/pic.h"
#include "jal_vdef.h"
#include "jal_blck.h"
#include "jal_tokn.h"
#include "jal_build.h"
#include "jal_expr.h"
#include "jal_proc.h"
#include "jal_string.h"
#include "jal_error.h"

/* ===================== optional parameters (2026-10-07) =====================
 * `procedure p(byte in x, optional word in y default 500) is ...`
 * The default is a constant expression typed by the formal's def; open
 * arrays may default to a string literal (or brace const list), stored
 * materialized once.  Calls with omitted trailing arguments are filled
 * CALLER-SIDE in jal_parse_call from this registry -- the marshalling
 * path sees an ordinary full-arity call (zero codegen change).
 *
 * Defaults are indexed by the proc_def MEMBER position (parms index at
 * the call site): registration resolves each declared param's member by
 * tag match, so the function-return slot and hidden _<name>_count /
 * _<name>_tag members need no special casing at fill time.  Direct calls only --
 * pointer-called procs keep the full-arity rule (signatures carry no
 * defaults). */
typedef struct jal_opt_default_ {
  variable_def_t           fn_def;
  value_t                 *defs;      /* [params_ct] by DECLARED ordinal */
  size_t                   params_ct;
  value_t                 *by_member; /* resolved lazily at first call */
  size_t                   member_ct;
  struct jal_opt_default_ *link;
} jal_opt_default_t;

static jal_opt_default_t *jal_opt_defaults;

/* byref scalar-view alias counter (reset between compiles: the alias name
 * must be deterministic for the two-compiles A4 gate) */
static unsigned long jal_byref_view_seq;

void jal_proc_state_reset(void)
{
  jal_byref_view_seq = 0;
}

static jal_opt_default_t *jal_opt_default_find(variable_def_t fn_def)
{
  jal_opt_default_t *entry;

  for (entry = jal_opt_defaults; entry; entry = entry->link) {
    if (entry->fn_def == fn_def) {
      return entry;
    }
  }
  return 0;
}

/* Resolve declared-param ordinals to member indices at FIRST CALL, when
 * the function def is final (the return slot is inserted at member 0
 * AFTER the parameter list parses, so declaration-time indexing is off
 * by one).  The hidden-member rule mirrors the argument loop's detection
 * exactly: an open-array formal's [_<name>_count, pointer] pair, and a
 * byref formal's [_<name>_count, _<name>_tag, pointer] triple. */
static void jal_opt_default_resolve(pfile_t *pf, jal_opt_default_t *entry)
{
  variable_def_member_t mbr;
  size_t                member_ct;
  size_t                midx;
  size_t                ordinal;

  if (entry->by_member) {
    return;
  }
  member_ct = 0;
  for (mbr = variable_def_member_get(entry->fn_def); mbr;
      mbr = variable_def_member_link_get(mbr)) {
    member_ct++;
  }
  entry->by_member = CALLOC(member_ct, sizeof(*entry->by_member));
  entry->member_ct = member_ct;
  if (!entry->by_member) {
    pfile_log_syserr(pf, ENOMEM);
    return;
  }
  mbr = variable_def_member_link_get(variable_def_member_get(entry->fn_def));
  midx    = 1;    /* member 0 is the return/placeholder slot */
  ordinal = 0;
  while (mbr && (ordinal < entry->params_ct)) {
    variable_def_member_t nxt;
    variable_def_member_t nxt2;
    const char           *mtag;

    nxt  = variable_def_member_link_get(mbr);
    nxt2 = nxt ? variable_def_member_link_get(nxt) : 0;
    mtag = nxt ? variable_def_member_tag_get(nxt) : 0;
    if ((VARIABLE_DEF_TYPE_INTEGER
          == variable_def_type_get(variable_def_member_def_get(mbr)))
        && nxt && nxt2 && mtag && (strlen(mtag) > 4)
        && !strcmp(mtag + strlen(mtag) - 4, "_tag")
        && (VARIABLE_DEF_TYPE_INTEGER
          == variable_def_type_get(variable_def_member_def_get(nxt)))
        && (VARIABLE_DEF_TYPE_POINTER
          == variable_def_type_get(variable_def_member_def_get(nxt2)))) {
      /* a byref formal's [_count, _tag, pointer] triple: no default (the
       * declaration rejects optional byref), so only skip its members */
      ordinal += 1;
      midx    += 3;
      mbr      = nxt2;
    } else if (nxt
        && (VARIABLE_DEF_TYPE_INTEGER
          == variable_def_type_get(variable_def_member_def_get(mbr)))
        && (VARIABLE_DEF_TYPE_POINTER
          == variable_def_type_get(variable_def_member_def_get(nxt)))) {
      /* hidden count for the open-array param -- member order is
       * [_<name>_count, pointer] (the argument loop fills parms[ii-1]
       * for a present actual), so the count comes FIRST; a byref formal
       * adds _<name>_tag after the count (handled above) */
      if (entry->defs[ordinal]) {
        value_t ctv;

        ctv = pfile_constant_get(pf, value_ct_get(entry->defs[ordinal]),
            VARIABLE_DEF_NONE);
        if (ctv) {
          value_lock(ctv);
          entry->by_member[midx] = ctv;
        }
        value_lock(entry->defs[ordinal]);
        entry->by_member[midx + 1] = entry->defs[ordinal];
      }
      ordinal += 1;
      midx    += 2;
      mbr      = variable_def_member_link_get(nxt);
    } else {
      if (entry->defs[ordinal]) {
        value_t dv;

        dv = entry->defs[ordinal];
        /* DYNAMIC-string formal: the raw const-literal default would be
         * read AS a heap handle by the callee (COUNT = const-table
         * bytes). Stage it once into a compiler string cell and
         * register the cell -- every omitted call passes a real
         * handle ("materialized once", like open-array defaults). */
        if (variable_def_flag_test(variable_def_member_def_get(mbr),
            VARIABLE_DEF_FLAG_STRING)
            && variable_def_flag_test(variable_def_member_def_get(mbr),
              VARIABLE_DEF_FLAG_STRING_DYNAMIC)
            && !jal_string_is_dynamic(dv)
            && jal_string_is_source(dv)) {
          value_t cell = jal_string_stage_source_cell(pf, dv);

          if (cell) {
            dv = cell;
          }
        }
        value_lock(dv);
        entry->by_member[midx] = dv;
      }
      ordinal += 1;
      midx    += 1;
      mbr      = nxt;
    }
  }
}

/* register per-param defaults (defs[i], VALUE_NONE = required) against
 * the assembled proc_def; ownership of each non-NONE def value passes
 * to the registry (member indices resolve lazily at first call) */
static void jal_opt_default_register(pfile_t *pf, variable_def_t proc_def,
  value_t *defs, size_t param_ct)
{
  jal_opt_default_t *entry;
  size_t             ii;

  if (jal_opt_default_find(proc_def)) {
    for (ii = 0; ii < param_ct; ii++) {
      value_release(defs[ii]);
    }
    return;
  }
  entry = MALLOC(sizeof(*entry));
  if (!entry) {
    pfile_log_syserr(pf, ENOMEM);
    for (ii = 0; ii < param_ct; ii++) {
      value_release(defs[ii]);
    }
    return;
  }
  entry->fn_def     = proc_def;
  entry->params_ct  = param_ct;
  entry->by_member  = 0;
  entry->member_ct  = 0;
  entry->defs       = defs;   /* ownership passes */
  entry->link       = jal_opt_defaults;
  jal_opt_defaults  = entry;
}

/* give a clone def the original's optional-parameter defaults: the clone's
 * member layout differs only by the dropped masked count slots, and the
 * resolver walks the clone def to map declared ordinals to members */
static void jal_opt_default_clone(pfile_t *pf, variable_def_t clone_def,
  variable_def_t orig_def)
{
  jal_opt_default_t *src;
  jal_opt_default_t *dst;
  size_t             ii;

  if (!clone_def || (VARIABLE_DEF_NONE == clone_def)
      || !orig_def || (VARIABLE_DEF_NONE == orig_def)) {
    return;
  }
  src = jal_opt_default_find(orig_def);
  if (!src || jal_opt_default_find(clone_def)) {
    return;
  }
  dst = CALLOC(1, sizeof(*dst));
  if (!dst) {
    pfile_log_syserr(pf, ENOMEM);
    return;
  }
  dst->fn_def    = clone_def;
  dst->params_ct = src->params_ct;
  dst->defs      = CALLOC(dst->params_ct ? dst->params_ct : 1,
      sizeof(*dst->defs));
  if (!dst->defs) {
    FREE(dst);
    pfile_log_syserr(pf, ENOMEM);
    return;
  }
  for (ii = 0; ii < dst->params_ct; ii++) {
    dst->defs[ii] = src->defs[ii];
    if (dst->defs[ii]) {
      value_lock(dst->defs[ii]);
    }
  }
  dst->by_member   = 0;
  dst->member_ct   = 0;
  dst->link        = jal_opt_defaults;
  jal_opt_defaults = dst;
}

/* Formal is a data pointer (not a procedure/function pointer). */
static boolean_t jal_formal_def_is_data_pointer_non_callable(
  variable_def_t def)
{
  variable_def_member_t pm;
  variable_def_t        inner;

  if (!def || VARIABLE_DEF_TYPE_POINTER != variable_def_type_get(def)) {
    return BOOLEAN_FALSE;
  }  pm = variable_def_member_get(def);
  inner = pm ? variable_def_member_def_get(pm) : VARIABLE_DEF_NONE;
  if (!inner) {
    return BOOLEAN_FALSE;
  }
  return VARIABLE_DEF_TYPE_FUNCTION != variable_def_type_get(inner);
}

/*
 * PROCEDURE name [( type [volatile] [in] [out] name [ = expr ] ) IS ... 
 *   END PROCEDURE
 * TASK name [( [type [volatile] in name[,...]] ) IS ... 
 *   END TASK
 * FUNCTION name [( type [volatile] [in] [out] name [ = expr ] ) RETURN type 
 *   IS ... END FUNCTION
 */    

/* allocate a function reference, return type is ret,
 * parameter type is parm */
static variable_def_t jal_variable_fn_def_alloc(pfile_t *pf,
  variable_def_t ret, variable_def_t parm, flag_t fn_flags)
{
  variable_def_t base;
  variable_def_t def;

  base = variable_def_alloc(0, VARIABLE_DEF_TYPE_POINTER,
      VARIABLE_DEF_FLAG_IN, pfile_pointer_width_get(pf));
  def  = variable_def_alloc(0, VARIABLE_DEF_TYPE_FUNCTION, fn_flags, 0);
  variable_def_member_add(base, 0, def, 1);
  if (ret) {
    ret = variable_def_flags_change(ret, VARIABLE_DEF_FLAG_OUT);
  }
  variable_def_member_add(def, 0, ret, 1);
  if (parm) {
    parm = variable_def_flags_change(parm, 
      (variable_def_flags_get_all(parm) & ~VARIABLE_DEF_FLAG_OUT)
      | VARIABLE_DEF_FLAG_IN);
    variable_def_member_add(def, 0, parm, 1);
  }
  return base;
}

void jal_parse_formal_parameter_list_after_open_paren(pfile_t *pf,
  const pfile_pos_t *statement_start,
  variable_def_t proc_def,
  jal_parse_proc_type type,
  variable_t **params,
  size_t *params_ct,
  size_t *params_alloc,
  boolean_t formal_name_optional,
  boolean_t allow_optional)
{
  unsigned formal_anon_idx;
  value_t *opt_defs;
  size_t   opt_alloc;

  formal_anon_idx = 0;
  opt_defs = 0;
  opt_alloc = 0;
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, ")")) {
    pf_token_get(pf, PF_TOKEN_NEXT);
    if (opt_defs) {
      FREE(opt_defs);
    }
    return;
  } else {
    boolean_t is_first;
    boolean_t seen_optional;

    is_first = BOOLEAN_TRUE;
    seen_optional = BOOLEAN_FALSE;
    do {
      variable_t var;
      flag_t     flags;
      boolean_t  is_optional;

      if (is_first) {
        is_first = BOOLEAN_FALSE;
      } else {
        pf_token_get(pf, PF_TOKEN_NEXT);
      }
      /* `optional` is a contextual keyword in param-list position only;
       * pseudo-variable routines ('get/'put) and other non-user forms
       * must not carry defaults (user rule 2026-10-07) */
      is_optional = BOOLEAN_FALSE;
      if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "optional")) {
        is_optional = BOOLEAN_TRUE;
        pf_token_get(pf, PF_TOKEN_NEXT);
        if (!allow_optional) {
          pfile_log(pf, PFILE_LOG_ERR,
              "optional parameters are not allowed here");
        }
      }
      if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "volatile")) {
        flags = VARIABLE_DEF_FLAG_VOLATILE;
        pf_token_get(pf, PF_TOKEN_NEXT);
      } else {
        flags = VARIABLE_DEF_FLAG_NONE;
      }
      if (!is_optional
          && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "optional")) {
        /* also accept volatile-then-optional ordering */
        is_optional = BOOLEAN_TRUE;
        pf_token_get(pf, PF_TOKEN_NEXT);
        if (!allow_optional) {
          pfile_log(pf, PFILE_LOG_ERR,
              "optional parameters are not allowed here");
        }
      }
      if (!is_optional && seen_optional) {
        pfile_log(pf, PFILE_LOG_ERR,
            "optional parameters must come after all required parameters");
      }
      if (is_optional) {
        seen_optional = BOOLEAN_TRUE;
      }
      var = VARIABLE_NONE;
      jal_parse_var_common(pf, statement_start, &var, flags,
          formal_name_optional,
          (formal_name_optional ? &formal_anon_idx : 0));
      if (is_optional && variable_dflag_test(var, VARIABLE_DEF_FLAG_BYREF)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "byref parameters cannot be optional");
      }
      if (formal_name_optional
          && variable_dflag_test(var, VARIABLE_DEF_FLAG_BYREF)) {
        /* the pointer-call path has no hidden count/tag marshalling */
        pfile_log(pf, PFILE_LOG_ERR,
            "byref parameters are not supported in function-pointer signatures");
      }
      {
        value_t dval;

        dval = VALUE_NONE;
        if (is_optional) {
          variable_def_t pdef;

          pdef = variable_def_get(var);
          if (variable_dflag_test(var, VARIABLE_DEF_FLAG_OUT)) {
            pfile_log(pf, PFILE_LOG_ERR,
              "default is only allowed on IN parameters");
          }
          if (!pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE,
              "default")) {
            pfile_log(pf, PFILE_LOG_ERR,
              "default expected after optional parameter");
          } else {
            pf_token_get(pf, PF_TOKEN_NEXT);
            dval = jal_parse_expr(pf);
            if (!dval || !value_is_const(dval)) {
              pfile_log(pf, PFILE_LOG_ERR,
                "default must be a constant expression");
              value_release(dval);
              dval = VALUE_NONE;
            } else if ((VARIABLE_DEF_TYPE_POINTER
                  == variable_def_type_get(pdef))
                || (VARIABLE_DEF_TYPE_ARRAY
                  == variable_def_type_get(pdef))) {
              /* open-array formal (still an ARRAY def here -- the
               * pointer+hidden-count rewrite happens after this check):
               * the default is the materialized literal (string or
               * brace const list); member defs must match like an
               * array-to-pointer actual */
              if (!value_is_array(dval)
                  || !variable_def_is_same(
                      variable_def_member_def_get(
                        variable_def_member_get(pdef)),
                      variable_def_member_def_get(
                        variable_def_member_get(value_def_get(dval))))) {
                pfile_log(pf, PFILE_LOG_ERR,
                  "default for an open-array parameter must be a"
                  " string or constant list of matching elements");
                value_release(dval);
                dval = VALUE_NONE;
              }
            } else if ((VARIABLE_DEF_TYPE_INTEGER
                  == variable_def_type_get(pdef))
                || (VARIABLE_DEF_TYPE_BOOLEAN
                  == variable_def_type_get(pdef))
                || (VARIABLE_DEF_TYPE_FLOAT
                  == variable_def_type_get(pdef))) {
              /* scalar: typed by the formal's def (range + conversion
               * diagnostics ride the existing machinery) */
              if (!value_is_number(dval)
                  || (value_is_array(dval))) {
                pfile_log(pf, PFILE_LOG_ERR,
                  "type mismatch in default value");
                value_release(dval);
                dval = VALUE_NONE;
              } else {
                value_def_set(dval, variable_def_dup(pdef));
              }
            } else {
              pfile_log(pf, PFILE_LOG_ERR,
                "optional parameters must be numeric or open arrays");
              value_release(dval);
              dval = VALUE_NONE;
            }
          }
        }
        /* keep defaults aligned with params[] (own growth mirroring the
         * params array below; entries below *params_ct stay intact) */
        if (!opt_defs) {
          opt_defs = MALLOC(sizeof(*opt_defs) * 16);
          if (opt_defs) {
            size_t zz;

            for (zz = 0; zz < 16; zz++) {
              opt_defs[zz] = VALUE_NONE;
            }
            opt_alloc = 16;
          }
        }
        if (opt_defs && ((*params_ct) + 1 > opt_alloc)) {
          void  *tmp;
          size_t grow;

          grow = opt_alloc * 2;
          tmp = REALLOC(opt_defs, sizeof(*opt_defs) * grow);
          if (tmp) {
            size_t zz;

            opt_defs = tmp;
            for (zz = opt_alloc; zz < grow; zz++) {
              opt_defs[zz] = VALUE_NONE;
            }
            opt_alloc = grow;
          }
        }
        if (opt_defs && ((*params_ct) < opt_alloc)) {
          opt_defs[*params_ct] = dval;
        } else if (dval) {
          value_release(dval);
        }
      }
      if ((JAL_PARSE_TASK == type)
          && variable_dflag_test(var, VARIABLE_DEF_FLAG_OUT)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "OUT parameters are not allowed for TASKs");
      }
      if (variable_dflag_test(var, VARIABLE_DEF_FLAG_VOLATILE)
          && !variable_master_get(var)
          && !variable_is_pointer(var)) {
        /* this is really a function call or two */
        char *vname;
        char *vname_ptr;

        vname = MALLOC(strlen(variable_name_get(var)) + 6);
        if (!vname) {
          pfile_log_syserr(pf, ENOMEM);
        } else {
          sprintf(vname, "_%s", variable_name_get(var));
          vname_ptr = vname + strlen(vname);
          if (variable_dflag_test(var, VARIABLE_DEF_FLAG_IN)) {
            /* change the name to: '_*_get', type = function,
             * return type = variable type, parameters = none
             * keep the OUT flag to let the caller know it needs
             * an OUT also */
            strcpy(vname_ptr, "_get");
            variable_def_member_add(
              proc_def, 
              vname, 
              jal_variable_fn_def_alloc(
                pf, 
                variable_def_get(var),
                VARIABLE_DEF_NONE, 
                VARIABLE_DEF_FLAG_IN
                | (variable_dflag_test(var, VARIABLE_DEF_FLAG_OUT)
                   ? VARIABLE_DEF_FLAG_OUT : 0)), 
              1);
          }
          if (variable_dflag_test(var, VARIABLE_DEF_FLAG_OUT)) {
            /* change the name to: '_*_put', type = function,
             * return type = none, parameters = variable type */
            strcpy(vname_ptr, "_put");
            variable_def_member_add(
              proc_def, 
              vname, 
              jal_variable_fn_def_alloc(
                pf, 
                VARIABLE_DEF_NONE, 
                variable_def_get(var), 
                VARIABLE_DEF_FLAG_OUT),
              1);
          }
          FREE(vname);
        }
      } else {
        /* if this is a variable with infinite (aka, no) dimension
         * turn it into a pointer; add the _name_count so the COUNT()
         * operator will work as expected
         */
        if (variable_is_array(var)
            && ((variable_sz_t) -1 == variable_def_member_ct_get(
                variable_def_member_get(variable_def_get(var))))
            && variable_def_flag_test(variable_def_get(var),
                 VARIABLE_DEF_FLAG_OUT)) {
          variable_def_t elem;

          elem = variable_def_member_def_get(
            variable_def_member_get(variable_def_get(var)));
          if (elem && variable_def_flag_test(elem, VARIABLE_DEF_FLAG_BIT)) {
            /* an OPEN bit-array formal is a pointer to the actual's packed
             * bits; the call-site normalize copy can hand reads over, but
             * the callee's writes are never copied back (a fixed-size
             * `bit in out x[N]` formal is a real array and does copy) */
            pfile_log(pf, PFILE_LOG_ERR,
              "an open `bit` array parameter cannot be `out` or `in out`: "
              "its writes would not be copied back (give it a fixed size)");
          }
        }
        if (variable_dflag_test(var, VARIABLE_DEF_FLAG_BYREF)
            || (variable_is_array(var) 
              && ((variable_sz_t) -1 == variable_def_member_ct_get(
                  variable_def_member_get(
                    variable_def_get(var)
                    )
                  )
                )
              )) {
          variable_def_t vdef;

          if (variable_is_array(var)) {
            char *vname;

            vname = MALLOC(strlen(variable_name_get(var)) + 8);
            if (!vname) {
              pfile_log_syserr(pf, ENOMEM);
            } else {
              sprintf(vname, "_%s_count", variable_name_get(var));
              variable_def_member_add(proc_def, vname,
                variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
                  VARIABLE_DEF_FLAG_IN, 2), 1);
              FREE(vname);
            }
            if (variable_dflag_test(var, VARIABLE_DEF_FLAG_BYREF)) {
              /* hidden type tag, passed right after the count: 0 byte,
               * 1 word, 2 dword, 3 string, 4 array, 5 pointer (6/7
               * reserved).  The `_is_*` predicates read this member. */
              vname = MALLOC(strlen(variable_name_get(var)) + 6);
              if (!vname) {
                pfile_log_syserr(pf, ENOMEM);
              } else {
                sprintf(vname, "_%s_tag", variable_name_get(var));
                variable_def_member_add(proc_def, vname,
                  variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
                    VARIABLE_DEF_FLAG_IN, 1), 1);
                FREE(vname);
              }
            }
          }
          vdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_POINTER,
              variable_def_flags_get_all(variable_def_get(var))
                | (variable_is_array(var)
                    ? VARIABLE_DEF_FLAG_OPENARRAY : 0), 
              pfile_pointer_width_get(pf));
          if (variable_is_array(var)) {
            variable_def_member_add(vdef,
                0, /* no tag */
                variable_def_dup(
                  variable_def_member_def_get(
                    variable_def_member_get(
                      variable_def_get(var)))),
                1);
          } else {
            variable_def_member_add(vdef,
                0, /* no tag */
                variable_def_dup(
                  variable_def_get(var)),
                1);
          }
          variable_def_set(var, vdef);
        }
        variable_def_member_add(proc_def, variable_name_get(var),
          variable_def_get(var), 1);
      }
      if (*params_ct == *params_alloc) {
        void  *tmp;
        size_t newalloc;

        newalloc = (*params_alloc) ? 2 * (*params_alloc) : 16;

        tmp = REALLOC(*params, sizeof(**params) * newalloc);
        if (tmp) {
          *params = tmp;
          *params_alloc = newalloc;
        } else {
          pfile_log_syserr(pf, ENOMEM);
        }
      }
      if (*params_ct < *params_alloc) {
        (*params)[*params_ct] = var;
      } else {
        variable_release(var);
      }
      (*params_ct)++;
    } while (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, ","));
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
      pf_token_get(pf, PF_TOKEN_NEXT);
    }
    if (opt_defs && *params_ct) {
      jal_opt_default_register(pf, proc_def, opt_defs, *params_ct);
    } else if (opt_defs) {
      FREE(opt_defs);
    }
  }
}

/* ---- string-flavored clone (docs/investigations/string_clone_design_20261105.md)
 *
 * The body currently being parsed, for the clone guards: include, pragma
 * and nested routine statements inside a body mark it uncloneable, because
 * the re-parse would re-include / re-configure / re-declare. */
static pfile_proc_t *jal_body_owner;

void jal_proc_body_guard_note(pfile_t *pf)
{
  UNUSED(pf);
  if (jal_body_owner && (PFILE_PROC_NONE != jal_body_owner)) {
    jal_body_owner->clone_blocked = BOOLEAN_TRUE;
  }
}

/* a clone variant is keyed by the set of open-array formals re-flavoured as
 * string handles: bit n names member n of the procedure definition */
#define JAL_PROC_STRCLONE_MASK_BITS (8 * sizeof(size_t))

static boolean_t jal_proc_strclone_mask_test(size_t mask, size_t bit)
{
  if (bit >= JAL_PROC_STRCLONE_MASK_BITS) {
    return BOOLEAN_FALSE;
  }
  return (mask & ((size_t) 1 << bit)) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* is member IDX of the procedure's def a BYREF formal's pointer?  (used by
 * the call-site remap to drop the [_count, _tag] pair that precedes it) */
static boolean_t jal_proc_strclone_member_byref(pfile_proc_t *proc, size_t idx)
{
  variable_def_t       def;
  variable_def_member_t mbr;
  size_t               mi;

  if (!proc || (PFILE_PROC_NONE == proc)) {
    return BOOLEAN_FALSE;
  }
  def = pfile_proc_def_get(proc);
  for (mbr = variable_def_member_get(def), mi = 0; mbr;
       mbr = variable_def_member_link_get(mbr), mi++) {
    variable_def_t mdef;

    if (mi != idx) {
      continue;
    }
    mdef = variable_def_member_def_get(mbr);
    return (mdef && variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_BYREF))
      ? BOOLEAN_TRUE : BOOLEAN_FALSE;
  }
  return BOOLEAN_FALSE;
}

/* may ORIG be DUPLICATED as a string-flavored clone at all?  (a
 * forward/bodyless procedure, a guarded body, a task/reentrant/indirect
 * callee cannot be.  The body must exist: LABEL_FLAG_DEFINED is set by
 * pfile_proc_define when the body parse begins, which is the real
 * precondition the retired re-parse's body_pos_valid stood in for.  The
 * plan's literal `pfile_proc_block_ct_get(orig) > 0` is not usable: the
 * block count is only generated by the -dump code, so it reads 0 in a
 * normal compile. */
static boolean_t jal_proc_strclone_eligible(pfile_proc_t *orig)
{
  const char *why;
  boolean_t   ok;

  why = 0;
  ok  = BOOLEAN_FALSE;
  if (!orig || (PFILE_PROC_NONE == orig)) {
    why = "none";
  } else if (!label_flag_test(pfile_proc_label_get(orig),
        LABEL_FLAG_DEFINED)) {
    why = "no-body";              /* forward declaration */
  } else if (orig->clone_blocked) {
    why = "guarded";
  } else if (pfile_proc_flag_test(orig, PFILE_PROC_FLAG_TASK)) {
    why = "task";
  } else if (pfile_proc_flag_test(orig, PFILE_PROC_FLAG_REENTRANT)) {
    why = "reentrant";
  } else if (pfile_proc_flag_test(orig, PFILE_PROC_FLAG_INDIRECT)) {
    why = "indirect";
  } else {
    ok = BOOLEAN_TRUE;
  }
  if (getenv("JALV2_PROC_ELIG")) {
    fprintf(stderr, "proc-elig: %s eligible=%u%s%s\n",
        (orig && (PFILE_PROC_NONE != orig) && pfile_proc_tag_get(orig))
          ? pfile_proc_tag_get(orig) : "?",
        (unsigned) ok, why ? " reason=" : "", why ? why : "");
  }
  return ok;
}

/* find or create the string-flavored clone (documented at the
 * definition) */
static pfile_proc_t *jal_proc_strclone_get(pfile_t *pf, pfile_proc_t *orig,
    size_t mask, boolean_t fixed, const variable_const_t *caps);

void jal_parse_procedure_common(pfile_t *pf, jal_parse_proc_type type,
  const pfile_pos_t *statement_start)
{
  size_t          sz;
  pfile_proc_t   *saved_body_owner;
  variable_def_t  return_def;  /* return value definition */
  variable_def_t  var_def;     /* for GET & PUT, this is the required def */
  variable_def_t  proc_def;    /* full procedure definition */
  char           *proc_name_buf;
  char           *proc_name_ptr;
  pfile_proc_t   *proc;
  size_t          params_ct;
  size_t          params_expected; /* for 'get & 'put */
  variable_t     *params;
  size_t          params_alloc;
  enum {
    PROC_USER, /* user defined procedure */
    PROC_GET,  /* GET procedure          */
    PROC_PUT   /* PUT procedure          */
  } proc_type;

  saved_body_owner = jal_body_owner;
  /* a routine declared INSIDE a body makes that body uncloneable (the
   * re-parse would re-declare it) */
  jal_proc_body_guard_note(pf);
  return_def      = VARIABLE_DEF_NONE;
  var_def         = VARIABLE_DEF_NONE;
  params_ct       = 0;
  params_expected = 0;
  params_alloc    = 0;
  params          = 0;

  proc_def = variable_def_alloc(0, VARIABLE_DEF_TYPE_FUNCTION, 0, 0);

  jal_identifier_is_reserved(pf);

  sz = strlen(pf_token_ptr_get(pf));
  proc_name_buf = MALLOC(sz + 8);
  if (!proc_name_buf) {
    pfile_log_syserr(pf, ENOMEM);
    proc_name_ptr = 0;
  } else {
    proc_name_buf[0] = '_';
    proc_name_buf[1] = '_';
    proc_name_ptr = proc_name_buf + 2;
    memcpy(proc_name_ptr, pf_token_ptr_get(pf), sz + 1);
  }
  pf_token_get(pf, PF_TOKEN_NEXT);
  if ((JAL_PARSE_TASK != type)
    && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "'")) {
    const char *expect;

    expect = 0;
    switch (type) {
      case JAL_PARSE_PROCEDURE: expect = "put"; break;
      case JAL_PARSE_FUNCTION:  expect = "get"; break;
      case JAL_PARSE_TASK:      break; /* cannot get here */
    }
    if (pf_token_is(pf, PF_TOKEN_NEXT, PFILE_LOG_ERR, expect)) {
      pfile_block_t *blk;
      variable_t     var;

      blk = pfile_proc_block_active_get(
        pfile_proc_active_get(pf));
      proc_type = (JAL_PARSE_PROCEDURE == type)
        ? PROC_PUT
        : PROC_GET;
      /* first look for a corresponding variable to find its definition */
      var = pfile_block_variable_find(blk, proc_name_ptr);
      if (var) {
        var_def = variable_def_get(var);
        if (VARIABLE_DEF_TYPE_ARRAY == variable_def_type_get(var_def)) {
          /* this is an array, so find out what type it *really* is */
          var_def = variable_def_member_def_get(
              variable_def_member_get(var_def));
          params_expected = (JAL_PARSE_PROCEDURE == type)
            ? 2 : 1;
        } else {
          params_expected = (JAL_PARSE_PROCEDURE == type)
            ? 1 : 0;
        }
        variable_release(var);
      } else {
        char *ptr;
        /* no variable, look for a corresponding _get or _put */
		/* RJ Put breakpoint here to see the name of the procedure for debugging. */
        ptr = proc_name_ptr + strlen(proc_name_ptr);
        memcpy(ptr, (JAL_PARSE_PROCEDURE == type) ? "_get" : "_put",
            (size_t) 5);
        proc_name_ptr[-1] = '_';
        proc = pfile_proc_find(pf, PFILE_LOG_NONE, proc_name_ptr - 1);
        if (proc) {
          variable_def_member_t mbr;

          /* mbr points to the return value */
          for (mbr = variable_def_member_get(pfile_proc_def_get(proc));
               variable_def_member_link_get(mbr);
               mbr = variable_def_member_link_get(mbr), params_expected++)
            ; /* empty body */
          params_expected--; /* ignore the return parameter */
          if (JAL_PARSE_PROCEDURE == type) {
            params_expected--;
          }
          if (PROC_GET == proc_type) {
            /* we need the definition of the last member
             * (the 1st member is the return value, members
             * after that are indices */
            var_def = variable_def_member_def_get(mbr);
          } else {
            var_def = pfile_proc_return_def_get(proc);
          }
        } else {
          params_expected = -1;
        }
        *ptr = 0;
      }
      {
        char *suffix_ptr;

        suffix_ptr = proc_name_ptr + strlen(proc_name_ptr);
        *suffix_ptr++ = '_';
        memcpy(suffix_ptr, expect, strlen(expect) + 1);
      }
      proc_name_ptr--;
      pf_token_get(pf, PF_TOKEN_NEXT);
    } else {
      proc_type     = PROC_USER;
      proc_name_ptr = 0;
    }
  } else {
    proc_type = PROC_USER;
  }
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "(")) {
    /* parse the parameters */
    pf_token_get(pf, PF_TOKEN_NEXT);
    jal_parse_formal_parameter_list_after_open_paren(pf, statement_start,
        proc_def, type, &params, &params_ct, &params_alloc, BOOLEAN_FALSE,
        (PROC_USER == proc_type));
  }
  if (JAL_PARSE_FUNCTION == type) {
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, "return")) {
      pf_token_get(pf, PF_TOKEN_NEXT);
      return_def = jal_vdef_get(pf, VARIABLE_DEF_FLAG_NONE);
      if (return_def) {
        /* Dup before flags_change: variable_def_flags_change detaches members from
         * its input def, which would hollow a shared named type (e.g. record). */
        return_def = variable_def_dup(return_def);
        if (return_def) {
          return_def = variable_def_flags_change(return_def,
            variable_def_flags_get_all(return_def) | VARIABLE_DEF_FLAG_OUT);
        }
        /* a pointer return must carry the platform pointer width (fat
         * pointers are wider than the nominal 2-byte "pointer" basetype);
         * the bare type has no pointee member to preserve */
        if (return_def
            && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(return_def))
            && (variable_def_sz_get(return_def) != pfile_pointer_width_get(pf))) {
          variable_def_t wide;

          wide = variable_def_alloc(0, VARIABLE_DEF_TYPE_POINTER,
              variable_def_flags_get_all(return_def),
              pfile_pointer_width_get(pf));
          if (wide) {
            variable_def_free(return_def);
            return_def = wide;
          }
        }
      }
    }
  }
  switch (proc_type) {
    case PROC_USER: 
      break;
    case PROC_GET:
      if ((size_t) -1 == params_expected) {
        if (params_ct < 2) {
          params_expected = params_ct;
        } else {
          pfile_log(pf, PFILE_LOG_ERR,
              "GET functions can have 0 or 1 parameters");
          params_expected = 0;
        }
      }
      if (0 == params_expected) {
        if (params_ct) {
          pfile_log(pf, PFILE_LOG_ERR, "no parameters expected");
        }
        if (var_def && !variable_def_is_same(return_def, var_def)) {
          pfile_log(pf, PFILE_LOG_ERR, "type mismatch");
        }
      } else if (1 == params_expected) {
        /* the first parameter must be IN only */
        variable_def_t ix_def;

        ix_def = variable_def_member_def_get(
          variable_def_member_get(proc_def));
        if (params_ct != params_expected) {
          pfile_log(pf, PFILE_LOG_ERR, "%lu parameters expected", 
              (ulong) params_expected);
        } else {
          if (VARIABLE_DEF_TYPE_INTEGER != variable_def_type_get(ix_def)) {
            pfile_log(pf, PFILE_LOG_ERR, "Index must be an integer");
          }
          if (!variable_def_flag_test(ix_def, VARIABLE_DEF_FLAG_IN)) {
            pfile_log(pf, PFILE_LOG_ERR, "Index must be an IN parameter");
          }
          if (variable_def_flag_test(ix_def, VARIABLE_DEF_FLAG_OUT)) {
            pfile_log(pf, PFILE_LOG_ERR, "Index must NOT be an OUT parameter");
          }
        }
        /* the return type must match */
        if (var_def && !variable_def_is_same(return_def, var_def)) {
          /*variable_def_member_def_get(variable_def_member_get(var_def)))) {*/
          pfile_log(pf, PFILE_LOG_ERR, "type mismatch");
        }
      } else {
        pfile_log(pf, PFILE_LOG_ERR, 
          "A GET function can have 0 or 1 parameters.");
      }
      break;
    case PROC_PUT:
      {
        variable_def_t        param_def;
        variable_def_member_t param_mbr;
        size_t                ct;

        if ((size_t) -1 == params_expected) {
          if (params_ct < 3) {
            params_expected = params_ct;
          } else {
            pfile_log(pf, PFILE_LOG_ERR, 
                "PUT procedures can have 1 or 2 parameters");
            params_expected = 1;
          }
        }
        param_mbr = variable_def_member_get(proc_def);
        param_def = variable_def_member_def_get(param_mbr);
        ct = params_ct;

        if (2 == ct) {
          /* the first member is the index. it must be IN only */
          if (VARIABLE_DEF_TYPE_INTEGER != variable_def_type_get(param_def)) {
            pfile_log(pf, PFILE_LOG_ERR, "Index must be an integer");
          }
          if (!variable_def_flag_test(param_def, VARIABLE_DEF_FLAG_IN)) {
            pfile_log(pf, PFILE_LOG_ERR, "Index must be IN");
          }
          if (variable_def_flag_test(param_def, VARIABLE_DEF_FLAG_OUT)) {
            pfile_log(pf, PFILE_LOG_ERR, "Index must *not* be OUT");
          }
          param_mbr = variable_def_member_link_get(param_mbr);
          param_def = variable_def_member_def_get(param_mbr);
          /* dereference var_def */
          ct--;
        }
        if (1 != ct) {
          pfile_log(pf, PFILE_LOG_ERR, 
            "PUT function require one or two parameters");
        } 
        if (var_def
          && !variable_def_is_same(var_def, param_def)) {
          pfile_log(pf, PFILE_LOG_ERR, "type mismatch");
        }
        if (!variable_def_flag_test(param_def, VARIABLE_DEF_FLAG_IN)) {
          pfile_log(pf, PFILE_LOG_ERR, "PUT requires an IN parameter");
        }
        if (variable_def_flag_test(param_def, VARIABLE_DEF_FLAG_OUT)) {
          pfile_log(pf, PFILE_LOG_ERR, "PUT parameter cannot be OUT");
        }
      }
      break;
  }
  /* add the return def */
  variable_def_member_insert(proc_def, 0, 0, return_def, 1);

  /* create the procedure */
  if (!proc_name_ptr) {
    proc = PFILE_PROC_NONE;
  } else {
    proc = pfile_proc_find(pf, PFILE_LOG_NONE, proc_name_ptr);
    if (proc) {
      if (!variable_def_is_same(proc_def, pfile_proc_def_get(proc))) {
        pfile_log(pf, PFILE_LOG_ERR, "function signature is different");
      }
    } else {
      boolean_t      proc_created;
      pfile_block_t *root_blk;
      variable_t     sh;
      variable_t     m;
      pfile_proc_t    *pfrom;

      proc = PFILE_PROC_NONE;
      proc_created = BOOLEAN_FALSE;
      root_blk = pfile_proc_block_active_get(pfile_proc_active_get(pf));
      sh = pfile_block_variable_find_shallow(root_blk, proc_name_ptr);
      if (sh && variable_is_alias(sh)) {
        m = variable_master_get(sh);
        while (m && variable_is_alias(m)) {
          m = variable_master_get(m);
        }
        if (m) {
          pfrom = variable_proc_get(m);
          if (pfrom) {
            if (variable_def_is_same(proc_def, pfile_proc_def_get(pfrom))) {
              variable_t bind;

              pfile_block_variable_remove(root_blk, sh);
              variable_release(sh);
              bind = VARIABLE_NONE;
              if (RESULT_OK == pfile_variable_alloc(pf,
                  PFILE_VARIABLE_ALLOC_LOCAL, proc_name_ptr,
                  pfile_proc_def_get(pfrom), VARIABLE_NONE, &bind)) {
                variable_proc_set(bind, pfrom);
                variable_release(bind);
                proc = pfrom;
              } else {
                pfile_log_syserr(pf, ENOMEM);
              }
            } else {
              pfile_log(pf, PFILE_LOG_ERR,
                "procedure does not match forward declaration");
              variable_release(sh);
            }
          } else {
            variable_release(sh);
          }
        } else {
          variable_release(sh);
        }
      } else if (sh) {
        variable_release(sh);
      }
      if (!proc) {
        proc = pfile_proc_create(pf, proc_name_ptr, proc_def);
        proc_created = BOOLEAN_TRUE;
      }
      if (proc_created && (JAL_PARSE_TASK == type)) {
        pfile_proc_flag_set(proc, PFILE_PROC_FLAG_TASK);
      }
      
      /* For pseudo variables (procedures with ' syntax), also create variable entries */
      if ((PROC_GET == proc_type) || (PROC_PUT == proc_type)) {
        char *base_name;
        char *var_name_buf;
        pfile_block_t *blk;
        variable_t existing_var;
        variable_def_t pseudo_def;
        variable_t pseudo_var;
        result_t rc;
        
        /* Create variables with the names that jal_value_find expects */
        base_name = proc_name_ptr + 2; /* Skip the "__" prefix */
        var_name_buf = MALLOC(strlen(base_name) + 10);
        
        if (var_name_buf) {
          /* Create the quote syntax variable name */
          sprintf(var_name_buf, "%s%s", base_name, 
                (PROC_GET == proc_type) ? "'get" : "'put");
          
          /* Check if variable already exists */
          blk = pfile_proc_block_active_get(pfile_proc_active_get(pf));
          existing_var = pfile_block_variable_find(blk, var_name_buf);
          if (VARIABLE_NONE == existing_var) {
            /* Create a variable that represents this pseudo variable */
            /* Use the same definition as the procedure */
            pseudo_def = pfile_proc_def_get(proc);
            if (pseudo_def != VARIABLE_DEF_NONE) {
              rc = pfile_variable_alloc(pf, 
                  PFILE_VARIABLE_ALLOC_LOCAL, var_name_buf, pseudo_def, 
                  VARIABLE_NONE, &pseudo_var);
              if (RESULT_OK == rc) {
                /* Store the procedure in the variable */
                variable_proc_set(pseudo_var, proc);
                variable_release(pseudo_var);
              }
            }
          }
          
          /* Also create the base variable name for the pseudo variable (only for GET) */
          if (PROC_GET == proc_type) {
            sprintf(var_name_buf, "%s", base_name);
            existing_var = pfile_block_variable_find(blk, var_name_buf);
            if (VARIABLE_NONE == existing_var) {
              /* Create a variable that represents the base pseudo variable */
              /* Use the same definition as the procedure */
              pseudo_def = pfile_proc_def_get(proc);
              if (pseudo_def != VARIABLE_DEF_NONE) {
                rc = pfile_variable_alloc(pf, 
                    PFILE_VARIABLE_ALLOC_LOCAL, var_name_buf, pseudo_def, 
                    VARIABLE_NONE, &pseudo_var);
                if (RESULT_OK == rc) {
                  /* Store the procedure in the variable */
                  variable_proc_set(pseudo_var, proc);
                  variable_release(pseudo_var);
                }
              }
            }
          }
          
          FREE(var_name_buf);
        }
      }
      
    }
  }
  FREE(proc_name_buf);
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "is")) {
    const char        *etype;
    label_t            proc_lbl;

    pf_token_get(pf, PF_TOKEN_NEXT);
    /* it looks like ``begin'' is optional if it follows ``is'' */
    if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "begin")) {
      pf_token_get(pf, PF_TOKEN_NEXT);
    }

    proc_lbl = pfile_proc_label_get(proc);

    if (proc) {
      /* from here to the body's end, an include/pragma/nested routine
       * inside it marks the body uncloneable (jal_proc_body_guard_note) */
      jal_body_owner = proc;
    }
    if (proc) {
      size_t ii;

      pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO,
          CMD_BRANCHCOND_NONE, pfile_proc_skip_label_get(proc), 
            VALUE_NONE, VALUE_NONE, 0);
      pfile_proc_enter(pf, pfile_proc_tag_get(proc));
      pfile_block_enter(pf);

      if (label_flag_test(proc_lbl, LABEL_FLAG_DEFINED)) {
        pfile_log(pf, PFILE_LOG_ERR, "function already defined");
      } else {
        label_flag_test(proc_lbl, LABEL_FLAG_DEFINED);
      }
      pfile_proc_define(proc, proc_def, pf);
      /* proc_define takes the proc_def and creates the necessary
       * variables from it. Unfortunately, proc_def doesn't contain
       * information about masters, or bases, so that is passed
       * in here. */
      for (ii = 0; (ii < params_ct) && (ii < params_alloc); ii++) {
        if (variable_master_get(params[ii])
          || (VARIABLE_BASE_UNKNOWN != variable_base_real_get(params[ii], 0))) {
          variable_t tmp;

          /* remember, proc[0] = return value */
          tmp = value_variable_get(pfile_proc_param_get(proc, ii+1));
          variable_bit_offset_set(tmp, variable_bit_offset_get(params[ii]));
          variable_base_set(tmp, variable_base_real_get(params[ii], 0), 0);
          variable_master_set(tmp, variable_master_get(params[ii]));
          if (variable_is_alias(params[ii])) {
            variable_flag_set(tmp, VARIABLE_FLAG_ALIAS);
          }
        }
      }
    }

    label_flag_set(pfile_proc_label_get(proc), LABEL_FLAG_DEFINED);
    /* the user's runtime error hook: its body reads _error_source and
     * _string_error, so those cells must exist before it is parsed */
    if (0 == strcmp(pfile_proc_tag_get(proc), JAL_ERROR_HOOK_NAME)) {
      jal_error_hook_prepare(pf);
    }
    /*pfile_emit_enter_cmd(pf);*/
    jal_block_process(pf, JAL_BLOCK_PROCESS_FLAG_NO_BLOCK);
    etype = "???";
    switch (type) {
      case JAL_PARSE_PROCEDURE: etype = "procedure"; break;
      case JAL_PARSE_FUNCTION:  etype = "function";  break;
      case JAL_PARSE_TASK:      etype = "task";      break;
    }
    if (!jal_parse_aborted(pf)) {
      if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, "end")
        && pf_token_is(pf, PF_TOKEN_NEXT, PFILE_LOG_ERR, etype)) {
        pf_token_get(pf, PF_TOKEN_NEXT);
      } else {
        jal_block_start_show(pf, etype, statement_start);
      }
    }
    if (proc) {
      pfile_cmd_label_add(pf, pfile_proc_exit_label_get(proc));
      pfile_block_leave(pf);
      pfile_proc_leave(pf);
      pfile_cmd_label_add(pf, pfile_proc_skip_label_get(proc));
    }
    jal_body_owner = saved_body_owner;
  }
  while (params_ct--) {
    if (params_ct < params_alloc) {
      variable_release(params[params_ct]);
    }
  }
  FREE(params);
}

/* build the clone's def: the original's members with every open byte-array
 * formal whose bit is set in MASK re-flavored as a dynamic-string handle, or
 * when FIXED is true as a direct fixed-width string of the capacity in
 * CAPS.  The hidden count/tag members of a re-flavored formal are DROPPED
 * (the call site remaps its parameter array); every other member -- including
 * open-array formals NOT in the mask -- is duplicated unchanged, so their
 * pointer/view marshalling and count slot survive in the same variant. */
static variable_def_t jal_proc_strclone_def(pfile_t *pf, pfile_proc_t *orig,
    size_t mask, boolean_t fixed, const variable_const_t *caps)
{
  variable_def_t       def;
  variable_def_t       odef;
  variable_def_member_t mbr;
  char                *skip_tags[16];
  size_t               skip_ct = 0;
  size_t               si;
  size_t               mi;

  odef = pfile_proc_def_get(orig);
  def  = variable_def_alloc(0, VARIABLE_DEF_TYPE_FUNCTION, 0, 0);
  if (!def || !odef) {
    if (def) { variable_def_free(def); }
    return VARIABLE_DEF_NONE;
  }
  /* first pass: collect the hidden count members ("_<formal>_count") of the
   * MASKED formals only -- the clone DROPS them (2 bytes of RAM each), and
   * the call site remaps its parameter array.  The count member immediately
   * precedes its pointer, so the pointer's member index is the mask bit. */
  for (mbr = variable_def_member_get(odef), mi = 0; mbr;
       mbr = variable_def_member_link_get(mbr), mi++) {
    variable_def_t mdef;
    const char    *tag;

    mdef = variable_def_member_def_get(mbr);
    if (mdef
        && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(mdef))
        && variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_OPENARRAY)
        && jal_proc_strclone_mask_test(mask, mi)
        && (skip_ct < COUNT(skip_tags))) {
      tag = variable_def_member_tag_get(mbr);
      if (tag) {
        skip_tags[skip_ct] = MALLOC(strlen(tag) + 8);
        if (skip_tags[skip_ct]) {
          sprintf(skip_tags[skip_ct], "_%s_count", tag);
          skip_ct++;
        }
        /* a byref formal carries a hidden [_count, _tag, pointer] triple;
         * the clone's string handle needs NEITHER, so drop the tag member
         * too. */
        if (variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_BYREF)
            && (skip_ct < COUNT(skip_tags))) {
          skip_tags[skip_ct] = MALLOC(strlen(tag) + 6);
          if (skip_tags[skip_ct]) {
            sprintf(skip_tags[skip_ct], "_%s_tag", tag);
            skip_ct++;
          }
        }
      }
    }
  }
  for (mbr = variable_def_member_get(odef), mi = 0; mbr;
       mbr = variable_def_member_link_get(mbr), mi++) {
    variable_def_t mdef;
    const char    *tag;
    boolean_t      skip;

    mdef = variable_def_member_def_get(mbr);
    tag  = variable_def_member_tag_get(mbr);
    skip = BOOLEAN_FALSE;
    for (si = 0; si < skip_ct; si++) {
      if (tag && !strcmp(tag, skip_tags[si])) {
        skip = BOOLEAN_TRUE;
        break;
      }
    }
    if (skip) {
      continue;
    }
    if (mdef
        && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(mdef))
        && variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_OPENARRAY)
        && jal_proc_strclone_mask_test(mask, mi)) {
      variable_def_t sdef;

      if (fixed) {
        variable_const_t cap;

        cap = (caps && (mi < JAL_PROC_STRCLONE_MASK_BITS))
          ? caps[mi] : 0;
        sdef = cap ? jal_string_fixed_type_alloc(pf, (variable_ct_t) cap)
          : VARIABLE_DEF_NONE;
        if (sdef) {
          sdef = variable_def_flags_change(sdef,
              (variable_def_flags_get_all(sdef)
                | VARIABLE_DEF_FLAG_IN)
              & ~(VARIABLE_DEF_FLAG_OUT | VARIABLE_DEF_FLAG_BYREF));
        }
      } else {
        sdef = jal_string_dynamic_def_alloc(pf);
        if (sdef) {
          /* always IN|OUT: a byte-array `out` formal still receives the
           * CALLER's buffer (the array semantics), so the clone's string
           * formal must stage the caller's handle -- a plain `string out`
           * formal is callee-fresh and the body would read a stale handle
           * (the second fill4 call wrote into the previous call's string) */
          sdef = variable_def_flags_change(sdef,
              variable_def_flags_get_all(sdef)
              | VARIABLE_DEF_FLAG_IN | VARIABLE_DEF_FLAG_OUT);
        }
      }
      if (!sdef) {
        variable_def_free(def);
        for (si = 0; si < skip_ct; si++) {
          FREE(skip_tags[si]);
        }
        return VARIABLE_DEF_NONE;
      }
      mdef = sdef;
    } else if (mdef) {
      mdef = variable_def_dup(mdef);
      if (!mdef) {
        variable_def_free(def);
        for (si = 0; si < skip_ct; si++) {
          FREE(skip_tags[si]);
        }
        return VARIABLE_DEF_NONE;
      }
    }
    /* a procedure's member 0 (the return slot) carries NO def -- mirror
     * the parsed path, which inserts exactly that */
    variable_def_member_add(def, tag, mdef, 1);
  }
  for (si = 0; si < skip_ct; si++) {
    FREE(skip_tags[si]);
  }
  return def;
}

static void jal_proc_strclone_drop(pfile_proc_t *orig, pfile_proc_t *proc)
{
  pfile_proc_strclone_t **link;

  for (link = &orig->str_clones; *link; link = &(*link)->link) {
    if ((*link)->proc == proc) {
      pfile_proc_strclone_t *dead;

      dead  = *link;
      *link = dead->link;
      if (dead->caps) {
        FREE(dead->caps);
      }
      FREE(dead);
      return;
    }
  }
}

/* member IDX of PROC's definition (0 = the return slot) */
static variable_def_t jal_proc_strclone_member_def(pfile_proc_t *proc,
    size_t idx)
{
  variable_def_member_t mbr;
  size_t                ii;

  if (!proc || (PFILE_PROC_NONE == proc)) {
    return VARIABLE_DEF_NONE;
  }
  for (mbr = variable_def_member_get(pfile_proc_def_get(proc)), ii = 0;
       mbr;
       mbr = variable_def_member_link_get(mbr), ii++) {
    if (ii == idx) {
      return variable_def_member_def_get(mbr);
    }
  }
  return VARIABLE_DEF_NONE;
}

/* the member index of definition member TAG in PROC (the mask bit) */
static boolean_t jal_proc_strclone_member_by_tag(pfile_proc_t *proc,
    const char *tag, size_t *idx)
{
  size_t ii;

  if (!proc || (PFILE_PROC_NONE == proc) || !tag || !idx) {
    return BOOLEAN_FALSE;
  }
  for (ii = 0; ii < pfile_proc_param_ct_get(proc); ii++) {
    const char *mtag = pfile_proc_member_tag_get(proc, ii);

    if (mtag && !strcmp(mtag, tag)) {
      *idx = ii;
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* a call parameter that names one of the CALLER's formals.  The match is by
 * NAME: a pass-on actual is a body-level COPY of the formal (the parse
 * materializes it), so the VARIABLE differs while the name is the formal's
 * member tag. */
static boolean_t jal_proc_strclone_param_formal(pfile_proc_t *proc,
    value_t val, size_t *idx)
{
  const char *name;

  if (!val) {
    return BOOLEAN_FALSE;
  }
  name = value_name_get(val);
  return jal_proc_strclone_member_by_tag(proc, name, idx);
}

/* the first command of PROC's body (after its PROC_ENTER), 0 when absent */
static cmd_t jal_proc_body_cmd_head(pfile_t *pf, pfile_proc_t *proc)
{
  cmd_t cmd;

  for (cmd = pfile_cmdlist_get(pf); cmd; cmd = cmd_link_get(cmd)) {
    if ((CMD_TYPE_PROC_ENTER == cmd_type_get(cmd))
        && (cmd_proc_get(cmd) == proc)) {
      return cmd_link_get(cmd);
    }
  }
  return CMD_NONE;
}

/*
 * NAME
 *   jal_proc_strclone_passon_mask
 *
 * DESCRIPTION
 *   The pass-on formals of a call: for every parameter slot whose actual
 *   names one of ORIG's formals that the flavour MASK re-flavors, the
 *   matching bit of the CALLED procedure's own mask.  Slot N of a call is
 *   member N of the callee's definition, which is also the callee clone's
 *   mask bit, so the parameter array can be rebuilt by the clone's member
 *   walk (a re-flavored formal has no count member in the clone).
 *
 * PARAMETERS
 *   orig : the GENERIC procedure whose body is being cloned (member
 *          numbering, and the mask's meaning)
 *   mask : the caller's flavour mask
 *   cmd  : the call
 *
 * RETURN
 *   the callee mask (0 when this call passes no re-flavored formal on)
 */
static size_t jal_proc_strclone_passon_mask(pfile_proc_t *orig,
    size_t mask, cmd_t cmd)
{
  value_t      *params;
  size_t        ct;
  size_t        j;
  size_t cmask;

  cmask  = 0;
  params = cmd_brproc_params_get(cmd);
  ct     = cmd_brproc_param_ct_get(cmd);
  for (j = 1; params && (j < ct) && (j < JAL_PROC_STRCLONE_MASK_BITS); j++) {
    variable_def_t mdef;
    size_t         idx;

    /* a whole formal only: a subscript of one is an element view, and the
     * duplicated body cannot re-produce that against a string handle */
    if (!params[j] || value_baseofs_get(params[j])) {
      continue;
    }
    if (!jal_proc_strclone_param_formal(orig, params[j], &idx)
        || !jal_proc_strclone_mask_test(mask, idx)) {
      continue;
    }
    /* only the open-array pointer class is re-flavored (and only that class
     * can be passed on as a string handle) */
    mdef = jal_proc_strclone_member_def(orig, idx);
    if (mdef
        && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(mdef))
        && variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_OPENARRAY)) {
      cmask |= ((size_t) 1 << j);
    }
  }
  return cmask;
}

/*
 * NAME
 *   jal_proc_strclone_passon_ok
 *
 * DESCRIPTION
 *   Can every pass-on call of ORIG's body be re-routed by formal
 *   substitution?  A callee needs a clonable body and must not move the
 *   string it receives (the clone's formal is a handle COPY; a callee that
 *   grows it through another name would leave the copy stale -- the same
 *   gate the call-site clone decision applies).  A re-flavored formal passed
 *   as an ELEMENT VIEW cannot be re-produced at all.  A fixed-width clone
 *   (FIXED true) refuses every pass-on instead of re-routing it.
 *
 * PARAMETERS
 *   pf    : the compile
 *   orig  : the procedure whose body would be duplicated
 *   mask  : the caller's flavour mask
 *   fixed : true for a fixed-width clone, false for a dynamic-string clone
 *
 * RETURN
 *   BOOLEAN_TRUE when every pass-on can be re-routed, else BOOLEAN_FALSE
 */
static boolean_t jal_proc_strclone_passon_ok(pfile_t *pf,
    pfile_proc_t *orig, size_t mask, boolean_t fixed)
{
  cmd_t cmd;

  /* only ORIG's OWN body: a call in another procedure can name the same
   * formals (the name match is scoped by the body walk) */
  for (cmd = jal_proc_body_cmd_head(pf, orig); cmd;
       cmd = cmd_link_get(cmd)) {
    pfile_proc_t *callee;
    size_t cmask;
    value_t       procv;
    value_t      *parms;
    size_t        ct;
    size_t        jj;

    if (CMD_TYPE_PROC_LEAVE == cmd_type_get(cmd)) {
      break;
    }
    if ((CMD_TYPE_BRANCH != cmd_type_get(cmd))
        || (CMD_BRANCHTYPE_CALL != cmd_brtype_get(cmd))) {
      continue;
    }
    procv = cmd_brproc_get(cmd);
    if (!procv) {
      continue;
    }
    cmask = jal_proc_strclone_passon_mask(orig, mask, cmd);
    if (cmask && fixed) {
      return BOOLEAN_FALSE;
    }
    if (!cmask) {
      /* a MASKED formal passed as an element view cannot be re-produced */
      parms = cmd_brproc_params_get(cmd);
      ct    = cmd_brproc_param_ct_get(cmd);
      for (jj = 1; parms && (jj < ct); jj++) {
        size_t idx;

        if (parms[jj] && value_baseofs_get(parms[jj])
            && jal_proc_strclone_param_formal(orig, parms[jj], &idx)
            && jal_proc_strclone_mask_test(mask, idx)) {
          return BOOLEAN_FALSE;
        }
      }
      continue;
    }
    callee = value_proc_get(procv);
    if (!callee || (PFILE_PROC_NONE == callee)
        || !jal_proc_strclone_eligible(callee)
        || pfile_proc_flag_test(callee, PFILE_PROC_FLAG_STRING_REALLOC)) {
      return BOOLEAN_FALSE;
    }
  }
  return BOOLEAN_TRUE;
}

/* Is NAME the hidden tag member of one of the MASKED byref formals?  Those
 * tag members are dropped from the clone def, but the duplicate body still
 * reads the original tag; the clone's formal is a dynamic string, so the
 * type is known and the body's tag read can become the string constant. */
static boolean_t jal_proc_strclone_masked_tag(pfile_proc_t *orig,
    size_t mask, const char *name)
{
  variable_def_member_t mbr;
  size_t                mi;
  size_t                len;

  if (!orig || (PFILE_PROC_NONE == orig) || !name || ('_' != name[0])) {
    return BOOLEAN_FALSE;
  }
  len = strlen(name);
  for (mbr = variable_def_member_get(pfile_proc_def_get(orig)), mi = 0;
       mbr; mbr = variable_def_member_link_get(mbr), mi++) {
    variable_def_t mdef;
    const char    *tag;
    size_t         tlen;

    if (!(mask & ((size_t) 1 << mi))) {
      continue;
    }
    mdef = variable_def_member_def_get(mbr);
    tag  = variable_def_member_tag_get(mbr);
    if (!mdef || !tag
        || (VARIABLE_DEF_TYPE_POINTER != variable_def_type_get(mdef))
        || !variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_OPENARRAY)
        || !variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_BYREF)) {
      continue;
    }
    tlen = strlen(tag);
    if ((len == (tlen + 5))
        && !strncmp(name + 1, tag, tlen)
        && !strcmp(name + 1 + tlen, "_tag")) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

static void jal_proc_strclone_tag_fix(pfile_t *pf, pfile_proc_t *orig,
    cmd_t head, size_t mask)
{
  cmd_t cmd;

  for (cmd = head; cmd; cmd = cmd_link_get(cmd)) {
    value_t v;
    value_t cv;

    v = cmd_opval1_get(cmd);
    if (v && jal_proc_strclone_masked_tag(orig, mask, value_name_get(v))) {
      cv = pfile_constant_get(pf, BYREF_TAG_STRING, value_def_get(v));
      if (cv) {
        cmd_opval1_set(cmd, cv);
        value_release(cv);
      }
    }
    v = cmd_opval2_get(cmd);
    if (v && jal_proc_strclone_masked_tag(orig, mask, value_name_get(v))) {
      cv = pfile_constant_get(pf, BYREF_TAG_STRING, value_def_get(v));
      if (cv) {
        cmd_opval2_set(cmd, cv);
        value_release(cv);
      }
    }
    v = cmd_brval_get(cmd);
    if (v && jal_proc_strclone_masked_tag(orig, mask, value_name_get(v))) {
      cv = pfile_constant_get(pf, BYREF_TAG_STRING, value_def_get(v));
      if (cv) {
        cmd_brval_set(cmd, cv);
        value_release(cv);
      }
    }
  }
}

/* the clone's parameter for definition member TAG, or VALUE_NONE */
static value_t jal_proc_strclone_param_by_tag(pfile_proc_t *clone,
    const char *tag)
{
  size_t ii;

  if (!clone || (PFILE_PROC_NONE == clone) || !tag) {
    return VALUE_NONE;
  }
  for (ii = 0; ii < pfile_proc_param_ct_get(clone); ii++) {
    const char *mtag = pfile_proc_member_tag_get(clone, ii);

    if (mtag && !strcmp(mtag, tag)) {
      return pfile_proc_param_get(clone, ii);
    }
  }
  return VALUE_NONE;
}

/* re-route one duplicated pass-on call: swap the called procedure, hand the
 * clone's own formal for every re-flavored actual and rebuild the parameter
 * array without the count slots of the masked formals (the clone's
 * definition has no count member for a re-flavored formal).  The command is
 * replaced in place. */
static boolean_t jal_proc_strclone_passon_one(pfile_t *pf,
    pfile_proc_t *orig, pfile_proc_t *clone, size_t mask, cmd_t cmd)
{
  pfile_proc_t *callee;
  pfile_proc_t *cclone;
  size_t cmask;
  value_t       procv;
  value_t       cv;
  value_t      *params;
  value_t      *nparms;
  size_t        ct;
  size_t        ci;
  size_t        kept;
  size_t        cct;
  cmd_t         ncmd;

  procv = cmd_brproc_get(cmd);
  cmask = jal_proc_strclone_passon_mask(orig, mask, cmd);
  if (!cmask) {
    return BOOLEAN_TRUE;
  }
  callee = value_proc_get(procv);
  if (!callee || (PFILE_PROC_NONE == callee)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "cannot re-route the pass-on call in '%s'",
        pfile_proc_tag_get(clone));
    return BOOLEAN_FALSE;
  }
  cclone = jal_proc_strclone_get(pf, callee, cmask, BOOLEAN_FALSE, 0);
  cv     = cclone ? pfile_value_find(pf, PFILE_LOG_ERR,
      pfile_proc_tag_get(cclone)) : VALUE_NONE;
  if (!cv) {
    pfile_log(pf, PFILE_LOG_ERR, "cannot create the string clone of '%s'",
        pfile_proc_tag_get(callee));
    return BOOLEAN_FALSE;
  }
  params = cmd_brproc_params_get(cmd);
  ct     = cmd_brproc_param_ct_get(cmd);
  cct    = pfile_proc_param_ct_get(cclone);
  if (!cct) {
    cct = 1;
  }
  nparms = CALLOC(cct, sizeof(*nparms));
  if (!nparms) {
    pfile_log_syserr(pf, ENOMEM);
    return BOOLEAN_FALSE;
  }
  for (ci = 0, kept = 0; (ci < ct) && (kept < cct); ci++) {
    boolean_t drop;
    value_t   nval;

    drop = BOOLEAN_FALSE;
    nval = params ? params[ci] : VALUE_NONE;
    if (((ci + 1) < JAL_PROC_STRCLONE_MASK_BITS)
        && (cmask & ((size_t) 1 << (ci + 1)))) {
      drop = BOOLEAN_TRUE;          /* the count of a re-flavored formal */
    }
    if (nval && (cmask & ((size_t) 1 << ci))) {
      /* the actual is a copy of the caller's formal: hand the clone's own
       * (string) formal instead -- the copied view variable is dead once
       * the call stops using it */
      value_t sub;

      sub = jal_proc_strclone_param_by_tag(clone, value_name_get(nval));
      if (!sub) {
        FREE(nparms);
        pfile_log(pf, PFILE_LOG_ERR,
            "cannot substitute the pass-on formal of '%s'",
            pfile_proc_tag_get(clone));
        return BOOLEAN_FALSE;
      }
      nval = sub;
    }
    if ((0 == ci) || (nval && !drop)) {
      nparms[kept] = nval;
      if (nval) {
        value_lock(nval);
      }
      kept++;
    }
  }
  ncmd = cmd_branch_alloc(CMD_BRANCHTYPE_CALL,
      cmd_brcond_get(cmd), LABEL_NONE, cmd_brval_get(cmd), cv, nparms);
  if (!ncmd) {
    FREE(nparms);
    pfile_log_syserr(pf, ENOMEM);
    return BOOLEAN_FALSE;
  }
  cmd_flag_set_all(ncmd, cmd_flag_get_all(cmd));
  /* the CALL GRAPH edge: the data allocator walks the call list to decide
   * which procedures' variables get storage, and the duplicated command was
   * registered for the ORIGINAL callee -- re-point it at the clone (this is
   * what pfile_cmd_branch_add does for a parse-built call) */
  if (RESULT_OK != pfile_proc_call_add(clone, cclone)) {
    pfile_log_syserr(pf, ENOMEM);
  }
  pfile_cmd_replace1_with_chain(pf, cmd, ncmd, ncmd);
  return BOOLEAN_TRUE;
}

/* re-route every pass-on call in the duplicated body [head, tail] */
static boolean_t jal_proc_strclone_passon_fix(pfile_t *pf,
    pfile_proc_t *orig, pfile_proc_t *clone, size_t mask,
    cmd_t head, cmd_t tail)
{
  cmd_t cmd;

  cmd = head;
  while (cmd) {
    cmd_t next;

    next = cmd_link_get(cmd);
    if ((CMD_TYPE_BRANCH == cmd_type_get(cmd))
        && (CMD_BRANCHTYPE_CALL == cmd_brtype_get(cmd))
        && cmd_brproc_get(cmd)
        && !jal_proc_strclone_passon_one(pf, orig, clone, mask, cmd)) {
      return BOOLEAN_FALSE;
    }
    if (cmd == tail) {
      break;
    }
    cmd = next;
  }
  return BOOLEAN_TRUE;
}

static boolean_t jal_proc_fixclone_caps_match(
    const pfile_proc_strclone_t *node, size_t mask,
    const variable_const_t *caps)
{
  size_t mi;

  if (!node || !node->caps || !caps) {
    return BOOLEAN_FALSE;
  }
  for (mi = 0; mi < JAL_PROC_STRCLONE_MASK_BITS; mi++) {
    if ((mask & ((size_t) 1 << mi))
        && (node->caps[mi] != caps[mi])) {
      return BOOLEAN_FALSE;
    }
  }
  return BOOLEAN_TRUE;
}

static unsigned jal_proc_fixclone_seq;

/*
 * NAME
 *   jal_proc_strclone_get
 *
 * DESCRIPTION
 *   Find or create the string-flavored clone of ORIG for the flavour MASK:
 *   a hidden procedure whose open byte-array formals named by MASK are
 *   dynamic-string handles (their hidden count member dropped), or, when
 *   FIXED is true, direct fixed-width strings of the capacities in CAPS.
 *   The body is DUPLICATED from the parsed block list (pfile_proc_body_dup)
 *   and re-lowered so every statement lowers through the string rules (the
 *   subscript append rule, live COUNT, per-access handle re-derivation).
 *   The retired source re-parse (JALV2_FRONT_IR) is history; eligibility
 *   is the DEFINED body plus the guard flags (a forward/bodyless
 *   procedure, a guarded body, a task/reentrant/indirect callee cannot be
 *   cloned).  Formals not in the mask keep their pointer/view definition
 *   in the same variant.
 *
 * PARAMETERS
 *   pf    : the compile
 *   orig  : the procedure whose clone is requested
 *   mask  : the member-index bits of the formals to re-flavor
 *   fixed : true for a fixed-width clone, false for a dynamic-string clone
 *   caps  : per-member fixed capacities (used only when FIXED is true)
 *
 * RETURN
 *   the clone, or PFILE_PROC_NONE when the body cannot be cloned
 *   (forward, guarded, task/reentrant/indirect) -- the caller then falls
 *   back to the payload view or the refusal
 */
static pfile_proc_t *jal_proc_strclone_get(pfile_t *pf, pfile_proc_t *orig,
    size_t mask, boolean_t fixed, const variable_const_t *caps)
{
  pfile_proc_t          *proc;
  pfile_proc_strclone_t *node;
  variable_def_t         def;
  char                  *name;
  const char            *tag;
  pfile_proc_t          *save_owner;
  pfile_proc_t          *save_proc;
  pfile_block_t         *save_blk;
  pfile_proc_t          *parent;
  pfile_block_t         *parent_blk;
  pfile_block_t         *parent_save_blk;
  boolean_t              entered;
  boolean_t              ok;

  if (!orig || (PFILE_PROC_NONE == orig)) {
    return PFILE_PROC_NONE;
  }
  for (node = orig->str_clones; node; node = node->link) {
    if ((node->mask == mask) && (node->fixed == fixed)) {
      if (!fixed || jal_proc_fixclone_caps_match(node, mask, caps)) {
        return node->proc;
      }
    }
  }
  if (!jal_proc_strclone_eligible(orig)) {
    /* forward/guarded/task/reentrant/indirect bodies keep the
     * view/refusal; the return side needs nothing special -- a function's
     * return member is duped into the clone def like any other, and the
     * re-parsed `return expr` binds to the clone's own slot */
    return PFILE_PROC_NONE;
  }
  tag  = pfile_proc_tag_get(orig);
  name = MALLOC(strlen(tag) + 32);
  if (!name) {
    pfile_log_syserr(pf, ENOMEM);
    return PFILE_PROC_NONE;
  }
  if (fixed) {
    sprintf(name, "_fixp_%s_%u", tag, jal_proc_fixclone_seq++);
  } else {
#if defined(__SIZEOF_SIZE_T__) && (__SIZEOF_SIZE_T__ > 4) \
    && defined(__SIZEOF_LONG__) && (__SIZEOF_LONG__ < 8)
    /* LLP64: the mask is pointer-sized but unsigned long is 32 bits, so
     * print both halves -- a truncated name could collide two variants */
    sprintf(name, "_strp_%s_%08lx%08lx", tag,
        (unsigned long) (mask >> 32),
        (unsigned long) (mask & 0xffffffffUL));
#else
    sprintf(name, "_strp_%s_%lx", tag, (unsigned long) mask);
#endif
  }
  def = jal_proc_strclone_def(pf, orig, mask, fixed, caps);
  if (VARIABLE_DEF_NONE == def) {
    FREE(name);
    return PFILE_PROC_NONE;
  }
  /* The clone belongs to the ORIGINAL procedure's scope, not to the caller's.
   * Creating it under the caller made a nested inline procedure own the clone,
   * so inlining that procedure later turned its direct call into an indirect
   * one (and 12-bit has no indirect calls).  The body commands are still
   * inserted at the call point, where the lazy-clone skip label covers them. */
  save_proc = pfile_proc_active_get(pf);
  save_blk  = pfile_proc_block_active_get(save_proc);
  parent    = pfile_proc_parent_get(orig);
  if (!parent || (PFILE_PROC_NONE == parent)) {
    parent = pfile_proc_root_get(pf);
  }
  parent_blk = parent ? pfile_proc_block_root_get(parent)
    : PFILE_BLOCK_NONE;
  if (!parent || !parent_blk) {
    parent    = save_proc;
    parent_blk = save_blk;
  }
  parent_save_blk = pfile_proc_block_active_get(parent);
  pfile_proc_active_set(pf, parent);
  pfile_proc_block_active_set(parent, parent_blk);
  proc = pfile_proc_create(pf, name, def);
  pfile_proc_block_active_set(parent, parent_save_blk);
  pfile_proc_active_set(pf, save_proc);
  pfile_proc_block_active_set(save_proc, save_blk);
  FREE(name);
  if (!proc) {
    return PFILE_PROC_NONE;
  }
  node = MALLOC(sizeof(*node));
  if (!node) {
    pfile_log_syserr(pf, ENOMEM);
    return PFILE_PROC_NONE;
  }
  node->mask       = mask;
  node->proc       = proc;
  node->fixed      = fixed;
  node->caps       = 0;
  if (fixed) {
    size_t ci;

    node->caps = MALLOC(JAL_PROC_STRCLONE_MASK_BITS * sizeof(*node->caps));
    if (!node->caps) {
      pfile_log_syserr(pf, ENOMEM);
      FREE(node);
      return PFILE_PROC_NONE;
    }
    for (ci = 0; ci < JAL_PROC_STRCLONE_MASK_BITS; ci++) {
      node->caps[ci] = caps ? caps[ci] : 0;
    }
  }
  node->link       = orig->str_clones;
  orig->str_clones = node;

  save_owner = jal_body_owner;

  /* The clone BODY is the already-parsed generic body, duplicated and then
   * re-lowered per the clone's formals -- that is what makes the clone a
   * first-class IR body rather than a second parse of the source.  It
   * needs the semantic layer (the deferred nodes are what the copy
   * re-lowers); with the layer off there is no clone and the call site
   * keeps the payload view / the refusal.
   *
   * The memo was claimed BEFORE the body is produced: a call inside the
   * duplicated body must not recurse into creating another clone with the
   * same mask. */
  ok = BOOLEAN_FALSE;
  entered = BOOLEAN_FALSE;
  if (jal_proc_strclone_passon_ok(pf, orig, mask, fixed)) {
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_NONE,
        pfile_proc_skip_label_get(proc), VALUE_NONE, VALUE_NONE, 0);
    parent_save_blk = pfile_proc_block_active_get(parent);
    pfile_proc_active_set(pf, parent);
    pfile_proc_block_active_set(parent, parent_blk);
    entered = (boolean_t) (RESULT_OK
        == pfile_proc_enter(pf, pfile_proc_tag_get(proc)));
    if (entered) {
      pfile_block_enter(pf);
      pfile_proc_define(proc, def, pf);
      {
        size_t pi;

        for (pi = 0; pi < pfile_proc_param_ct_get(proc); pi++) {
          value_t    pval = pfile_proc_param_get(proc, pi);
          variable_t pvar = pval ? value_variable_get(pval) : VARIABLE_NONE;

          if (pvar && (VARIABLE_NONE != pvar)) {
            variable_use_ct_bump(pvar, CTR_BUMP_INCR);
          }
        }
      }
      label_flag_set(pfile_proc_label_get(proc), LABEL_FLAG_DEFINED);
      jal_body_owner = proc;
      {
        cmd_t mark = pfile_cmdlist_tail_get(pf);

        ok = pfile_proc_body_dup(pf, orig, proc);
        if (ok) {
          cmd_t head = mark ? cmd_link_get(mark) : pfile_cmdlist_get(pf);

          jal_proc_strclone_tag_fix(pf, orig, head, mask);
          if (!fixed) {
            ok = jal_proc_strclone_passon_fix(pf, orig, proc, mask, head,
                pfile_cmdlist_tail_get(pf));
          }
        }
      }
      if (ok) {
        pfile_cmd_label_add(pf, pfile_proc_exit_label_get(proc));
      }
      pfile_block_leave(pf);
      pfile_proc_leave(pf);
    } else {
      pfile_log(pf, PFILE_LOG_ERR,
          "cannot enter the string clone of '%s'", tag);
    }
    jal_body_owner = save_owner;
    pfile_proc_active_set(pf, save_proc);
    pfile_proc_block_active_set(save_proc, save_blk);
    pfile_proc_block_active_set(parent, parent_save_blk);
    pfile_cmd_label_add(pf, pfile_proc_skip_label_get(proc));
    if (!entered || !ok) {
      orig->clone_blocked = BOOLEAN_TRUE;
      jal_proc_strclone_drop(orig, proc);
    }
  }
  if (ok) {
    /* a clone may be called with trailing optionals omitted: the defaults
     * are registered against the original def, so register the same set for
     * the clone def (the resolver walks the clone's shorter layout) */
    jal_opt_default_clone(pf, def, pfile_proc_def_get(orig));
  }
  return ok ? proc : PFILE_PROC_NONE;
}

void jal_parse_procedure(pfile_t *pf, const pfile_pos_t *statement_start)
{
  jal_parse_procedure_common(pf, JAL_PARSE_PROCEDURE, statement_start);
}

void jal_parse_function(pfile_t *pf, const pfile_pos_t *statement_start)
{
  jal_parse_procedure_common(pf, JAL_PARSE_FUNCTION, statement_start);
}

void jal_parse_return(pfile_t *pf, const pfile_pos_t *statement_start)
{
  label_t       lbl;
  pfile_proc_t *proc;

  UNUSED(statement_start);
  proc = pfile_proc_active_get(pf);
  lbl = pfile_proc_exit_label_get(proc);
  if (!lbl) {
    pfile_log(pf, PFILE_LOG_ERR, PFILE_MSG_SYNTAX_ERROR);
  } else {
    value_t val;
    value_t expr;

    val = pfile_proc_param_get(proc, 0);
    if (val) {
      if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "byref")) {
        /* `return byref` is deliberately not implemented: the caller-side
         * auto-dereference does not survive the return marshalling (see the
         * byref follow-up (a) in TODOS).  Name the alternative so this is
         * one actionable error, not a parse cascade. */
        pfile_log(pf, PFILE_LOG_ERR,
            "`return byref` is not implemented: mutate the actual in place "
            "inside the routine, or return an index into it");
        pf_token_get(pf, PF_TOKEN_NEXT); /* `byref` */
        if (jal_token_is_identifier(pf) && !jal_token_is_keyword(pf)) {
          pf_token_get(pf, PF_TOKEN_NEXT); /* the formal name */
        }
      } else {
        variable_def_t rdef = pfile_proc_return_def_get(proc);

        if (rdef && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(rdef))
            && jal_token_is_identifier(pf) && !jal_token_is_keyword(pf)) {
          /* a pointer-returning function: `return p` returns the POINTER
           * value (the address), not the rvalue deref jal_parse_expr gives.
           * The return type decides the meaning; a scalar return type keeps
           * the deref (the pointee) below. */
          const char *nm = pf_token_get(pf, PF_TOKEN_CURRENT);

          expr = pfile_value_find(pf, PFILE_LOG_ERR, nm);
          if (expr) {
            value_lock(expr);
            if (VARIABLE_DEF_TYPE_POINTER != value_type_get(expr)) {
              pfile_log(pf, PFILE_LOG_ERR,
                  "return type is a pointer, but '%s' is not a pointer", nm);
              pf_token_get(pf, PF_TOKEN_NEXT);
              value_release(expr);
              expr = VALUE_NONE;
            } else {
              /* widen to the platform pointer width so the assign copies the
               * full fat pointer (the def is only the 2-byte address part) */
              value_def_set(expr, rdef);
              pf_token_get(pf, PF_TOKEN_NEXT);
              {
                /* the returned address must outlive the call: warn when the
                 * pointer's bind target is a local of this function (its RAM
                 * is overlaid after return) */
                variable_t pvar = value_variable_get(expr);
                value_t    target = pvar
                  ? variable_pointer_whereis_target_get(pvar) : VALUE_NONE;

                if (target) {
                  variable_t  tvar = value_variable_get(target);
                  const char *tname = tvar ? variable_name_get(tvar) : 0;

                  /* a POINTER target (e.g. `p is arr[0]` on a byref formal)
                   * means the address goes THROUGH to the pointee, which is
                   * the caller's data -- safe.  Only a local non-pointer
                   * target's own storage is overlaid after return. */
                  if (tvar && tname && !variable_is_pointer(tvar)) {
                    pfile_block_t *blk = pfile_proc_block_root_get(proc);
                    variable_t     found = blk
                      ? pfile_block_variable_find_shallow(blk, tname)
                      : VARIABLE_NONE;

                    if (found == tvar) {
                      pfile_log(pf, PFILE_LOG_WARN,
                          "returning a pointer to local variable '%s': its "
                          "address is only valid during this call", tname);
                    }
                    if (found) {
                      variable_release(found);
                    }
                  }
                }
              }
            }
          }
        } else {
          expr = jal_parse_expr(pf);
        }
        if (expr) {
          pfile_cmd_op_add(pf, OPERATOR_ASSIGN, &val, expr, VALUE_NONE);
          value_release(expr);
        }
      }
    }
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO,
        CMD_BRANCHCOND_NONE, lbl, VALUE_NONE, VALUE_NONE, 0);
  }
}

/*
 * NAME
 *   jal_volatile_function_create
 *
 * DESCRIPTION
 *   create an implicit GET or PUT function
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   type     : JAL_VOLATILE_FN_GET or _PUT
 *   var_name : variable name; the function name derives from it
 *
 * RETURN
 *   the created function value
 */
typedef enum {
  JAL_VOLATILE_FN_GET,
  JAL_VOLATILE_FN_PUT
} jal_volatile_fn_type;

static value_t jal_volatile_function_create(pfile_t *pf, 
    jal_volatile_fn_type type, const char *var_name)
{
  value_t tmp;
  value_t val;

  val = pfile_value_find(pf, PFILE_LOG_ERR, var_name);
  tmp = VALUE_NONE;
  if (val) {
    variable_def_t  proc_def;
    variable_def_t  return_def;
    variable_def_t  param_def;
    pfile_proc_t   *proc;
    variable_t      var;
    pfile_block_t  *blk;
    char           *fn_name;
    size_t          fn_name_sz;
    const char     *fn_suffix;

    fn_name_sz = 7 + strlen(var_name);

    proc_def   = variable_def_alloc(0, VARIABLE_DEF_TYPE_FUNCTION, 0, 0);
    return_def = VARIABLE_DEF_NONE;
    param_def  = VARIABLE_DEF_NONE;
    fn_suffix  = "";
    switch (type) {
      case JAL_VOLATILE_FN_GET:
        return_def = value_def_get(val);
        return_def = variable_def_flags_change(return_def,
            variable_def_flags_get_all(param_def) | VARIABLE_DEF_FLAG_OUT);
        fn_suffix = "vget";
        break;
      case JAL_VOLATILE_FN_PUT:
        param_def = value_def_get(val);
        param_def = variable_def_flags_change(param_def,
            (variable_def_flags_get_all(param_def) 
            & ~VARIABLE_DEF_FLAG_VOLATILE)
            | VARIABLE_DEF_FLAG_IN);
        fn_suffix = "vput";
        break;
    }

    variable_def_member_add(proc_def, 0, return_def, (return_def) ? 1 : 0);
    if (param_def) {
      variable_def_member_add(proc_def, "n", param_def, 1);
    }

    fn_name = MALLOC(fn_name_sz);
    if (!fn_name) {
      pfile_log_syserr(pf, ENOMEM);
      tmp = VALUE_NONE;
    } else {
      pfile_proc_t  *pfproc_active;   /* current active proc */
      pfile_block_t *pfblock_active; /* current active block within proc */
      pfile_proc_t  *pfproc_owner;   /* proc owning the variable's block */
      pfile_block_t *pfblock_owner;  /* owner proc's active block */
      boolean_t      entered;

      /*
       * this function needs to be created in the same
       * proc and block of the named variable. So...
       * first, find exactly where the variable is
       */
      sprintf(fn_name, "_%s_%s", var_name, fn_suffix);
      var = pfile_variable_find(pf, PFILE_LOG_ERR, var_name, &blk);
      variable_release(var);
      /*
       * use the information to create the procedures in the
       * correct place
       */
      pfproc_active  = pfile_proc_active_get(pf);
      pfblock_active = pfile_proc_block_active_get(pfproc_active);
      pfproc_owner   = pfile_block_owner_get(blk);
      pfblock_owner  = pfile_proc_block_active_get(pfproc_owner);

      /* The whole synthesis must run under the VARIABLE's owner proc, not
       * the caller's: pfile_proc_enter() searches only pf->proc_active's
       * children, and pfile_proc_leave() pops whatever proc_active is.
       * Restoring the caller before enter/leave made the first accessor
       * synthesis for a file-scope pseudo variable (e.g. `serial_data`
       * used inside a procedure) fail the enter and then pop the CALLER
       * proc -- the rest of the file parsed at the wrong scope, with a
       * cascade of bogus "not defined" errors and orphaned label refs
       * (the 2026-10-29 `label leak: ... _l567` 16f1825 report). */
      pfile_proc_active_set(pf, pfproc_owner);
      pfile_proc_block_active_set(pfproc_owner, blk);
      proc = pfile_proc_create(pf, fn_name, proc_def);

      pfile_cmd_cursor_set(pf, pfile_block_cmd_get(blk));
      pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO,
          CMD_BRANCHCOND_NONE, pfile_proc_skip_label_get(proc),
          VALUE_NONE, VALUE_NONE, 0);
      entered = (boolean_t) (RESULT_OK
          == pfile_proc_enter(pf, pfile_proc_tag_get(proc)));
      if (entered) {
        pfile_block_enter(pf);
        pfile_proc_define(proc, proc_def, pf);
        switch (type) {
          case JAL_VOLATILE_FN_GET:
            tmp = pfile_proc_param_get(proc, 0);
            pfile_cmd_op_add(pf, OPERATOR_ASSIGN, &tmp, val, VALUE_NONE);
            break;
          case JAL_VOLATILE_FN_PUT:
            tmp = pfile_proc_param_get(proc, 1);
            pfile_cmd_op_add(pf, OPERATOR_ASSIGN, &val, tmp, VALUE_NONE);
            break;
        }
        pfile_block_leave(pf);
        pfile_proc_leave(pf);
      } else {
        /* the accessor proc exists but could not be entered: report and
         * degrade to "no accessor" rather than corrupting the scope */
        pfile_log(pf, PFILE_LOG_ERR,
            "cannot enter the %s accessor procedure", fn_name);
        tmp = VALUE_NONE;
      }
      pfile_cmd_label_add(pf, pfile_proc_skip_label_get(proc));
      pfile_cmd_cursor_set(pf, CMD_NONE);
      pfile_proc_block_active_set(pfproc_owner, pfblock_owner);
      pfile_proc_active_set(pf, pfproc_active);
      pfile_proc_block_active_set(pfproc_active, pfblock_active);
      if (entered) {
        tmp = pfile_value_find(pf, PFILE_LOG_ERR, fn_name);
        pfile_volatile_helper_note(pf);
      }
      value_release(val);
    }
  }
  return tmp;
}

/* function-pointer formal: bind the caller's _get/_put (or synthesize
 * the volatile accessor); an IN|OUT pair consumes the next formal
 * slot (advances ii and the member walk) */
static void jal_call_fnptr_param_parse(pfile_t *pf, const char *ptr, variable_def_t def, value_t *parms, size_t param_ct, size_t *pii, variable_def_member_t *pmbr)
{
  size_t               ii  = *pii;
  variable_def_member_t mbr = *pmbr;
  value_t              val;

  /* this *must be* a function reference. this means a volatile
     parameter. look at the function defintion flags, they'll
     either be:
       IN     -- the _get function is needed
       IN|OUT -- the _get + _put functions are needed
       OUT    -- the _put function is needed */
  value_t        jvals[JAL_VAL_TYPE_CT];
  variable_def_t fn_def;
  variable_def_t fn_def2;

  jal_value_find(pf, ptr, jvals);

  fn_def = variable_def_member_def_get( variable_def_member_get(def));
  if (variable_def_flag_test(fn_def, VARIABLE_DEF_FLAG_IN)) {
    if (jvals[JAL_VAL_TYPE_GET]) {
      val = jvals[JAL_VAL_TYPE_GET];
      value_lock(val);
    } else if (jvals[JAL_VAL_TYPE_IGET]) {
      val = jvals[JAL_VAL_TYPE_IGET];
      value_lock(val);
    } else {
      /* nb: the name might have changed (via alias), so if there's
             a found entry, use its name instead */
      size_t valn;

      for (valn = JAL_VAL_TYPE_MIN;
           (valn < JAL_VAL_TYPE_CT) && (VALUE_NONE == jvals[valn]);
           valn++)
        ; /* empty body */
      if (valn < JAL_VAL_TYPE_CT) {
        ptr = value_name_get(jvals[valn]);
      }
      val = jal_volatile_function_create(pf, JAL_VOLATILE_FN_GET, 
          ptr);
    }

    fn_def2 = value_def_get(val);
    if (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(fn_def2)) {
      fn_def2 = variable_def_member_def_get(
        variable_def_member_get(fn_def2));
    }
    if (!variable_def_is_same(fn_def, fn_def2)) {
      pfile_log(pf, PFILE_LOG_ERR, "type mismatch");
      value_release(val);
      val = VALUE_NONE;
    }
    if (parms && (ii < param_ct)) {
      parms[ii] = val;
    } else {
      value_release(val);
    }
  }
  if (variable_def_flag_test(fn_def, VARIABLE_DEF_FLAG_OUT)) {
    if (variable_def_flag_test(fn_def, VARIABLE_DEF_FLAG_IN)) {
      /* this is an in/out so the next parameter must be the OUT
         parameter */
      ii++;
      mbr = variable_def_member_link_get(mbr);
      fn_def = variable_def_member_def_get(
        variable_def_member_get(
          variable_def_member_def_get(mbr)));
    }

    if (jvals[JAL_VAL_TYPE_PUT]) {
      val = jvals[JAL_VAL_TYPE_PUT];
      value_lock(val);
    } else if (jvals[JAL_VAL_TYPE_IPUT]) {
      val = jvals[JAL_VAL_TYPE_IPUT];
      value_lock(val);
    } else {
      val = jal_volatile_function_create(pf, JAL_VOLATILE_FN_PUT, ptr);
    }
    fn_def2 = value_def_get(val);
    if (VARIABLE_DEF_TYPE_POINTER
      == variable_def_type_get(fn_def2)) {
      fn_def2 = variable_def_member_def_get(
        variable_def_member_get(fn_def2));
    }
    if (!variable_def_is_same(fn_def, fn_def2)) {
      pfile_log(pf, PFILE_LOG_ERR, "parameter %u type mismatch",
        (unsigned) ii);
      value_release(val);
      val = VALUE_NONE;
    }
    if (parms && (ii < param_ct)) {
      parms[ii] = val;
    } else {
      value_release(val);
    }
  }
  jal_value_release(jvals);
  pf_token_get(pf, PF_TOKEN_NEXT);

  *pii = ii;
  *pmbr = mbr;
}

/* forward: defined with the IN-param parse, used by the OUT parse */
static value_t jal_call_byref_scalar_view(pfile_t *pf, value_t actual);

/* Descend an array def to its scalar leaf (a multidim array's element def
 * is itself an array).  A string def is not an array and is returned as is. */
static variable_def_t jal_byref_scalar_def(variable_def_t def)
{
  while (def && (VARIABLE_DEF_TYPE_ARRAY == variable_def_type_get(def))) {
    variable_def_member_t mbr;

    mbr = variable_def_member_get(def);
    if (!mbr) {
      break;
    }
    def = variable_def_member_def_get(mbr);
  }
  return def;
}

static unsigned jal_byref_type_code(variable_def_t def)
{
  variable_sz_t sz;

  if (!def) {
    return BYREF_TAG_BYTE;
  }
  if (VARIABLE_DEF_TYPE_FLOAT == variable_def_type_get(def)) {
    return BYREF_TAG_FLOAT;
  }
  sz = variable_def_sz_get(def);
  switch (sz) {
    case 1:  return BYREF_TAG_BYTE;
    case 2:  return BYREF_TAG_WORD;
    case 4:  return BYREF_TAG_DWORD;
    case 8:  return BYREF_TAG_QWORD;
    case 16: return BYREF_TAG_OWORD;
    default: return BYREF_TAG_BYTE;
  }
}

/* The wide-pointer path views a numeric scalar (or an array of one) as
 * bytes.  A pointer to a structure/pointer/string is not a type-tagged
 * scalar view; leave those refused. */
static boolean_t jal_byref_pointer_pointee_ok(value_t val)
{
  variable_def_member_t mbr;
  variable_def_t        pdef;
  variable_def_type_t   type;

  if (!val || (VARIABLE_DEF_TYPE_POINTER != value_type_get(val))) {
    return BOOLEAN_FALSE;
  }
  mbr  = variable_def_member_get(value_def_get(val));
  pdef = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  pdef = jal_byref_scalar_def(pdef);
  if (!pdef) {
    return BOOLEAN_FALSE;
  }
  type = variable_def_type_get(pdef);
  return variable_def_type_is_number(type)
    || (VARIABLE_DEF_TYPE_FLOAT == type);
}

static boolean_t jal_byref_pointer_pointee_const(value_t val)
{
  variable_def_member_t mbr;
  variable_def_t        pdef;

  if (!val || (VARIABLE_DEF_TYPE_POINTER != value_type_get(val))) {
    return BOOLEAN_FALSE;
  }
  mbr  = variable_def_member_get(value_def_get(val));
  pdef = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  if (pdef && variable_def_flag_test(pdef, VARIABLE_DEF_FLAG_CONST)) {
    return BOOLEAN_TRUE;
  }
  pdef = jal_byref_scalar_def(pdef);
  return pdef && variable_def_flag_test(pdef, VARIABLE_DEF_FLAG_CONST);
}

static unsigned jal_byref_signed_bit(variable_def_t def)
{
  return (def && variable_def_flag_test(def, VARIABLE_DEF_FLAG_SIGNED))
    ? BYREF_TAG_SIGNED : 0;
}

/* Tag for a value whose type is fully static: the same encoding a byref
 * call site records, but -1 for a value a byref view cannot carry (record,
 * union, procedure, bit, ...). */
static int jal_static_scalar_tag(variable_def_t def)
{
  variable_def_type_t type;

  if (!def) {
    return -1;
  }
  if (variable_def_flag_test(def, VARIABLE_DEF_FLAG_BIT)) {
    return -1;
  }
  type = variable_def_type_get(def);
  if (VARIABLE_DEF_TYPE_FLOAT == type) {
    return (int) BYREF_TAG_FLOAT;
  }
  if (!variable_def_type_is_number(type)) {
    return -1;
  }
  return (int) (jal_byref_type_code(def) | jal_byref_signed_bit(def));
}

/* a constant with no declared type: describe it by the smallest type that
 * holds it (the rule the parser applies to a folded negative value) */
static int jal_const_type_tag(value_t val)
{
  variable_const_t    n;
  variable_def_type_t type;
  variable_sz_t       sz;
  flag_t              flags;

  if (value_is_float(val)) {
    return (int) BYREF_TAG_FLOAT;
  }
  n     = value_const_get(val);
  sz    = 1;
  type  = VARIABLE_DEF_TYPE_INTEGER;
  flags = VARIABLE_DEF_FLAG_NONE;
  variable_calc_sz_min(n, &sz, &type, &flags);
  switch (sz) {
    case 1:  return (int) BYREF_TAG_BYTE;
    case 2:  return (int) BYREF_TAG_WORD;
    case 4:  return (int) BYREF_TAG_DWORD;
    case 8:  return (int) BYREF_TAG_QWORD;
    case 16: return (int) BYREF_TAG_OWORD;
    default: return -1;
  }
}

/* the static type tag of VAL, or -1 when its type has no byref encoding.
 * The `_is_*` predicates fold a value of known type to a constant through
 * this.  A pointer is described by its pointee and an open-array formal by
 * its element plus ARRAY -- the same view a byref call site would record. */
int jal_value_type_tag(value_t val)
{
  variable_t            av;
  variable_def_t        def;
  variable_def_t        sdef;
  variable_def_member_t mbr;
  int                   code;

  if (!val || value_is_function(val) || value_is_label(val)) {
    return -1;
  }
  if (value_dflag_test(val, VARIABLE_DEF_FLAG_STRING)
      || value_dflag_test(val, VARIABLE_DEF_FLAG_STRING_DYNAMIC)
      || jal_string_pointer_is(val)) {
    return (int) BYREF_TAG_STRING;
  }
  av   = value_variable_get(val);
  sdef = av ? variable_def_get(av) : VARIABLE_DEF_NONE;
  if (sdef && variable_is_pointer(av)) {
    mbr  = variable_def_member_get(sdef);
    def  = mbr ? jal_byref_scalar_def(variable_def_member_def_get(mbr))
               : VARIABLE_DEF_NONE;
    code = jal_static_scalar_tag(def);
    if (code < 0) {
      return -1;
    }
    return variable_def_flag_test(sdef, VARIABLE_DEF_FLAG_OPENARRAY)
      ? (int) (BYREF_TAG_ARRAY | (unsigned) code)
      : code;
  }
  if (sdef && variable_is_array(av)) {
    mbr  = variable_def_member_get(sdef);
    def  = mbr ? jal_byref_scalar_def(variable_def_member_def_get(mbr))
               : VARIABLE_DEF_NONE;
    code = jal_static_scalar_tag(def);
    if (code < 0) {
      /* an array of a type with no element code (bit, record, pointer):
       * still an array, but no element predicate can be true */
      return JAL_VALUE_TAG_ARRAY_OTHER;
    }
    return (int) (BYREF_TAG_ARRAY | (unsigned) code);
  }
  def = value_def_get(val);
  if (def && (VARIABLE_DEF_TYPE_NONE == variable_def_type_get(def))) {
    def = VARIABLE_DEF_NONE;
  }
  if (!def && value_is_const(val)) {
    return jal_const_type_tag(val);
  }
  if (def && value_is_const(val)
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_UNIVERSAL)) {
    /* a bare numeric literal: its 16-byte universal def is the constant
     * carrier, not the value's type */
    return jal_const_type_tag(val);
  }
  if (!def) {
    def = sdef;
  }
  return jal_static_scalar_tag(def);
}

/* Hidden byref type tag: size/type code + STRING/ARRAY/SIGNED.
 * Computed from the ACTUAL's type before the call-site view rewrites the
 * value.  An array carries its element code + ARRAY; a pointer carries its
 * pointee code, because the formal aliases the pointee: a pointer-to-byte is
 * a byte view and a pointer-to-string a string. */
static unsigned jal_call_byref_tag(value_t val)
{
  variable_t            av;
  variable_def_t        def;
  variable_def_t        sdef;
  variable_def_member_t mbr;

  if (!val) {
    return BYREF_TAG_BYTE;
  }
  if (value_dflag_test(val, VARIABLE_DEF_FLAG_STRING)
      || value_dflag_test(val, VARIABLE_DEF_FLAG_STRING_DYNAMIC)
      || jal_string_pointer_is(val)) {
    return BYREF_TAG_STRING;
  }
  av = value_variable_get(val);
  if (av) {
    sdef = variable_def_get(av);
    if (variable_is_pointer(av)) {
      def = 0;
      mbr = sdef ? variable_def_member_get(sdef) : 0;
      if (mbr) {
        def = jal_byref_scalar_def(variable_def_member_def_get(mbr));
      }
      return jal_byref_type_code(def) | jal_byref_signed_bit(def);
    }
    if (variable_is_array(av)) {
      def = 0;
      mbr = sdef ? variable_def_member_get(sdef) : 0;
      if (mbr) {
        def = jal_byref_scalar_def(variable_def_member_def_get(mbr));
      }
      return BYREF_TAG_ARRAY | jal_byref_type_code(def)
        | jal_byref_signed_bit(def);
    }
  }
  def = value_def_get(val);
  if (!def) {
    def = variable_def_get(av);
  }
  return jal_byref_type_code(def) | jal_byref_signed_bit(def);
}

/* T6: record the tag constancy for the formal's hidden `_<formal>_tag`
 * member (formal member index ii - 1) at a direct call site. */
static void jal_call_byref_tag_record(value_t call_val, size_t ii,
    unsigned tag)
{
  pfile_proc_t *callee = call_val ? value_proc_get(call_val) : PFILE_PROC_NONE;
  value_t       tv;

  if (!callee || (PFILE_PROC_NONE == callee)) {
    return;
  }
  tv = pfile_proc_param_get(callee, ii - 1);
  if (tv) {
    variable_byref_tag_record(value_variable_get(tv), (int) tag);
  }
}

/* A byref formal's hidden count is a BYTE size.  A pointer actual's
 * value_ct is the number of POINTEE elements, so scale it by the pointee
 * width for the wide-pointee path (a byte pointer stays unchanged).  A
 * zero/unknown count means one pointee element. */
static value_t jal_call_byref_pointer_count(pfile_t *pf, variable_def_t def,
    value_t val, value_t ct_val)
{
  variable_def_t        pdef;
  variable_def_member_t pmbr;
  variable_sz_t         psz;
  value_t               nct;
  unsigned long         n;

  if (!variable_def_flag_test(def, VARIABLE_DEF_FLAG_BYREF)
      || !val || !ct_val || !value_is_const(ct_val)
      || (VARIABLE_DEF_TYPE_POINTER != value_type_get(val))) {
    return ct_val;
  }
  pmbr = variable_def_member_get(value_def_get(val));
  pdef = pmbr ? variable_def_member_def_get(pmbr) : VARIABLE_DEF_NONE;
  pdef = jal_byref_scalar_def(pdef);
  psz = pdef ? variable_def_sz_get(pdef) : 1;
  if (psz <= 1) {
    return ct_val;
  }
  n = (unsigned long) value_const_get(ct_val);
  if (!n) {
    n = 1;
  }
  nct = pfile_constant_get(pf, n * psz, value_def_get(ct_val));
  if (nct) {
    value_release(ct_val);
    return nct;
  }
  return ct_val;
}

/* A formal passed on to a callee that writes through the receiving formal
 * is itself stored through, so the caller's const check sees the write. */
static void jal_call_formal_store_note(pfile_t *pf, variable_def_t def,
    size_t ii, value_t val, value_t call_val)
{
  pfile_proc_t *callee;
  pfile_proc_t *me;
  variable_t    av;
  variable_t    fvar = VARIABLE_NONE;
  boolean_t     writes;
  size_t        ct;
  size_t        pi;

  if (!val || !call_val
      || (VARIABLE_DEF_TYPE_FUNCTION != value_type_get(call_val))) {
    return;
  }
  callee = value_proc_get(call_val);
  if (!callee || (PFILE_PROC_NONE == callee) || (0 == ii)
      || (ii > pfile_proc_param_ct_get(callee))) {
    return;
  }
  {
    value_t fval = pfile_proc_param_get(callee, ii);

    fvar = fval ? value_variable_get(fval) : VARIABLE_NONE;
  }
  writes = variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT)
    || (fvar && (VARIABLE_NONE != fvar)
        && jal_string_formal_stored_get(callee, fvar));
  if (!writes) {
    return;
  }
  av = value_variable_get(val);
  if (!av || (VARIABLE_NONE == av)) {
    return;
  }
  me = pfile_proc_active_get(pf);
  if (!me || (PFILE_PROC_NONE == me)) {
    return;
  }
  ct = pfile_proc_param_ct_get(me);
  while (av && (VARIABLE_NONE != av)) {
    for (pi = 0; pi < ct; pi++) {
      value_t    pval = pfile_proc_param_get(me, pi);
      variable_t pvar = pval ? value_variable_get(pval) : VARIABLE_NONE;

      if (pvar && (VARIABLE_NONE != pvar) && (pvar == av)) {
        jal_string_formal_store_note(pf, pvar);
        return;
      }
    }
    av = variable_master_get(av);
  }
}

/* OUT formal: a PUT procedure (its 'put is called after the callee
 * returns, value in tow) or a plain lvalue */
static void jal_call_out_param_parse(pfile_t *pf, const char *ptr, variable_def_t def, size_t ii, size_t param_ct, value_t *parms, value_t *put_parms, boolean_t need_ct, boolean_t need_tag, value_t call_val, size_t *clone_mask)
{
  value_t val;
  boolean_t str_refused = BOOLEAN_FALSE;
  boolean_t str_view = BOOLEAN_FALSE;
  boolean_t str_cloned = BOOLEAN_FALSE;
  value_t str_rt_len = VALUE_NONE;
  unsigned byref_tag = 0;

  /* this needs to be a simple variable or PUT procedure */
  value_t jvals[JAL_VAL_TYPE_CT];

  jal_value_find(pf, ptr, jvals);

  if (jvals[JAL_VAL_TYPE_PUT]) {
    variable_def_t        put_def;
    variable_def_member_t put_mbr;
    value_t               tval;

    val = jvals[JAL_VAL_TYPE_PUT];
    value_lock(val);
    tval = variable_def_flag_test(def, VARIABLE_DEF_FLAG_IN)
      ? jal_parse_value(pf, JAL_PARSE_VALUE_TYPE_RVALUE)
      : VALUE_NONE;
    if (put_parms && (ii < param_ct)) {
      put_parms[ii] = val;
    } else {
      value_release(val);
    }
    if (!tval || !value_is_temp(tval)) {
      put_def = value_def_get(val); /* this should be a function */
      put_mbr = variable_def_member_get(put_def);
      put_mbr = variable_def_member_link_get(put_mbr);
      put_def = variable_def_member_def_get(put_mbr);
      val = pfile_value_temp_get_from_def(pf, put_def);
      if (tval) {
        pfile_cmd_op_add(pf, OPERATOR_ASSIGN, &val, tval, VALUE_NONE);
        value_release(tval);
      }
    } else {
      val = tval;
    }
    put_def = value_def_get(val);
    put_def = variable_def_flags_change(put_def,
        variable_def_flags_get_all(put_def)
        | VARIABLE_DEF_FLAG_OUT);
    value_def_set(val, put_def);
    if (!tval) {
      pf_token_get(pf, PF_TOKEN_NEXT);
    }
  } else {
    val = jal_parse_value(pf, JAL_PARSE_VALUE_TYPE_LVALUE);
    if (value_is_const(val)) {
      pfile_log(pf, PFILE_LOG_ERR, "%s cannot be a constant",
          value_name_get(val));
    } else if (value_vflag_test(val, VARIABLE_FLAG_READ)
      && !value_vflag_test(val, VARIABLE_FLAG_WRITE)) {
      pfile_log(pf, PFILE_LOG_ERR, "cannot read %s",
        value_name_get(val));
    }
    while (jal_parse_structure(pf, &val)
      || jal_parse_subscript(pf, &val, NULL))
      ; /* null body */
  }
  jal_call_formal_store_note(pf, def, ii, val, call_val);
  if (val && value_flag_test(val, VALUE_FLAG_STRING_RAGGED_VIEW)
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "a runtime-indexed ragged string is read-only and cannot be passed "
        "to an out or in out formal");
  }
  if (variable_def_flag_test(def, VARIABLE_DEF_FLAG_BYREF)) {
    value_t view;

    byref_tag = jal_call_byref_tag(val);
    view = jal_call_byref_scalar_view(pf, val);
    if (view) {
      value_release(val);
      val = view;
    }
  }
  /* A `var pointer p as var string` actual for an `in out` (or `out`)
   * dynamic-string formal: pass the HANDLE VIEW -- the pointee def plus the
   * pointer flag, indirect -- so the OUT copy writes the (possibly
   * reallocated) handle THROUGH the pointer instead of into `p` itself.
   * Without this the actual keeps its POINTER def and the check below
   * reports a bare `type mismatch`, which is why `bump(p)` never compiled
   * and the outlined `string_put` had to keep pointer store sites inline.
   * The IN side (the caller's parameter loop) applies the same view. */
  if (val
      && (VARIABLE_DEF_TYPE_POINTER == value_type_get(val))
      && jal_string_pointer_is(val)
      && variable_def_flag_test(def,
           VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
    value_dereference(val);
  }
  /* A STRING actual into an out/in-out open byte-array formal first tries
   * the STRING-FLAVORED CLONE (docs/fixes/
   * string_clone_design_20261105.md): the callee's body re-parsed with
   * this formal as a string handle, giving it the full string semantics
   * (the append rule at COUNT, live COUNT, growth through the handle --
   * no taint gate needed, movement is handled per access).  The value
   * then stays the string and the call is re-routed to the clone. */
  if (val
      && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_OPENARRAY)) {
    /* an actual that is ITSELF an open-array formal of the active
     * procedure needs the string flavor too when it is re-passed here:
     * the payload view's base cannot be handed on (the pass-on refusal),
     * but the clone's string formal composes.  The formal itself is
     * array-flavored in the generic body, so this fires for ANY actual
     * of an in/out open-array formal -- the membership test below makes
     * it a no-op for ordinary actuals */
    variable_t avar = value_variable_get(val);

    if (avar && (VARIABLE_NONE != avar)) {
      pfile_proc_t *me = pfile_proc_active_get(pf);

      if (me && (PFILE_PROC_NONE != me)) {
        size_t ct = pfile_proc_param_ct_get(me);
        size_t pi;

        for (pi = 0; pi < ct; pi++) {
          value_t    pval = pfile_proc_param_get(me, pi);
          variable_t pvar = pval ? value_variable_get(pval)
            : VARIABLE_NONE;

          if (pvar == avar) {
            jal_string_formal_store_note(pf, pvar);
            break;
          }
        }
      }
    }
  }
  /* A STRING actual into an out/in-out open byte-array formal is a CLONE
   * candidate: the body re-parsed with THIS formal as a string handle gets
   * the full string semantics (the append rule at COUNT, live COUNT,
   * growth through the handle).  The decision is PER FORMAL -- this
   * formal's member bit goes into the call's flavour mask -- so a call may
   * mix string and array actuals: only the masked formals are re-flavored
   * and have their count slot dropped; every other formal keeps its
   * pointer/view marshalling in the same clone variant
   * (docs/investigations/string_clone_design_20261105.md). */
  if (val
      && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_OPENARRAY)
      && (jal_string_is_dynamic(val) || jal_string_pointer_is(val))
      && clone_mask
      && call_val
      && (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val))) {
    pfile_proc_t *callee = value_proc_get(call_val);
    boolean_t     eligible;
    boolean_t     stored;

    /* read-only formals keep the payload view: the clone wrapper would be
     * pure duplication when the body never assigns through this formal
     * (the note is taken when the body's assignment target resolves into
     * the formal) */
    stored = (callee && (PFILE_PROC_NONE != callee)
        && (ii > 0) && (ii <= pfile_proc_param_ct_get(callee))
        && jal_string_formal_stored_get(callee,
             value_variable_get(pfile_proc_param_get(callee, ii))));
    eligible = stored && jal_proc_strclone_eligible(callee);

    if (eligible && (ii >= JAL_PROC_STRCLONE_MASK_BITS)) {
      /* The mask names the formal's DEFINITION MEMBER, and a formal past
       * the mask's last bit cannot be re-flavored.  Falling through to the
       * payload view would silently drop the append rule (the generic
       * body's store at COUNT writes past the string and COUNT never
       * changes), so refuse the shape instead of compiling it. */
      pfile_log(pf, PFILE_LOG_ERR,
          "cannot pass the string %s to `%s`: too many parameters for the "
          "string clone (member %u is past the %u-member mask; about 31 "
          "open-array formals fit)",
          value_name_get(val),
          callee ? pfile_proc_tag_get(callee) : "?",
          (unsigned) ii, (unsigned) JAL_PROC_STRCLONE_MASK_BITS);
      value_release(val);
      val = VALUE_NONE;
      str_refused = BOOLEAN_TRUE;
    } else if (eligible) {
      value_t    fval = VALUE_NONE;
      variable_t fvar = VARIABLE_NONE;

      /* the clone's formal is a handle COPY: a callee that can move THIS
       * string through another name (the actual variable itself, an
       * unnamed pointer target, or another formal) would leave the copy
       * stale and the next write through it corrupts the heap.  Such a
       * callee is not cloned; the view/refusal below reports it
       * (docs/fixes/fix_string_arg_clone_alias.md). */
      if ((ii > 0) && (ii <= pfile_proc_param_ct_get(callee))) {
        fval = pfile_proc_param_get(callee, ii);
        fvar = fval ? value_variable_get(fval) : VARIABLE_NONE;
      }
      if (!jal_string_grow_aliases_other(callee, fvar, val)
          && (!variable_def_flag_test(def, VARIABLE_DEF_FLAG_BYREF)
            || pfile_proc_flag_test(callee, PFILE_PROC_FLAG_BYREF_CLONE))) {
        *clone_mask |= ((size_t) 1 << ii);
        str_cloned = BOOLEAN_TRUE;
        if (jal_string_pointer_is(val)) {
          /* the clone's formal is a string handle: pass the designated
           * handle (the copy-back writes the possibly-reallocated handle
           * back THROUGH the pointer) */
          value_dereference(val);
        }
      }
    }
  }
  /* A string actual into an open byte-array formal has no writable path:
   * the OUT direction marshals nothing (the snapshot lives in the IN
   * parser), so the callee would write through the string's HANDLE as if
   * it were the array and silently corrupt the heap.  Hand it over as a
   * payload VIEW instead -- the heap array with a staged base offset, the
   * callee writes through the formal's runtime chunk map -- but only into
   * a callee that cannot move the source string (same gate as the
   * IN-direction by-ref: the body must be parsed, no reallocation, no
   * task/reentrant frame).  Everything else keeps the refusal below. */
#if JALV2_STRING_ARG_VIEW
  if (!str_cloned
      && val
      && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)
      && (value_dflag_test(val, VARIABLE_DEF_FLAG_STRING)
          || jal_string_pointer_is(val))
      && (jal_string_is_dynamic(val) || jal_string_pointer_is(val))
      && call_val
      && (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val))) {
    pfile_proc_t *callee = value_proc_get(call_val);

    if (callee
        && (PFILE_PROC_NONE != callee)
        && label_flag_test(pfile_proc_label_get(callee),
             LABEL_FLAG_DEFINED)
        && !jal_string_grow_aliases(callee, val)
        && !pfile_proc_flag_test(callee, PFILE_PROC_FLAG_TASK)
        && !pfile_proc_flag_test(callee, PFILE_PROC_FLAG_REENTRANT)) {
      value_t len = VALUE_NONE;
      value_t hv;

      hv = jal_string_arg_payload_view(pf, val, &len);
      if (hv) {
        str_rt_len = len;
        value_release(val);
        val = hv;
        str_view = BOOLEAN_TRUE;
      }
    }
  }
#endif
  if (!str_cloned
      && val
      && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)
      && (value_dflag_test(val, VARIABLE_DEF_FLAG_STRING)
          || jal_string_pointer_is(val))) {
    pfile_log(pf, PFILE_LOG_ERR,
      "cannot pass the string %s to an `out`/`in out` array parameter: "
      "writes through it would corrupt the string", value_name_get(val));
    value_release(val);
    val = VALUE_NONE;
    str_refused = BOOLEAN_TRUE;
  }
  if (!str_refused
      && !((variable_def_type_is_number(variable_def_type_get(def))
      && value_is_number(val))
      || variable_def_is_same(def, value_def_get(val))
      /* open-array OUT formal (a POINTER built from `byte out a[]`):
       * an array actual of matching elements is legal, exactly like the
       * IN direction */
      || (val
          && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
          && (VARIABLE_DEF_TYPE_ARRAY
              == variable_def_type_get(value_def_get(val)))
          && variable_def_is_same(
              variable_def_member_def_get(
                variable_def_member_get(def)),
              variable_def_member_def_get(
                variable_def_member_get(value_def_get(val)))))
      /* the payload view on a FLAT target hands over a pointer built by
       * the coercion above -- the only pointer actual an out formal takes */
      || (str_view
          && val
          && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
          && (VARIABLE_DEF_TYPE_POINTER == value_type_get(val)))
      /* the string clone: the value stays a string, bound to the clone's
       * string-flavored formal */
      || (str_cloned
          && val
          && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
          && (value_dflag_test(val, VARIABLE_DEF_FLAG_STRING)
              || jal_string_pointer_is(val)))
      /* a user POINTER actual for an OPEN-ARRAY formal of the same
       * pointee: the formal stores the ADDRESS VALUE, and the back end's
       * PTR_LOOKUP store writes through it (linear pointer store) */
      || (val
          && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
          && (VARIABLE_DEF_TYPE_POINTER
              == variable_def_type_get(value_def_get(val)))
          && !variable_def_flag_test(value_def_get(val),
               VARIABLE_DEF_FLAG_OPENARRAY)
          && !jal_string_pointer_is(val)
          && !str_view && !str_cloned
          && variable_def_member_get(def)
          && variable_def_member_get(value_def_get(val))
          && !variable_def_flag_test(
               variable_def_member_def_get(
                 variable_def_member_get(value_def_get(val))),
               VARIABLE_DEF_FLAG_CONST)
          /* a 32-bit target's indirect element store is 4 bytes wide:
           * a >4-byte element stays refused there (the 16-bit cores take
           * every width -- qword is witnessed) */
          && variable_def_is_same(
               variable_def_member_def_get(variable_def_member_get(def)),
               variable_def_member_def_get(
                 variable_def_member_get(value_def_get(val)))))
      /* a byref formal is a raw BYTE view: accept a pointer of any
       * pointee width; the tag records the pointee type */
      || (val
          && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
          && (VARIABLE_DEF_TYPE_POINTER
              == variable_def_type_get(value_def_get(val)))
          && variable_def_flag_test(def, VARIABLE_DEF_FLAG_BYREF)
          && !variable_def_flag_test(value_def_get(val),
               VARIABLE_DEF_FLAG_OPENARRAY)
          && !jal_string_pointer_is(val)
          && !str_view && !str_cloned
          && variable_def_member_get(def)
          && variable_def_member_get(value_def_get(val))
          && jal_byref_pointer_pointee_ok(val)
          && !jal_byref_pointer_pointee_const(val)))) {
    pfile_log(pf, PFILE_LOG_ERR, "type mismatch");
    value_release(val);
    val = VALUE_NONE;
  } else if (val
      && !str_refused && !str_view && !str_cloned
      && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
      && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(value_def_get(val)))
      && !variable_def_flag_test(value_def_get(val), VARIABLE_DEF_FLAG_OPENARRAY)
      && !jal_string_pointer_is(val)
      && variable_def_member_get(value_def_get(val))
      && !variable_def_flag_test(
           variable_def_member_def_get(
             variable_def_member_get(value_def_get(val))),
           VARIABLE_DEF_FLAG_CONST)
      ) {
    pfile_proc_t *callee = value_proc_get(call_val);

    if (callee) {
      value_t    fval = pfile_proc_param_get(callee, ii);
      variable_t fvar = fval ? value_variable_get(fval) : VARIABLE_NONE;

      if (fvar && (VARIABLE_NONE != fvar)) {
        variable_flag_set(fvar, VARIABLE_FLAG_PTR_LOOKUP);
      }
    }
  }
  if (val && variable_def_flag_test(def, VARIABLE_DEF_FLAG_OPENARRAY)
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT)
      && value_is_array(val)) {
    /* same address-escape rule as an IN open array: keep the target in RAM */
    variable_t av;

    av = value_variable_get(val);
    pfile_pointer_bind_target_note(av);
    if (av) {
      variable_use_ct_bump(av, CTR_BUMP_INCR);
    }
  }
  if (parms && (ii < param_ct)) {
    parms[ii] = val;
    if (val && need_ct) {
      /* the hidden _<name>_count slot precedes the pointer (same fill as
       * the IN direction): a fixed array's element count, or the actual
       * formal's own _count when it is an open-array formal */
      char *ct_name;

      ptr     = value_name_get(val);
      ct_name = MALLOC(8 + strlen(ptr));
      if (!ct_name) {
        pfile_log_syserr(pf, ENOMEM);
      } else {
        value_t ct_val;

        sprintf(ct_name, "_%s_count", ptr);
        ct_val = pfile_value_find(pf, PFILE_LOG_NONE, ct_name);
        if (!ct_val) {
          ct_val = pfile_constant_get(pf, value_ct_get(val),
            VARIABLE_DEF_NONE);
        }
        if (str_rt_len) {
          /* string payload view: the count is the runtime length, not the
           * heap capacity the array actual would report */
          value_release(ct_val);
          ct_val = str_rt_len;
          str_rt_len = VALUE_NONE;
        }
        if (str_cloned) {
          /* the clone DROPPED this formal's count member: the tail rebuilds
           * the parameter array without it (the mask names the formal) */
          value_release(ct_val);
          ct_val = VALUE_NONE;
        }
        ct_val = jal_call_byref_pointer_count(pf, def, val, ct_val);
        if (need_tag) {
          parms[ii - 2] = ct_val;
          parms[ii - 1] = pfile_constant_get(pf, byref_tag,
              VARIABLE_DEF_NONE);
          jal_call_byref_tag_record(call_val, ii, byref_tag);
        } else {
          parms[ii - 1] = ct_val;
        }
        FREE(ct_name);
      }
    }
  } else {
    value_release(val);
  }
  jal_value_release(jvals);

}

/* IN formal: parse the expression, apply the optional-empty-string
 * sentinel, marshal string actuals (byte-buffer + runtime length,
 * literal staging), type-check, and fill the hidden _count slot */
/* A byref formal is a raw byte-array alias of the ACTUAL's storage.  Convert
 * a scalar or fixed-size array actual into a temp byte[sz] that overlays it
 * (the `at` shape), so the open-array assign stores the actual's ADDRESS and
 * the hidden count is the byte size.  Strings (payload marshalling),
 * pointers (pointee alias) and packed bits are left to their existing paths. */
static value_t jal_call_byref_scalar_view(pfile_t *pf, value_t actual)
{
  variable_t      av;
  variable_sz_t   sz;
  variable_def_t  sdef;
  variable_def_t  bdef;
  variable_def_t  adef;
  variable_def_t  mdef;
  variable_def_member_t mbr;
  value_t         buf;
  char            nbuf[32];
  result_t        rc;

  av = value_variable_get(actual);
  if (!av) {
    return VALUE_NONE;
  }
  sdef = variable_def_get(av);
  if (sdef && variable_def_flag_test(sdef,
        VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
    /* a string actual keeps its payload marshalling (the open-array
     * string view/snapshot), not a raw alias of the handle */
    return VALUE_NONE;
  }
  if (variable_is_pointer(av)) {
    /* a pointer actual aliases its POINTEE through the open-array
     * pointer path, not the pointer slot */
    return VALUE_NONE;
  }
  if (variable_is_array(av)) {
    unsigned long total;

    mbr  = variable_def_member_get(sdef);
    mdef = mbr ? variable_def_member_def_get(mbr) : 0;
    if (!mdef || variable_def_flag_test(mdef, VARIABLE_DEF_FLAG_BIT)) {
      /* packed bits are not bytes: leave the actual to the normal
       * open-array type check */
      return VALUE_NONE;
    }
    /* the value's own size is the array's total byte size for a whole
     * array and the element size for a subscripted actual (buf[i]) --
     * the view aliases exactly the element the caller named */
    total = (unsigned long) value_byte_sz_get(actual);
    if (0 == total) {
      total = (unsigned long) variable_sz_get(av);
    }
    if (total > 255) {
      return VALUE_NONE;
    }
    sz = (variable_sz_t) total;
  } else {
    if (sdef && variable_def_flag_test(sdef, VARIABLE_DEF_FLAG_BIT)) {
      /* a bit is one packed bit, not a writable byte view */
      return VALUE_NONE;
    }
    sz = value_byte_sz_get(actual);
    if (0 == sz) {
      sz = variable_sz_get(av);
    }
    if ((1 != sz) && (2 != sz) && (4 != sz) && (8 != sz) && (16 != sz)) {
      pfile_log(pf, PFILE_LOG_ERR,
          "byref of a %lu-byte scalar is not supported: pass an array",
          (ulong) sz);
      return VALUE_NONE;
    }
  }
  if (!sz || (sz > 255)) {
    return VALUE_NONE;
  }
  bdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
      variable_is_const(av) ? VARIABLE_DEF_FLAG_CONST : VARIABLE_DEF_FLAG_NONE,
      1);
  /* the array def starts at size 0: `variable_def_member_add` below adds
   * the byte size, so the alias is EXACTLY the actual's byte count (a
   * nonzero start leaves one uninitialized trailing byte the ROM-table
   * emit then reads out of bounds) */
  adef = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_NONE, 0);
  if (!bdef || !adef) {
    return VALUE_NONE;
  }
  variable_def_member_add(adef, 0, bdef, (size_t) sz);
  sprintf(nbuf, "_byrefarg%lu", jal_byref_view_seq++);
  rc = pfile_value_alloc(pf, PFILE_VARIABLE_ALLOC_LOCAL, nbuf, adef, &buf);
  if (RESULT_OK != rc) {
    pfile_log_syserr(pf, rc);
    return VALUE_NONE;
  }
  variable_master_set(value_variable_get(buf), av);
  variable_base_set(value_variable_get(buf), 0, 0);
  /* a subscripted actual (buf[i]) names one element, not the array start:
   * carry the element offset on the view value so the call's address
   * computation lands on that element (constant or runtime index) */
  {
    value_t bofs = value_baseofs_get(actual);

    if (bofs) {
      value_baseofs_set(buf, bofs);
    }
  }
  return buf;
}


/* A direct array of byte-sized elements is the JALv2 byte-array idiom.  It is
 * not a fixed string, so the 12-bit open-array specialization has no capacity
 * to use; only a formal that never subscripts its argument (COUNT-only) can
 * still compile through the generic count path. */
static boolean_t jal_call_actual_plain_byte_array(value_t val)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        elem;
  variable_t            var;

  if (!val || jal_string_is_fixed(val) || jal_string_is_dynamic(val)
      || jal_string_pointer_is(val) || value_is_pointer(val)
      || value_flag_test(val, VALUE_FLAG_STRING_RAGGED_VIEW)
      || jal_string_ragged_array_p(val)) {
    return BOOLEAN_FALSE;
  }
  def = value_def_get(val);
  if (!def || (VARIABLE_DEF_TYPE_ARRAY != variable_def_type_get(def))
      || variable_def_flag_test(def, VARIABLE_DEF_FLAG_OPENARRAY)) {
    return BOOLEAN_FALSE;
  }
  mbr = variable_def_member_get(def);
  if (!mbr || variable_def_member_link_get(mbr)) {
    return BOOLEAN_FALSE;
  }
  elem = variable_def_member_def_get(mbr);
  if (!elem
      || (VARIABLE_DEF_TYPE_INTEGER != variable_def_type_get(elem))
      || (1 != variable_def_sz_get(elem))
      || variable_def_flag_test(elem, VARIABLE_DEF_FLAG_BIT)
      || variable_def_flag_test(elem, VARIABLE_DEF_FLAG_STRING)) {
    return BOOLEAN_FALSE;
  }
  var = value_variable_get(val);
  if (var && (VARIABLE_NONE != var) && variable_is_pointer(var)) {
    return BOOLEAN_FALSE;
  }
  return BOOLEAN_TRUE;
}

/* An array of fixed strings (e.g. `const string*3 words[2]`) is not one
 * string argument.  Detect the homogeneous shape so the call site can say
 * "index an element" instead of falling through to a type mismatch or the
 * backend's no-indirect refusal.  Ragged arrays already have their own
 * whole-array diagnostic. */
static boolean_t jal_call_actual_array_of_strings(value_t val)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        elem;
  variable_def_member_t embr;
  variable_def_t        eedef;

  if (!val || value_is_pointer(val)
      || jal_string_pointer_is(val)
      || jal_string_ragged_array_p(val)
      || value_flag_test(val, VALUE_FLAG_STRING_RAGGED_VIEW)) {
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
  if (!elem) {
    return BOOLEAN_FALSE;
  }
  if (variable_def_flag_test(elem, VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
    return BOOLEAN_FALSE;
  }
  if (VARIABLE_DEF_TYPE_ARRAY != variable_def_type_get(elem)) {
    /* a single fixed string is an ARRAY whose element is the character;
     * the STRING flag on that character does not make the value an array of
     * strings */
    return BOOLEAN_FALSE;
  }
  if (variable_def_flag_test(elem, VARIABLE_DEF_FLAG_STRING)) {
    return BOOLEAN_TRUE;
  }
  embr = variable_def_member_get(elem);
  eedef = embr ? variable_def_member_def_get(embr) : VARIABLE_DEF_NONE;
  if (eedef) {
    if (variable_def_flag_test(eedef,
          VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
      return BOOLEAN_FALSE;
    }
    if (variable_def_flag_test(eedef, VARIABLE_DEF_FLAG_STRING)) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

static void jal_call_in_param_parse(pfile_t *pf, const char *ptr, variable_def_t def, size_t ii, size_t param_ct, value_t *parms, boolean_t need_ct, boolean_t need_tag, flag_t flags, value_t call_val, size_t *fix_mask, variable_const_t *fix_caps)
{
  value_t val;

  /* this must be IN only! */
  boolean_t      ok;
  variable_def_t vdef;
  boolean_t      suppress_ptr_deref;
  boolean_t      opt_sentinel;
  boolean_t      fixed_candidate;
  boolean_t      string_param_skip;
  boolean_t      text_array_diag;
  value_t        str_rt_len = VALUE_NONE;
  unsigned       byref_tag = 0;

  fixed_candidate = BOOLEAN_FALSE;
  string_param_skip = BOOLEAN_FALSE;
  text_array_diag = BOOLEAN_FALSE;
  opt_sentinel = BOOLEAN_FALSE;
  suppress_ptr_deref = jal_formal_def_is_data_pointer_non_callable(
      def);
  if (suppress_ptr_deref) {
    pfile_parse_call_data_ptr_arg_push(pf);
  }
  val = jal_parse_expr(pf);
  if (suppress_ptr_deref) {
    pfile_parse_call_data_ptr_arg_pop(pf);
  }
  /* a DYNAMIC (heap) string has no byte-array view: refusing it from a
   * plain open-array formal (`byte in arr[]`) keeps the JALv2 byte-array
   * idiom (`const byte s[] = "..."`, `var byte s[]`) and the string-flavor
   * path, while pointing the new heap-string case at `byref in arr[]`. */
  if (val
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_OPENARRAY)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_BYREF)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)
      && jal_string_is_dynamic(val)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "a dynamic string cannot be passed to an open array formal "
        "(e.g. `byte in arr[]`): use `byref in arr[]`");
  }
  /* A const actual is a lookup table in ROM.  Passing it to a formal the
   * callee stores through would write ROM (jalv2 refuses this as an
   * assignment to a lookup table), so refuse at the call site.  A
   * read-only callee still takes the const table. */
  if (val
      && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_IN)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT)
      && value_is_const(val)
      && (value_is_array(val) || value_is_pointer(val))
      && call_val
      && (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val))) {
    pfile_proc_t *callee = value_proc_get(call_val);

    if (callee && (PFILE_PROC_NONE != callee) && (ii > 0)
        && (ii <= pfile_proc_param_ct_get(callee))) {
      value_t    fval = pfile_proc_param_get(callee, ii);
      variable_t fvar = fval ? value_variable_get(fval) : VARIABLE_NONE;

      if (fvar && (VARIABLE_NONE != fvar)
          && jal_string_formal_stored_get(callee, fvar)) {
        pfile_log(pf, PFILE_LOG_ERR,
          "cannot pass the const array %s to a formal the callee writes "
          "through", value_name_get(val));
      }
    }
  }
  if (val
      && value_flag_test(val, VALUE_FLAG_STRING_RAGGED_VIEW)
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_OPENARRAY)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "runtime-indexed ragged string cannot be passed to a fixed string "
        "formal; use a constant element index");
  }
  jal_call_formal_store_note(pf, def, ii, val, call_val);
  if (val && value_flag_test(val, VALUE_FLAG_STRING_RAGGED_VIEW)
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_OPENARRAY)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT)
      && !str_rt_len) {
    /* a runtime-indexed ragged element is a const sub-array with no static
     * lookup table; an open-array formal needs it staged into local RAM */
    value_t staged;

    str_rt_len = jal_string_const_text_len_value_get(pf, val);
    staged = jal_string_ragged_arg_byte_array(pf, val);
    if (staged) {
      value_release(val);
      val = staged;
    }
  }
  /* A direct fixed-string actual on the 12-bit core can use a fixed-width
   * specialization of an open byte-array formal: the 12-bit core cannot
   * carry the pointer view for a runtime subscript, but the capacity is
   * known from the actual.  Only read-only formals take this path; the call
   * is re-routed to a clone whose formal is a direct STRING*N. */
  if (val
      && fix_mask && fix_caps
      && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_OPENARRAY)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_IN)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_VOLATILE)
      && (ii > 0) && (ii < JAL_PROC_STRCLONE_MASK_BITS)
      && jal_string_12bit_fixed_runtime_base_p(pf, val)
      && call_val
      && (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val))) {
    pfile_proc_t         *callee;
    variable_def_member_t pmbr;
    variable_def_t        pdef;
    value_t               fval;
    variable_t            fvar;
    variable_const_t      cap;
    boolean_t             read_only;

    callee   = value_proc_get(call_val);
    fval     = VALUE_NONE;
    fvar     = VARIABLE_NONE;
    read_only = BOOLEAN_FALSE;
    pmbr = variable_def_member_get(def);
    pdef = pmbr ? variable_def_member_def_get(pmbr) : VARIABLE_DEF_NONE;
    if (callee && (PFILE_PROC_NONE != callee)
        && jal_proc_strclone_eligible(callee)
        && pdef
        && (VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(pdef))
        && (1 == variable_def_sz_get(pdef))
        && !variable_def_flag_test(pdef, VARIABLE_DEF_FLAG_BIT)
        && (ii <= pfile_proc_param_ct_get(callee))) {
      fval = pfile_proc_param_get(callee, ii);
      fvar = fval ? value_variable_get(fval) : VARIABLE_NONE;
      if (fvar && (VARIABLE_NONE != fvar)) {
        read_only = jal_string_formal_stored_get(callee, fvar)
          ? BOOLEAN_FALSE : BOOLEAN_TRUE;
      }
    }
    cap = (variable_const_t) value_ct_get(val);
    if (read_only && (cap > 0)) {
      if (value_is_const(val)) {
        value_t cell;

        cell = jal_string_stage_fixed_cell(pf, val,
            (variable_sz_t) cap);
        if (cell) {
          value_release(val);
          val             = cell;
          fixed_candidate = BOOLEAN_TRUE;
        }
      } else {
        fixed_candidate = BOOLEAN_TRUE;
      }
      if (fixed_candidate) {
        *fix_mask |= ((size_t) 1 << ii);
        fix_caps[ii] = cap;
      }
    }
  }
  /* 12-bit text support: these are the forms that cannot be specialized
   * and would otherwise fall through to the backend's generic no-indirect
   * error (or, for a byref actual, the byref refusal).  Diagnose the
   * supported forms at the call site instead. */
  if (val
      && fix_mask && fix_caps
      && jal_string_core_is_12bit(pf)
      && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_OPENARRAY)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_IN)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_VOLATILE)
      && (ii > 0) && (ii < JAL_PROC_STRCLONE_MASK_BITS)
      && call_val
      && (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val))) {
    pfile_proc_t         *callee;
    variable_def_member_t pmbr;
    variable_def_t        pdef;
    value_t               fval;
    variable_t            fvar;
    variable_const_t      cap;
    boolean_t             read_only;
    boolean_t             subscripted;
    boolean_t             fixed_actual;
    boolean_t             plain_array;
    boolean_t             string_array;
    char                  msg[512];

    callee      = value_proc_get(call_val);
    pmbr        = variable_def_member_get(def);
    pdef        = pmbr ? variable_def_member_def_get(pmbr)
      : VARIABLE_DEF_NONE;
    fval        = VALUE_NONE;
    fvar        = VARIABLE_NONE;
    read_only   = BOOLEAN_FALSE;
    subscripted = BOOLEAN_FALSE;
    fixed_actual = BOOLEAN_FALSE;
    plain_array = BOOLEAN_FALSE;
    string_array = BOOLEAN_FALSE;
    if (callee && (PFILE_PROC_NONE != callee) && pdef
        && (VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(pdef))
        && (1 == variable_def_sz_get(pdef))
        && !variable_def_flag_test(pdef, VARIABLE_DEF_FLAG_BIT)
        && (ii <= pfile_proc_param_ct_get(callee))) {
      fval = pfile_proc_param_get(callee, ii);
      fvar = fval ? value_variable_get(fval) : VARIABLE_NONE;
      if (fvar && (VARIABLE_NONE != fvar)) {
        read_only = jal_string_formal_stored_get(callee, fvar)
          ? BOOLEAN_FALSE : BOOLEAN_TRUE;
        subscripted = jal_string_formal_subscripted_get(callee, fvar);
      }
    }
    if (fvar && (VARIABLE_NONE != fvar)) {
      string_array = jal_call_actual_array_of_strings(val);
      fixed_actual = jal_string_12bit_fixed_runtime_base_p(pf, val);
      plain_array  = jal_call_actual_plain_byte_array(val);
      if (string_array) {
        sprintf(msg,
          "12-bit core: an array of strings cannot be passed as one text "
          "argument to open-array formal '%s' of '%s'; pass a constant "
          "element", variable_name_get(fvar),
          pfile_proc_tag_get(callee));
        pfile_cmd_log_add_flags(pf, PFILE_LOG_ERR, strlen(msg), msg,
            CMD_FLAG_PRE_CODEGEN_DIAG);
        string_param_skip = BOOLEAN_TRUE;
        text_array_diag = BOOLEAN_TRUE;
      } else if (fixed_actual) {
        cap = (variable_const_t) value_ct_get(val);
        if (!read_only) {
          sprintf(msg,
            "12-bit core: open-array formal '%s' of '%s' is written "
            "through in the body; only read-only formals are specialized "
            "on this core", variable_name_get(fvar),
            pfile_proc_tag_get(callee));
          pfile_cmd_log_add_flags(pf, PFILE_LOG_ERR, strlen(msg), msg,
            CMD_FLAG_PRE_CODEGEN_DIAG);
          string_param_skip = BOOLEAN_TRUE;
        } else if ((0 == cap) && subscripted) {
          sprintf(msg,
            "12-bit core: cannot pass an empty (zero-capacity) fixed "
            "string to open-array formal '%s' of '%s'; use a non-empty "
            "STRING*N or a string literal",
            variable_name_get(fvar), pfile_proc_tag_get(callee));
          pfile_cmd_log_add_flags(pf, PFILE_LOG_ERR, strlen(msg), msg,
              CMD_FLAG_PRE_CODEGEN_DIAG);
          string_param_skip = BOOLEAN_TRUE;
        }
      } else if (plain_array) {
        if (!read_only) {
          sprintf(msg,
            "12-bit core: open-array formal '%s' of '%s' is written "
            "through in the body; only read-only formals are specialized "
            "on this core", variable_name_get(fvar),
            pfile_proc_tag_get(callee));
          pfile_cmd_log_add_flags(pf, PFILE_LOG_ERR, strlen(msg), msg,
            CMD_FLAG_PRE_CODEGEN_DIAG);
          string_param_skip = BOOLEAN_TRUE;
        } else if (subscripted) {
          sprintf(msg,
            "12-bit core: cannot pass the plain byte array '%s' to "
            "open-array formal '%s' of '%s'; use a fixed STRING*N or a "
            "string literal", value_name_get(val),
            variable_name_get(fvar), pfile_proc_tag_get(callee));
          pfile_cmd_log_add_flags(pf, PFILE_LOG_ERR, strlen(msg), msg,
            CMD_FLAG_PRE_CODEGEN_DIAG);
          string_param_skip = BOOLEAN_TRUE;
        }
      }
    }
  }
  if (variable_def_flag_test(def, VARIABLE_DEF_FLAG_BYREF)) {
    byref_tag = jal_call_byref_tag(val);
    if (!fixed_candidate && !string_param_skip) {
      value_t view;

      view = jal_call_byref_scalar_view(pf, val);
      if (view) {
        value_release(val);
        val = view;
      }
    }
  }
  /* Optional-formal empty-string sentinel: `report("")` on a
   * NON-string OPTIONAL formal means OMITTED -- fill the
   * registered default exactly as a missing trailing argument
   * would (print-style callers pass position-preserving
   * "nothing here" placeholders).  Only the empty const string
   * is the sentinel: a non-empty string keeps the normal type
   * error, a REQUIRED formal never gets the idiom (no
   * registered default), and STRING-typed formals take "" as a
   * real empty string. */
  if (val
      && (ii < param_ct)
      && !(flags & (JAL_PARSE_CALL_FLAG_PUT
          | JAL_PARSE_CALL_FLAG_GET))
      && call_val
      && (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val))
      && value_is_const(val)
      && value_is_array(val)
      && value_dflag_test(val, VARIABLE_DEF_FLAG_STRING)
      && (0 == value_ct_get(val))
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)) {
    jal_opt_default_t *oent;

    oent = jal_opt_default_find(value_def_get(call_val));
    if (oent) {
      jal_opt_default_resolve(pf, oent);
      if ((ii < oent->member_ct) && oent->by_member[ii]) {
        value_t dv;

        dv = value_clone(oent->by_member[ii]);
        if (dv) {
          value_lock(dv);
        }
        value_release(val);
        val         = dv;
        opt_sentinel = BOOLEAN_TRUE;
        if (need_ct && (ii >= 1)
            && ((ii - 1) < oent->member_ct)
            && oent->by_member[ii - 1]) {
          /* open-array formal: the hidden count slot takes the
           * default's registered count (the generic path would
           * rebuild it from the value name) */
          value_t ctv;

          ctv = value_clone(oent->by_member[ii - 1]);
          if (ctv) {
            value_lock(ctv);
          }
          if (parms) {
            value_release(parms[ii - 1]);
            parms[ii - 1] = ctv;
          } else {
            value_release(ctv);
          }
        }
      }
    }
  }
  /* String actual into an open byte-array formal (e.g.
   * print_string(serial, s) with `var string s`, or through a
   * `var pointer p as var string`): marshal the CONTENT -- copy it into a
   * temp byte buffer, and remember the runtime length for the hidden count
   * parameter (the buffer capacity would over-report).  The pointer shape
   * marshals the string it DESIGNATES: the coercion reads the handle
   * fields through the pointer (`jal_string_pointer_is`).
   *
   * A `byref in` formal is a REFERENCE: it must alias the caller's payload,
   * never a copy.  When the payload view is unavailable (the callee may
   * reallocate the string, the callee is not fully known, or the core
   * cannot view the heap) the call is refused instead of falling back to the
   * snapshot.  Value array formals (e.g. `byte in str[]`) keep the
   * snapshot. */
  if (!fixed_candidate
      && !string_param_skip
      && val
      && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
      && (value_dflag_test(val, VARIABLE_DEF_FLAG_STRING)
          || jal_string_pointer_is(val))) {
    boolean_t by_ref = BOOLEAN_FALSE;
    boolean_t byref_in_only;

    byref_in_only = variable_def_flag_test(def, VARIABLE_DEF_FLAG_BYREF)
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_IN)
      && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT);

#if JALV2_STRING_ARG_BYREF
    /* An IN-only open byte-array formal can read the string's PAYLOAD in
     * place: pass `&heap[offset + header]` + COUNT(s) instead of the heap
     * sized `_strargN` snapshot.  Only into a callee that cannot move the
     * source string: its body must be parsed already (a forward call is
     * treated as unsafe) and it must not (transitively) reallocate a heap
     * string.  `in out`/`out` use the same gate with the payload VIEW
     * (docs/fixes/2026/fix_string_arg_view.md); a byref IN formal refuses
     * rather than snapshotting, while a value array formal keeps the
     * snapshot.
     */
    if (variable_def_flag_test(def, VARIABLE_DEF_FLAG_IN)
        && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT)
        && (jal_string_is_dynamic(val) || jal_string_pointer_is(val))
        && call_val
        && (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val))) {
      pfile_proc_t   *callee = value_proc_get(call_val);
      variable_const_t heap_sz = 0;
      value_t         heap_val;

      heap_val = pfile_value_find(pf, PFILE_LOG_NONE, "_string_heap_size");
      if (heap_val) {
        heap_sz = value_const_get(heap_val);
        value_release(heap_val);
      }
      if (callee && (PFILE_PROC_NONE != callee)
          && label_flag_test(pfile_proc_label_get(callee),
               LABEL_FLAG_DEFINED)
          && !jal_string_grow_aliases(callee, val)
          && !pfile_proc_flag_test(callee, PFILE_PROC_FLAG_TASK)
          && !pfile_proc_flag_test(callee, PFILE_PROC_FLAG_REENTRANT)) {
        value_t len  = VALUE_NONE;
        value_t pptr;

        if (heap_sz <= 64U
            && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_BYREF)
            && !variable_def_flag_test(def, VARIABLE_DEF_FLAG_OPENARRAY)) {
          /* SMALL heap: the payload POINTER binds the heap array to a
           * pointer, and the pointer-target rule can only promise a
           * contiguous run -- but every target can place <= 64 bytes in
           * one piece, so the cheap pointer path stays.
           *
           * CLASSIC 14-BIT ARRAY FORMAL (pointer width 2; 12-bit has no
           * strings) is the exception: the same callee body may also serve a
           * banked array actual, and a bare pointer carries no layout, so the
           * body addressed the array linearly and read the wrong byte (the
           * 2026-12-10 mixed small-heap defect).  It takes the payload VIEW
           * so the formal walks its chunks.
           *
           * 14H/PIC18 keep the pointer path here: their runtime-map walk is
           * reliable for the view shapes they already used, but a small-heap
           * byref view mixed with a banked array hits a separate, still-open
           * layout-sensitive defect in that walk (see TODOS.md); the view is
           * not extended to them until that is fixed. */
          pptr = jal_string_arg_payload_ptr(pf, val, &len);
        } else {
          /* LARGER heap (2026-11-05, docs/fixes/2026/fix_string_arg_view.md), or a
           * classic array formal of any size: the payload VIEW -- the heap array +
           * a staged base offset into the formal's runtime chunk map on FSR0
           * cores, the payload pointer on flat 32-bit targets, the baked heap
           * map + per-formal base cell on a classic 14-bit core.  This
           * retires the old "keep the snapshot above 64 bytes" cap: holed
           * heaps now read in place too. */
          pptr = jal_string_arg_payload_view(pf, val, &len);
        }

        if (pptr) {
          str_rt_len = len;
          value_release(val);
          val      = pptr;
          by_ref   = BOOLEAN_TRUE;
        }
      }
    }
#endif
    if (!by_ref && byref_in_only) {
      pfile_log(pf, PFILE_LOG_ERR,
        "cannot pass the string %s by reference: the callee may reallocate "
        "it or a byref string view is not available here; copy the text into "
        "a local array first", value_name_get(val));
      value_release(val);
      val = VALUE_NONE;
    } else if (!by_ref) {
      value_t sbuf = jal_string_arg_byte_array(pf, val);

      if (sbuf) {
        str_rt_len = jal_string_length_value_get(pf, val);
        value_release(val);
        val = sbuf;
      }
    }
  }
  if (value_vflag_test(val, VARIABLE_FLAG_WRITE)
    && !value_vflag_test(val, VARIABLE_FLAG_READ)) {
    pfile_log(pf, PFILE_LOG_ERR, "cannot read from %s",
      value_name_get(val));
  }
  /* Const/fixed string LITERAL actual into a DYNAMIC-string
   * formal: stage the text into a compiler string cell (the
   * chain-cell machinery) and pass the cell -- the formal's
   * def is a heap HANDLE, which a raw literal's plain array
   * def never matches (a 3-char literal only passed by the
   * count==handle-size coincidence; "abc" worked while
   * "ab"/"abcd"/"" all errored). Empty literal: the assign's
   * len-0 path clears the cell -- COUNT(formal) sees 0. */
  if (val
      && (ii < param_ct)
      && value_is_const(val)
      && !jal_string_is_dynamic(val)
      && jal_string_is_source(val)
      && variable_def_flag_test(def, VARIABLE_DEF_FLAG_STRING)) {
    value_t cell;

    if (variable_def_flag_test(def,
          VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
      cell = jal_string_stage_source_cell(pf, val);
    } else if (VARIABLE_DEF_TYPE_ARRAY
        == variable_def_type_get(def)) {
      cell = jal_string_stage_fixed_cell(pf, val,
          (variable_sz_t) variable_def_member_ct_get(
            variable_def_member_get(def)));
    } else {
      cell = VALUE_NONE;
    }
    if (cell) {
      value_release(val);
      val = cell;
    }
  }
  /* A `var pointer p as var string` actual into a dynamic-string formal
   * (`string in`, `string in out`, ...): pass the HANDLE VIEW -- the pointee
   * def plus the pointer flag, indirect -- so the call's IN copy reads the
   * handle THROUGH the pointer and the OUT copy writes the (possibly
   * reallocated) handle back through it.  Without this the actual keeps its
   * POINTER def and the formal comparison below reports a bare
   * `type mismatch`; that is why an in-out call with a pointer actual never
   * compiled, and why the outlined `string_put` had to keep pointer store
   * sites inline. */
  if (val
      && (ii < param_ct)
      && (VARIABLE_DEF_TYPE_POINTER == value_type_get(val))
      && jal_string_pointer_is(val)
      && variable_def_flag_test(def,
           VARIABLE_DEF_FLAG_STRING | VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
    value_dereference(val);
  }
  if (!text_array_diag && (ii < param_ct)) {
    vdef = value_def_get(val);
    ok = variable_def_type_is_number(variable_def_type_get(def))
            && value_is_number(val);
    if (ok) {
      pfile_value_def_type_check(pf, OPERATOR_ASSIGN, def, val,
        VALUE_NONE);
      if (value_is_universal(val)) {
        pfile_value_def_overflow_check(pf, OPERATOR_ASSIGN, def, val);
      }
    }
    ok = ok || variable_def_is_same(def, vdef);
    /* A POINTER actual for an open-array formal of the same pointee (e.g.
     * `check(p)` where `p is big[0]` and the formal is `byte in x[]`).  The
     * formal stores the ADDRESS VALUE, so its element accesses must go
     * through the linear 16-bit pointer path -- bank-crossing safe -- not the
     * baked array layout (which would be the pointer's own storage). */
    ok = ok
      || ((VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
          && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(vdef))
          && variable_def_flag_test(def, VARIABLE_DEF_FLAG_IN)
          && !variable_def_flag_test(vdef, VARIABLE_DEF_FLAG_OPENARRAY)
          && variable_def_member_get(def)
          && variable_def_member_get(vdef)
          && variable_def_is_same(
               variable_def_member_def_get(variable_def_member_get(def)),
               variable_def_member_def_get(variable_def_member_get(vdef))));
    /* A byref formal is a raw BYTE view: the pointer's pointee may be
     * wider (word/dword/qword/oword/float).  The callee indexes it as
     * bytes, re-types via `at`, and the hidden tag records the pointee
     * type, so the pointee defs do not have to match. */
    ok = ok
      || ((VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
          && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(vdef))
          && variable_def_flag_test(def, VARIABLE_DEF_FLAG_BYREF)
          && variable_def_flag_test(def, VARIABLE_DEF_FLAG_IN)
          && !variable_def_flag_test(vdef, VARIABLE_DEF_FLAG_OPENARRAY)
          && variable_def_member_get(def)
          && variable_def_member_get(vdef)
          && jal_byref_pointer_pointee_ok(val));
    if (val
        && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
        && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(vdef))
        && variable_def_flag_test(def, VARIABLE_DEF_FLAG_IN)
        && !variable_def_flag_test(vdef, VARIABLE_DEF_FLAG_OPENARRAY)) {
      pfile_proc_t *callee = value_proc_get(call_val);

      if (callee) {
        value_t    fval = pfile_proc_param_get(callee, ii);
        variable_t fvar = fval ? value_variable_get(fval) : VARIABLE_NONE;

        if (fvar && (VARIABLE_NONE != fvar)) {
          variable_flag_set(fvar, VARIABLE_FLAG_PTR_LOOKUP);
        }
      }
    }
    /*
     * allow the assignment of an array to a pointer
     */
    ok = ok 
      || ((VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))
            && (VARIABLE_DEF_TYPE_ARRAY 
              == variable_def_type_get(vdef))
            && variable_def_is_same(
              variable_def_member_def_get(
                variable_def_member_get(def)
                ),
              variable_def_member_def_get(
                variable_def_member_get(vdef)
                )
              )
            );
    /*
     * if vdef is a one element array, and def is a single element
     * of the same type, allow this
     */
    ok = ok
      || ((VARIABLE_DEF_TYPE_ARRAY == variable_def_type_get(vdef))
        && variable_def_type_is_number(
          variable_def_type_get(def))
        && variable_def_type_is_number(
             variable_def_type_get(
               variable_def_member_def_get(
                 variable_def_member_get(vdef))))
        && (1 == variable_def_member_ct_get(
          variable_def_member_get(vdef))));
    if (!val || !ok) {
      if (val) {
        pfile_log(pf, PFILE_LOG_ERR, "type mismatch");
        value_release(val);
        val = VALUE_NONE;
      }
    }
    if (val && variable_def_flag_test(def, VARIABLE_DEF_FLAG_OPENARRAY)
        && variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT)
        && value_is_array(val)) {
      /* an open-array formal receives the ARRAY ADDRESS: count the target
       * as assigned AND used so it is not folded to CONST (a CONST target
       * makes the pointer ROM-bound and refuses every store) */
      variable_t av;

      av = value_variable_get(val);
      pfile_pointer_bind_target_note(av);
      if (av) {
        variable_use_ct_bump(av, CTR_BUMP_INCR);
      }
    }
  }
  if (val && value_flag_test(val, VALUE_FLAG_STRING_RAGGED_VIEW)
      && !str_rt_len) {
    /* a ragged constant element's length is its text, not the max
     * capacity of the view: pass the text length as the hidden count */
    str_rt_len = jal_string_const_text_len_value_get(pf, val);
  }
  if (parms && (ii < param_ct)) {
    parms[ii] = val;
    if (val && need_ct && !opt_sentinel) {
      char *ct_name;

      ptr     = value_name_get(val);
      ct_name = MALLOC(8 + strlen(ptr));
      if (!ct_name) {
        pfile_log_syserr(pf, ENOMEM);
      } else {
        value_t ct_val;

        sprintf(ct_name, "_%s_count", ptr);
        ct_val = pfile_value_find(pf, PFILE_LOG_NONE, ct_name);
        if (!ct_val) {
          ct_val = pfile_constant_get(pf, value_ct_get(val),
            VARIABLE_DEF_NONE);
        }
        if (str_rt_len) {
          /* string coercion: the count is the runtime length */
          value_release(ct_val);
          ct_val = str_rt_len;
          str_rt_len = VALUE_NONE;
        }
        ct_val = jal_call_byref_pointer_count(pf, def, val, ct_val);
        if (need_tag) {
          parms[ii - 2] = ct_val;
          parms[ii - 1] = pfile_constant_get(pf, byref_tag,
              VARIABLE_DEF_NONE);
          jal_call_byref_tag_record(call_val, ii, byref_tag);
        } else {
          parms[ii - 1] = ct_val;
        }
        FREE(ct_name);
      }
    }
  } else {
    value_release(val);
  }

}

/* fill omitted trailing arguments from the callee's registered
 * defaults (direct calls only -- signatures carry no defaults, so
 * pointer-called procs keep full arity) */
static void jal_call_optional_defaults_fill(pfile_t *pf, value_t call_val, flag_t flags, value_t *parms, size_t param_ct, size_t *pii)
{
  size_t ii = *pii;

  jal_opt_default_t *entry;

  entry = (call_val
      && (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val))
      && !(flags & (JAL_PARSE_CALL_FLAG_PUT | JAL_PARSE_CALL_FLAG_GET)))
    ? jal_opt_default_find(value_def_get(call_val))
    : 0;
  if (entry) {
    size_t kk;

    jal_opt_default_resolve(pf, entry);
    for (kk = ii; kk < param_ct; kk++) {
      if ((kk < entry->member_ct) && entry->by_member[kk]) {
        value_t dv;

        dv = value_clone(entry->by_member[kk]);
        if (dv) {
          value_lock(dv);
        }
        parms[kk] = dv;
        ii++;
      } else {
        break;
      }
    }
  }

  *pii = ii;
}

/* `pragma target enable_cores N` in effect (1 when unset) */
unsigned jal_target_enable_cores_get(pfile_t *pf)
{
  value_t pragma;
  unsigned n;

  n = 1U;
  pragma = pfile_value_find(pf, PFILE_LOG_NONE, "target_enable_cores");
  if (pragma) {
    n = (unsigned) value_const_get(pragma);
    value_release(pragma);
  }
  return (n > 0U) ? n : 1U;
}

/* the `_task_last_core[slot]` cell read by `_task_core(proc())`: created
 * here (parse time) as a byte per slot; jal_task_core_finalize() resizes
 * it to the final slot count before codegen */
value_t jal_task_last_core_cell_get(pfile_t *pf)
{
  value_t        val;
  variable_def_t vdef;
  variable_def_t def;
  unsigned       ct;

  val = pfile_value_find(pf, PFILE_LOG_NONE, "_task_last_core");
  if (val) {
    return val;
  }
  ct = task_alg_slot_ct(pf);
  if (ct < 2U) {
    ct = 2U;
  }
  vdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
      VARIABLE_DEF_FLAG_NONE, 1);
  /* VOLATILE: the back end's dispatcher writes this cell, not JAL
   * p-code, so the block fixup must not const-fold it into ROM */
  def  = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_VOLATILE, 0);
  if (vdef && def) {
    variable_def_member_add(def, 0, vdef, (variable_ct_t) ct);
    val = VALUE_NONE;
    if (RESULT_OK == pfile_value_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL,
        "_task_last_core", def, &val)) {
      variable_flag_set(value_variable_get(val), VARIABLE_FLAG_AUTO);
      return val;
    }
  } else {
    if (vdef) { variable_def_free(vdef); }
    if (def)  { variable_def_free(def); }
  }
  return VALUE_NONE;
}

/* after parsing: grow `_task_last_core` to the final slot count (a
 * `_task_core` use may precede a later task declaration) */
void jal_task_core_finalize(pfile_t *pf)
{
  value_t        val;
  variable_def_t def;
  variable_def_member_t mbr;

  val = pfile_value_find(pf, PFILE_LOG_NONE, "_task_last_core");
  if (!val) {
    return;
  }
  def = value_def_get(val);
  mbr = (def) ? variable_def_member_get(def) : 0;
  if (mbr) {
    (void) variable_def_member_ct_set(def, mbr,
        (variable_ct_t) task_alg_slot_ct(pf));
  }
  value_release(val);
}

/* one `core(<expr>)` clause; the current token is `core`.  Returns the
 * value to store as the task's affinity (VALUE_NONE = no clause).  A
 * constant is checked here; a runtime value is range-checked at run time
 * and clamped to 0 (any core) with a runtime error. */
static value_t jal_parse_task_core_expr(pfile_t *pf)
{
  unsigned cores;
  value_t  expr;

  cores = jal_target_enable_cores_get(pf);
  expr = VALUE_NONE;
  if (cores < 2U) {
    pfile_log(pf, PFILE_LOG_ERR,
        "core(...) needs `pragma target enable_cores 2` above this "
        "statement");
  }
  if (!pf_token_is(pf, PF_TOKEN_NEXT, PFILE_LOG_ERR, "(")) {
    return VALUE_NONE;
  }
  pf_token_get(pf, PF_TOKEN_NEXT);          /* to the expression */
  expr = jal_parse_expr(pf);
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
    pf_token_get(pf, PF_TOKEN_NEXT);        /* consume ')' */
  }
  if (!expr) {
    return VALUE_NONE;
  }
  if (cores < 2U) {
    value_release(expr);
    return VALUE_NONE;
  }
  if (value_is_const(expr)) {
    unsigned long n;

    n = (unsigned long) value_const_get(expr);
    if (n > (unsigned long) cores) {
      pfile_log(pf, PFILE_LOG_ERR,
          "core(%lu) is not available: enable_cores is %u", n, cores);
      value_release(expr);
      return VALUE_NONE;
    }
    return expr;
  }
  /* runtime value: tmp = expr; if (tmp > cores) raise + tmp = 0 */
  {
    value_t tmp;
    value_t zero;
    value_t nconst;
    value_t bad;
    label_t lbl_ok;

    tmp = pfile_value_temp_get(pf, VARIABLE_DEF_TYPE_INTEGER, 4);
    if (!tmp) {
      value_release(expr);
      return VALUE_NONE;
    }
    pfile_cmd_op_add_assign(pf, OPERATOR_ASSIGN, &tmp, expr);
    value_release(expr);
    zero   = pfile_constant_get(pf, 0, VARIABLE_DEF_NONE);
    nconst = pfile_constant_get(pf, cores, VARIABLE_DEF_NONE);
    bad    = VALUE_NONE;
    pfile_cmd_op_add(pf, OPERATOR_GT, &bad, tmp, nconst);
    lbl_ok = pfile_label_alloc(pf, 0);
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO, CMD_BRANCHCOND_FALSE,
        lbl_ok, bad, VALUE_NONE, 0);
    (void) jal_error_core_cell_ensure(pf);
    jal_error_raise(pf, JAL_ERROR_SOURCE_CORE, JAL_CORE_ERROR_NAME,
        JAL_CORE_ERROR_RANGE);
    pfile_cmd_op_add_assign(pf, OPERATOR_ASSIGN, &tmp, zero);
    pfile_cmd_label_add(pf, lbl_ok);
    label_release(lbl_ok);
    value_release(bad);
    value_release(nconst);
    value_release(zero);
    return tmp;
  }
}

/* an optional trailing `core(<expr>)` clause on a `_task_start` */
static value_t jal_parse_task_core_after(pfile_t *pf, value_t core)
{
  if (!pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "core")) {
    return core;
  }
  if (VALUE_NONE != core) {
    value_t dup;

    pfile_log(pf, PFILE_LOG_ERR,
        "core(...) may only appear once on a _task_start");
    dup = jal_parse_task_core_expr(pf);   /* absorb it */
    if (dup) {
      value_release(dup);
    }
    return core;
  }
  return jal_parse_task_core_expr(pf);
}

/* Rebuild a call's parameter array for a clone that dropped the hidden
 * count/tag members of the masked open-array formals.  This is the fixed
 * (12-bit) counterpart of the in-line rebuild in jal_parse_call_impl; the
 * mask names the pointer members of CALLEE's definition. */
static boolean_t jal_call_clone_rebuild_fixed(pfile_t *pf,
    pfile_proc_t *callee, pfile_proc_t *clone, size_t mask,
    size_t param_ct, value_t **pparms, value_t **pput_parms,
    size_t *pkept, size_t *pclone_ct)
{
  value_t *parms;
  value_t *put_parms;
  value_t *nparms;
  value_t *nput;
  size_t   clone_ct;
  size_t   ci;
  size_t   kept;

  parms     = *pparms;
  put_parms = *pput_parms;
  clone_ct  = pfile_proc_param_ct_get(clone);
  if (!clone_ct) {
    clone_ct = 1;
  }
  nparms = CALLOC(clone_ct, sizeof(*nparms));
  nput   = CALLOC(clone_ct, sizeof(*nput));
  if (!nparms || !nput) {
    FREE(nparms);
    FREE(nput);
    pfile_log_syserr(pf, ENOMEM);
    return BOOLEAN_FALSE;
  }
  for (ci = 0, kept = 0; (ci < param_ct) && (kept < clone_ct); ci++) {
    boolean_t drop;

    drop = BOOLEAN_FALSE;
    if (((ci + 1) < JAL_PROC_STRCLONE_MASK_BITS)
        && (mask & ((size_t) 1 << (ci + 1)))) {
      drop = BOOLEAN_TRUE;
    } else if (((ci + 2) < JAL_PROC_STRCLONE_MASK_BITS)
        && (mask & ((size_t) 1 << (ci + 2)))
        && jal_proc_strclone_member_byref(callee, ci + 2)) {
      drop = BOOLEAN_TRUE;
    }
    if ((0 == ci) || (parms[ci] && !drop)) {
      nparms[kept]  = parms[ci];
      nput[kept]    = put_parms[ci];
      kept++;
      parms[ci]     = VALUE_NONE;
      put_parms[ci] = VALUE_NONE;
    }
  }
  for (ci = 0; ci < param_ct; ci++) {
    if (parms[ci]) {
      value_release(parms[ci]);
      parms[ci] = VALUE_NONE;
    }
    if (put_parms[ci]) {
      value_release(put_parms[ci]);
      put_parms[ci] = VALUE_NONE;
    }
  }
  FREE(parms);
  FREE(put_parms);
  *pparms      = nparms;
  *pput_parms  = nput;
  *pkept       = kept;
  *pclone_ct   = clone_ct;
  return BOOLEAN_TRUE;
}

/* the shared body of jal_parse_call; `core` carries the optional
 * `_task_start core(...)` clause (VALUE_NONE for every other call) */
static value_t jal_parse_call_impl(pfile_t *pf, value_t call_val,
    flag_t flags, value_t core)
{
  value_t              *parms;
  value_t              *put_parms; /* needed for any 'put */
  size_t                param_ct;
  variable_def_t        def;
  variable_def_member_t mbr;
  value_t               val;
  boolean_t             is_put;
  const char           *param_open;
  const char           *param_close;
  size_t                ii;
  size_t                clone_mask = 0;
  size_t                fix_mask = 0;
  size_t                fi;
  variable_const_t      fix_caps[JAL_PROC_STRCLONE_MASK_BITS];

  for (fi = 0; fi < JAL_PROC_STRCLONE_MASK_BITS; fi++) {
    fix_caps[fi] = 0;
  }
  is_put = flags & JAL_PARSE_CALL_FLAG_PUT;
  assert((VALUE_NONE == call_val)
      || (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val))
      || (VARIABLE_DEF_TYPE_POINTER == value_type_get(call_val)));
  
  /* Handle function pointers by getting the target function definition */
  if (call_val && (VARIABLE_DEF_TYPE_POINTER == value_type_get(call_val))) {
    /* For function pointers, get the member definition (what the pointer points to) */
    variable_def_t ptr_def = value_def_get(call_val);
    variable_def_member_t ptr_mbr = variable_def_member_get(ptr_def);
    if (ptr_mbr) {
      variable_def_t target_def = variable_def_member_def_get(ptr_mbr);
      if (target_def && (VARIABLE_DEF_TYPE_FUNCTION == variable_def_type_get(target_def))) {
        def = target_def;
      } else {
        /* Member definition exists but isn't a function - use original approach */
        def = ptr_def;
      }
    } else {
      /* No member definition - this shouldn't happen after our fix */
      def = ptr_def; /* fallback */
    }
  } else {
    def = value_def_get(call_val);
  }
  for (mbr = variable_def_member_get(def), param_ct = 0;
       mbr;
       mbr = variable_def_member_link_get(mbr), param_ct++)
    ; /* null body */

  if (!param_ct) {
    param_ct = 1;
  }
  parms = CALLOC(param_ct, sizeof(*parms));
  put_parms = CALLOC(param_ct, sizeof(*put_parms));
  if (!parms || !put_parms) {
    pfile_log_syserr(pf, ENOMEM);
    FREE(parms);
    FREE(put_parms);
    return VALUE_NONE;
  }

  mbr = variable_def_member_get(def);
  if (parms) {
    /* parms[0] is only the implicit function-result slot (OUT, not IN).
     * Procedures have no [0] return value; their first member is the first
     * formal (e.g. word in offset). Allocating parms[0] from an IN formal was
     * wrong; only allocate a temp when member 0 is OUT-only (function return). */
    if (variable_def_member_def_get(mbr)) {
      variable_def_t d0;

      d0 = variable_def_member_def_get(mbr);
      if (variable_def_flag_test(d0, VARIABLE_DEF_FLAG_OUT)
          && !variable_def_flag_test(d0, VARIABLE_DEF_FLAG_IN)) {
        parms[0] = pfile_value_temp_get_from_def(pf, d0);
      } else {
        parms[0] = VALUE_NONE;
      }
    } else {
      parms[0] = VALUE_NONE;
    }
  }

  if (flags & (JAL_PARSE_CALL_FLAG_PUT | JAL_PARSE_CALL_FLAG_GET)) {
    param_open = "[";
    param_close = "]";
  } else {
    param_open = "(";
    param_close = ")";
  }
  ii = 1;
  if (is_put 
      || pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, param_open)) {
    boolean_t need_close;

    need_close = !is_put && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE,
        param_open);

    if (is_put || need_close) {

      if (need_close) {
        pf_token_get(pf, PF_TOKEN_NEXT);
      }
      if (!pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, param_close)) {
        for (ii = 1;
            /*(ii < param_ct) */
            ((1 == ii)
              || (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, ",")));
             ii++) {
          const char *ptr;
          /*const char *vname;*/
          boolean_t   need_ct;
          boolean_t   need_tag;
          variable_def_member_t mbr2;
          variable_def_member_t mbr3;
          const char *mtag;

          /* skip either the opening '(' or the last ',' */
          if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, ",")) {
            ptr = pf_token_get(pf, PF_TOKEN_NEXT);
          } else {
            ptr = pf_token_get(pf, PF_TOKEN_CURRENT);
          }
          mbr = variable_def_member_link_get(mbr);
          if (!mbr) {
            val = jal_parse_expr(pf);
            value_release(val);
            continue;
          }
          def   = variable_def_member_def_get(mbr);
          need_tag = BOOLEAN_FALSE;
          mbr2  = variable_def_member_link_get(mbr);
          mbr3  = mbr2 ? variable_def_member_link_get(mbr2) : 0;
          mtag  = mbr2 ? variable_def_member_tag_get(mbr2) : 0;
          if ((ii + 2 < param_ct)
            && (VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(def))
            && mbr2 && mbr3
            && (VARIABLE_DEF_TYPE_INTEGER
              == variable_def_type_get(variable_def_member_def_get(mbr2)))
            && (VARIABLE_DEF_TYPE_POINTER
              == variable_def_type_get(variable_def_member_def_get(mbr3)))
            && mtag && (strlen(mtag) > 4)
            && !strcmp(mtag + strlen(mtag) - 4, "_tag")) {
            /*
             * a byref formal's hidden pair: [_<name>_count,
             * _<name>_tag, pointer].  Skip both; the argument parse
             * fills parms[ii-2] (count) and parms[ii-1] (tag).
             */
            need_ct  = BOOLEAN_TRUE;
            need_tag = BOOLEAN_TRUE;
            mbr      = mbr3;
            def      = variable_def_member_def_get(mbr);
            ii      += 2;
          } else if ((ii + 1 < param_ct)
            && (VARIABLE_DEF_TYPE_INTEGER == variable_def_type_get(def))
            && mbr2
            && VARIABLE_DEF_TYPE_POINTER
              == variable_def_type_get(
                variable_def_member_def_get(mbr2))) {
            /*
             * this must be the count associated with the pointer. 
             * skip it, it will be filled in later 
             */
            need_ct = BOOLEAN_TRUE;
            mbr     = mbr2;
            def     = variable_def_member_def_get(mbr);
            ii++;
          } else {
            need_ct = BOOLEAN_FALSE;
          }

          if ((VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def)) 
              && (VARIABLE_DEF_TYPE_FUNCTION == variable_def_type_get(
                  variable_def_member_def_get(
                    variable_def_member_get(
                      def)
                    )
                  )
                )) {
            jal_call_fnptr_param_parse(pf, ptr, def, parms, param_ct,
                &ii, &mbr);
          } else if (variable_def_flag_test(def, VARIABLE_DEF_FLAG_OUT)) {
            jal_call_out_param_parse(pf, ptr, def, ii, param_ct, parms,
                put_parms, need_ct, need_tag, call_val, &clone_mask);
          } else {
            jal_call_in_param_parse(pf, ptr, def, ii, param_ct, parms,
                need_ct, need_tag, flags, call_val, &fix_mask, fix_caps);
          }
        }
      }
      if (need_close 
          && pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, param_close)) {
        pf_token_get(pf, PF_TOKEN_NEXT);
      }
    }
  }
  if (fix_mask) {
    pfile_proc_t *callee;
    pfile_proc_t *clone;
    value_t       cv;
    size_t        kept;
    size_t        clone_ct;

    callee = PFILE_PROC_NONE;
    clone  = PFILE_PROC_NONE;
    if (clone_mask) {
      pfile_log(pf, PFILE_LOG_ERR,
          "cannot combine fixed-width and dynamic string formals in one call");
      call_val = VALUE_NONE;
    } else {
      if (call_val
          && (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val))) {
        callee = value_proc_get(call_val);
      }
      if (callee && (PFILE_PROC_NONE != callee)) {
        clone = jal_proc_strclone_get(pf, callee, fix_mask, BOOLEAN_TRUE,
            fix_caps);
      }
      if (clone && (PFILE_PROC_NONE != clone)) {
        cv = pfile_value_find(pf, PFILE_LOG_ERR,
            pfile_proc_tag_get(clone));
        if (cv) {
          call_val = cv;
        }
        if (jal_call_clone_rebuild_fixed(pf, callee, clone, fix_mask,
            param_ct, &parms, &put_parms, &kept, &clone_ct)) {
          param_ct = clone_ct;
          ii       = kept;
        } else {
          call_val = VALUE_NONE;
        }
      } else {
        if (callee && (PFILE_PROC_NONE != callee)
            && !jal_proc_strclone_passon_ok(pf, callee, fix_mask,
                BOOLEAN_TRUE)) {
          pfile_log(pf, PFILE_LOG_ERR,
            "12-bit core: cannot specialize '%s' for a fixed-string actual "
            "because it forwards an open-array formal to another "
            "open-array formal", pfile_proc_tag_get(callee));
        } else {
          pfile_log(pf, PFILE_LOG_ERR,
              "cannot create the fixed-width string clone of '%s'",
              callee ? pfile_proc_tag_get(callee) : "?");
        }
        call_val = VALUE_NONE;
      }
    }
  } else if (clone_mask) {
    /* one or more out/in-out formals are clone candidates: re-route the
     * call to the clone variant for this flavour mask and REBUILD the
     * parameter array -- the clone's def dropped the hidden count member
     * of every MASKED formal only, so exactly those slots go away; the
     * other formals (array actuals, scalars, read-only string views) keep
     * their slot and their marshalling */
    pfile_proc_t *callee = PFILE_PROC_NONE;
    pfile_proc_t *clone = PFILE_PROC_NONE;
    value_t       cv;
    size_t        ci;
    size_t        kept;
    size_t        clone_ct;
    value_t      *nparms;
    value_t      *nput;

    if (call_val && (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val))) {
      callee = value_proc_get(call_val);
    }
    if (callee && (PFILE_PROC_NONE != callee)) {
      clone = jal_proc_strclone_get(pf, callee, clone_mask, BOOLEAN_FALSE, 0);
    }
    if (clone && (PFILE_PROC_NONE != clone)) {
      cv = pfile_value_find(pf, PFILE_LOG_ERR, pfile_proc_tag_get(clone));
      if (cv) {
        call_val = cv;
      }
      clone_ct = pfile_proc_param_ct_get(clone);
      if (!clone_ct) {
        clone_ct = 1;
      }
      nparms = CALLOC(clone_ct, sizeof(*nparms));
      nput   = CALLOC(clone_ct, sizeof(*nput));
      if (nparms && nput) {
        for (ci = 0, kept = 0; (ci < param_ct) && (kept < clone_ct); ci++) {
          boolean_t drop;

          /* slot 0 is the return member (NONE for a procedure) -- it must
           * be preserved even when empty, so the call's result handling
           * and the clone's member walk stay aligned.  A count member
           * immediately precedes its pointer, so slot ci is dropped when
           * slot ci+1 is masked. */
          drop = BOOLEAN_FALSE;
          if (((ci + 1) < JAL_PROC_STRCLONE_MASK_BITS)
              && (clone_mask & ((size_t) 1 << (ci + 1)))) {
            drop = BOOLEAN_TRUE;
          } else if (((ci + 2) < JAL_PROC_STRCLONE_MASK_BITS)
              && (clone_mask & ((size_t) 1 << (ci + 2)))
              && jal_proc_strclone_member_byref(callee, ci + 2)) {
            /* a byref formal's [_count, _tag, pointer] triple: drop the
             * count slot too (ci+2 is the masked pointer) */
            drop = BOOLEAN_TRUE;
          }
          if ((0 == ci) || (parms[ci] && !drop)) {
            nparms[kept]  = parms[ci];
            nput[kept]    = put_parms[ci];
            kept++;
            parms[ci]     = VALUE_NONE;
            put_parms[ci] = VALUE_NONE;
          }
        }
        for (ci = 0; ci < param_ct; ci++) {
          if (parms[ci]) {
            value_release(parms[ci]);
            parms[ci] = VALUE_NONE;
          }
          if (put_parms[ci]) {
            value_release(put_parms[ci]);
            put_parms[ci] = VALUE_NONE;
          }
        }
        FREE(parms);
        FREE(put_parms);
        parms     = nparms;
        put_parms = nput;
        param_ct  = clone_ct;
        /* the kept slots map 1:1 to the clone's def members, so if trailing
         * optionals were omitted the defaults fill starts at the clone's
         * next member */
        ii = kept;
      } else {
        FREE(nparms);
        FREE(nput);
        pfile_log_syserr(pf, ENOMEM);
        call_val = VALUE_NONE;
      }
    } else {
      /* the masked formals were already marshalled as string handles: a
       * call against the un-cloned (pointer) body would bind them to the
       * wrong representation, so fail the compile instead of miscompiling */
      pfile_log(pf, PFILE_LOG_ERR,
        "cannot create the string clone of '%s'",
        callee ? pfile_proc_tag_get(callee) : "?");
      call_val = VALUE_NONE;
    }
  }
  if (ii < param_ct) {
    /* optional parameters: fill the omitted trailing arguments from the
     * callee's registered defaults (direct calls only -- signatures
     * carry no defaults, so pointer-called procs keep full arity) */
    jal_call_optional_defaults_fill(pf, call_val, flags, parms,
        param_ct, &ii);
  }
  if (ii != param_ct) {
    pfile_log(pf, PFILE_LOG_ERR,
        "Too %s parameters (%lu expected, %lu found)",
        (ii < param_ct) ? "few" : "many",
        (ulong) (param_ct - 1), (ulong) (ii - 1));
  }
  val = parms[0];
  value_lock(val);
  if (call_val && (flags & JAL_PARSE_CALL_FLAG_START)) {
    core = jal_parse_task_core_after(pf, core);
  }
  if (call_val) {
    pfile_cmd_branch_add(pf, 
        (flags & JAL_PARSE_CALL_FLAG_START)
          ? CMD_BRANCHTYPE_TASK_START
          : CMD_BRANCHTYPE_CALL,
        CMD_BRANCHCOND_NONE, LABEL_NONE,
        core, call_val, parms);
  }
  /* String-mutation taint: a call to a procedure that (transitively) can
   * reallocate a heap string makes the CALLER one too.  A callee whose body
   * is not parsed yet, a task/reentrant callee and an indirect call are all
   * treated as "can" (conservative) -- the by-reference open-array actual
   * then keeps the snapshot. */
  if (call_val) {
    pfile_proc_t *caller = pfile_proc_active_get(pf);
    pfile_proc_t *callee = PFILE_PROC_NONE;
    boolean_t     taint  = BOOLEAN_FALSE;

    if (VARIABLE_DEF_TYPE_FUNCTION == value_type_get(call_val)) {
      callee = value_proc_get(call_val);
    }
    if (!callee || (PFILE_PROC_NONE == callee)) {
      taint = BOOLEAN_TRUE;               /* indirect call */
    } else if (pfile_proc_flag_test(callee, PFILE_PROC_FLAG_STRING_REALLOC)
        || pfile_proc_flag_test(callee, PFILE_PROC_FLAG_TASK)
        || pfile_proc_flag_test(callee, PFILE_PROC_FLAG_REENTRANT)
        || !label_flag_test(pfile_proc_label_get(callee),
             LABEL_FLAG_DEFINED)) {
      taint = BOOLEAN_TRUE;               /* may realloc, or unknown body */
    }
    if (taint && caller && (PFILE_PROC_NONE != caller)) {
      /* alias-aware: carry WHICH strings the callee can grow into the
       * caller, substituting the callee's formals with this call's
       * actuals -- the caller's own view gates then refuse only true
       * aliasing, not growth of unrelated strings */
      jal_string_grow_propagate(pf, caller, callee, parms, param_ct);
    }
  }
  /* look for any PUT params, and do the necessary calls here... */
  if (put_parms) {
    for (ii = 0; ii < param_ct; ii++) {
      if (put_parms[ii]) {
        /* need to call put_params[ii] with params[ii] as the parameter */
        value_t        *parms2;

        parms2 = CALLOC(2, sizeof(*parms2));
        if (!parms2) {
          pfile_log_syserr(pf, ENOMEM);
        } else {
          parms2[0] = VALUE_NONE; /* no return value */
          value_lock(parms[ii]);
          parms2[1] = parms[ii];
          pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_CALL,
              CMD_BRANCHCOND_NONE, LABEL_NONE, VALUE_NONE,
              put_parms[ii], parms2);
        }
        value_release(put_parms[ii]);
      }
    }
    FREE(put_parms);
  }

  return val;
}

/*
 * NAME
 *   jal_parse_call
 *
 * DESCRIPTION
 *   parse a call
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   call_val : function, function pointer, or reference
 *   flags    : call flags
 *
 * RETURN
 *   the resulting value, or VALUE_NONE
 * NOTES
 *   call_val is used as given; a function-pointer callee's target
 *   definition is read, but no dereference is emitted.
 */

value_t jal_parse_call(pfile_t *pf, value_t call_val, flag_t flags)
{
  return jal_parse_call_impl(pf, call_val, flags, VALUE_NONE);
}

void jal_parse_task(pfile_t *pf, const pfile_pos_t *statement_start)
{
  jal_parse_procedure_common(pf, JAL_PARSE_TASK, statement_start);
}

void jal_parse_start(pfile_t *pf, const pfile_pos_t *statement_start)
{
  pfile_proc_t *proc;
  value_t       core;

  UNUSED(statement_start);

  proc = pfile_proc_active_get(pf);
  if (pfile_proc_parent_get(proc)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "_task_start can only be used in the main program");
    return;
  }
  /* optional leading `core(<expr>)`: context only inside _task_start,
   * `core` stays an ordinary identifier elsewhere */
  core = VALUE_NONE;
  if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "core")) {
    core = jal_parse_task_core_expr(pf);
  }
  {
    value_t   jvals[JAL_VAL_TYPE_CT];
    boolean_t jval_found;

    jval_found = jal_value_find(pf, pf_token_get(pf, PF_TOKEN_CURRENT), jvals);
    proc = value_proc_get(jvals[JAL_VAL_TYPE_BASE]);
    if (!jval_found
        || !proc 
        || !pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)) {
      pfile_log(pf, PFILE_LOG_ERR, "task expected");
    } else {
      pf_token_get(pf, PF_TOKEN_NEXT);
      value_release(
          jal_parse_call_impl(pf, jvals[JAL_VAL_TYPE_BASE],
            JAL_PARSE_CALL_FLAG_START, core));
      jal_value_release(jvals);
    }
  }
  if (VALUE_NONE != core) {
    value_release(core);
  }
}

void jal_parse_task_yield(pfile_t *pf, const pfile_pos_t *statement_start)
{
  pfile_proc_t *proc;

  UNUSED(statement_start);

  proc = pfile_proc_active_get(pf);
  if ((proc != pfile_proc_root_get(pf))
    && !pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)) {
    pfile_log(pf, PFILE_LOG_ERR, "_task_yield can only be used in a TASK");
  } else {
    pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_TASK_YIELD,
      CMD_BRANCHCOND_NONE, LABEL_NONE, VALUE_NONE, VALUE_NONE, 0);
  }
}

/* _task_suspend / _task_resume / _task_kill / _task_restart name():
 * control another task (or, for pause/kill/restart, the running one)
 * from the main program or from a task body.  The cmd carries the
 * target task proc in brproc; the `var` field holds a 0/1 constant
 * recording whether the statement names the task it is written in
 * (the self forms emit differently, and the back ends keep no
 * proc stack at emit time). */
static void jal_parse_task_control(pfile_t *pf, cmd_branchtype_t btype)
{
  pfile_proc_t *proc;

  proc = pfile_proc_active_get(pf);
  if ((proc != pfile_proc_root_get(pf))
    && !pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "task control statements can only be used in the main program or in a TASK");
  } else {
    value_t   jvals[JAL_VAL_TYPE_CT];
    boolean_t jval_found;

    jval_found = jal_value_find(pf, pf_token_get(pf, PF_TOKEN_CURRENT), jvals);
    proc = value_proc_get(jvals[JAL_VAL_TYPE_BASE]);
    if (!jval_found
        || !proc
        || !pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)) {
      pfile_log(pf, PFILE_LOG_ERR, "task expected");
    } else {
      variable_def_member_t mbr;
      size_t                param_ct;
      value_t              *parms;

      pf_token_get(pf, PF_TOKEN_NEXT);
      if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_NONE, "(")) {
        pf_token_get(pf, PF_TOKEN_NEXT);
        if (pf_token_is(pf, PF_TOKEN_CURRENT, PFILE_LOG_ERR, ")")) {
          pf_token_get(pf, PF_TOKEN_NEXT);
        }
      }
      /* cmd_branch_alloc walks the callable's members against
       * proc_params[], so give it the same implicit parms[0] result
       * slot jal_parse_call builds (tasks take no formals). */
      param_ct = 0;
      for (mbr = variable_def_member_get(
               value_def_get(jvals[JAL_VAL_TYPE_BASE]));
           mbr;
           mbr = variable_def_member_link_get(mbr)) {
        param_ct++;
      }
      if (!param_ct) {
        param_ct = 1;
      }
      parms = CALLOC(param_ct, sizeof(*parms));
      if (parms) {
        cmd_t ncmd;

        /* build the branch directly: these statements are scheduler
         * operations, not invocations -- going through
         * pfile_cmd_branch_add would add a caller->callee CALL EDGE,
         * and a task referencing itself (`_task_suspend me()`) then
         * reads as a call cycle to the reentrancy analysis, which
         * REENTRANT-flags the task (global param block + _r_ counter)
         * and breaks its leaf-frame emission. */
        ncmd = cmd_branch_alloc(btype, CMD_BRANCHCOND_NONE, LABEL_NONE,
          pfile_constant_get(pf,
            (proc == pfile_proc_active_get(pf)) ? 1 : 0,
            VARIABLE_DEF_NONE),
          jvals[JAL_VAL_TYPE_BASE], parms);
        if (ncmd) {
          pfile_cmd_add(pf, ncmd);
        }
      } else {
        pfile_log_syserr(pf, ENOMEM);
      }
    }
    jal_value_release(jvals);
  }
}

/* pre-rename keyword, kept working for old sources */
void jal_parse_task_yield_deprecated(pfile_t *pf,
    const pfile_pos_t *statement_start)
{
  pfile_log(pf, PFILE_LOG_WARN,
      "the 'suspend' keyword is deprecated; use '_task_yield'");
  jal_parse_task_yield(pf, statement_start);
}

void jal_parse_task_suspend(pfile_t *pf, const pfile_pos_t *statement_start)
{
  UNUSED(statement_start);
  jal_parse_task_control(pf, CMD_BRANCHTYPE_TASK_SUSPEND);
}

void jal_parse_task_resume(pfile_t *pf, const pfile_pos_t *statement_start)
{
  UNUSED(statement_start);
  jal_parse_task_control(pf, CMD_BRANCHTYPE_TASK_RESUME);
}

void jal_parse_task_kill(pfile_t *pf, const pfile_pos_t *statement_start)
{
  UNUSED(statement_start);
  jal_parse_task_control(pf, CMD_BRANCHTYPE_TASK_KILL);
}

void jal_parse_task_restart(pfile_t *pf, const pfile_pos_t *statement_start)
{
  UNUSED(statement_start);
  jal_parse_task_control(pf, CMD_BRANCHTYPE_TASK_RESTART);
}

