/************************************************************
 **
 ** pfile.c : p-code file definitions
 **
 ** Copyright (c) 2004-2005, Kyle A. York
 **               2020-2023, Rob Jansen
 **
 ** All rights reserved
 **
 ** Original Authors: Kyle A. York, Rob Jansen
 ** Author: Matthew Schinkel, 2026
 ** Changes: fork extensions (heavy rework)
 **
 ************************************************************/
#include <stdint.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <assert.h>
#include "../libutils/mem.h"
#include "../libutils/hash.h"
#include "expr.h"
#include "cmd_brch.h"
#include "cmd_optm.h"
#include "cmd_op.h"
#include "cmd_asm.h"
#include "cmd_log.h"
#include "cmdarray.h"
#include "pfiled.h"
#include "pf_alias.h"
#include "pf_proc.h"
#include "pf_msg.h"
#include "pf_cmd.h"
#include "pf_expr.h"
#include "pf_op.h"

typedef struct uncfind_data_ {
  variable_const_t n;
  variable_def_t   def;
} uncfind_data_t;

static unsigned long pfile_const_hash(const void *key)
{
  const uncfind_data_t *data;
  unsigned long         hash;

  /* the value bits drive the bucket; the def is compared exactly in
   * pfile_const_eq (variable_def_is_same is a content comparison) */
  data = key;
  hash = (unsigned long) (data->n & 0xFFFFFFFFUL);
  hash *= 2654435761UL;
  hash ^= (unsigned long) ((data->n >> 64) & 0xFFFFFFFFUL);
  return hash;
}

/* mirrors uncfind_cb (variable_list_find's callback takes a non-const
 * arg; the hash key here stays const) */
static boolean_t pfile_const_eq(const void *key, void *value)
{
  const uncfind_data_t *data;
  variable_t            var;

  data = key;
  var  = value;
  return (variable_is_const(var))
    && (data->n == variable_const_get(var, variable_def_get(var), 0))
    && (!data->def
        || (variable_def_is_same(data->def, variable_def_get(var))));
}

static unsigned long pfile_tagname_hash(const void *key)
{
  const char     *name;
  unsigned long   hash;

  hash = 5381;
  for (name = key; *name; name++) {
    hash = ((hash << 5) + hash) + (unsigned char) *name;
  }
  return hash;
}

static boolean_t pfile_tagname_eq(const void *key, void *value)
{
  return !strcmp(tag_name_get(value), key);
}

#include "value.h"

#include "exprnode.h"

/* jal_string.c — string heap compact deferred pcode expansion (Phase B) */
extern void jal_string_heap_compact_defer_expand(pfile_t *pf);

void pfile_str_heap_defer_add(pfile_t *pf, cmd_t marker, value_t result)
{
  pfile_str_heap_defer_add_ex(pf, marker, result, BOOLEAN_FALSE);
}

void pfile_str_heap_defer_add_ex(pfile_t *pf, cmd_t marker, value_t result,
    boolean_t as_call)
{
  pfile_str_heap_defer_add_handle(pf, marker, result, VALUE_NONE, as_call);
}

void pfile_str_heap_defer_add_handle(pfile_t *pf, cmd_t marker, value_t result,
    value_t handle, boolean_t as_call)
{
  pfile_str_heap_defer_t *d;

  /* the list owns a reference: on the error/abort path
   * pfile_str_heap_defer_free releases it, and must not steal the
   * last reference from cmds that still hold the value */
  if (result) {
    value_lock(result);
  }
  if (handle) {
    value_lock(handle);
  }
  d = MALLOC(sizeof *d);
  if (!d) {
    if (result) {
      value_release(result);
    }
    if (handle) {
      value_release(handle);
    }
    pfile_log_syserr(pf, ENOMEM);
    return;
  }
  d->link    = pf->str_heap_defer;
  d->marker  = marker;
  d->result  = result;
  d->handle  = handle;
  d->proc    = pf->proc_active;
  d->as_call = as_call;
  pf->str_heap_defer = d;
}

void pfile_str_heap_defer_free(pfile_t *pf)
{
  pfile_str_heap_defer_t *d;
  pfile_str_heap_defer_t *n;

  for (d = pf->str_heap_defer; d; d = n) {
    n = d->link;
    if (d->result) {
      value_release(d->result);
    }
    if (d->handle) {
      value_release(d->handle);
    }
    FREE(d);
  }
  pf->str_heap_defer = 0;
}

/* when the opt loop reaches this, assume we're in some
 * oscillating state and stop looping
 */
#define OPT_PASS_INFINITE 32
/*
 * NAME
 *   pfile_open
 *
 * DESCRIPTION
 *   create the pfile structure
 *
 * PARAMETERS
 *   dst      : [out] holds the pfile
 *   f_asm    : assembly file (output)
 *   f_lst    : listing file (output)
 *   f_hex    : intel hex file (output)
 *   f_log    : log file (output)
 *   COD_name : COD file name, or 0
 *   flags    : PFILE_FLAG_* flags
 *   vectors  : back-end vectors
 *   arg      : back-end argument
 *   task_ct  : maximum task slots (the -task CLI option; 0 = derive
 *              from the declared tasks)
 *   compiler : compiler name/version for the COD file
 *
 * RETURN
 *   RESULT_OK, RESULT_MEMORY, or the back end's pfile_open_fn() result
 */
static void pfile_oom_handler(void *context);

result_t pfile_open(pfile_t **dst, 
    FILE *f_asm, FILE *f_lst, FILE *f_hex, FILE *f_log, 
    const char *COD_name, flag_t flags, pfile_vectors_t *vectors, 
    void *arg, unsigned task_ct, const char *compiler)
{
  pfile_t *pf;
  int      rc;

  value_arena_begin();
  variable_arena_begin();
  pf = MALLOC(sizeof(*pf));
  if (0 == pf) {
    rc = RESULT_MEMORY;
  } else {
    rc = RESULT_OK;
    pf->src   = 0;
    pf->f_asm = f_asm;
    pf->f_lst = f_lst;
    pf->f_hex = f_hex;
    pf->f_log = f_log;
    mem_set_oom_handler(pfile_oom_handler, pf);
    pf->COD_name = COD_name;
    pf->COD_dir  = 0;
    if (COD_name) {
      pf->COD_dir = COD_directory_alloc((const uchar *) compiler);
    }

    /* the following are set by token_get: 
       ch_unget
       line_no
       token_len
       token
    */   
    pf->errct       = 0;
    pf->warnct      = 0;
    pf->statement_start.src = 0;
    pf->statement_start.line = 0;
    pf->codegen_disable = 0;
    pf->volatile_helper = BOOLEAN_FALSE;
    pf->cmd_head    = CMD_NONE;
    pf->cmd_tail    = CMD_NONE;
    pf->cmd_cursor  = CMD_NONE;
    /* Before any pfile_cmd_add: pfile_block_enter uses pfile_cmd_special_add. */
    pf->cmd_bld         = 0U;
    pf->cmd_bld_head    = CMD_NONE;
    pf->cmd_bld_tail    = CMD_NONE;
    pf->proc_root   = pfile_proc_alloc(PFILE_PROC_NONE, LABEL_NONE, 
        LABEL_NONE, LABEL_NONE, VARIABLE_DEF_NONE);
    pf->proc_active = pf->proc_root;
    (void) pfile_block_enter(pf);
    variable_list_init(&pf->var_const);
    pf->const_idx = hash_alloc(pfile_const_hash, pfile_const_eq,
        sizeof(uncfind_data_t));

    pf->label_temp_ct = 0;
    label_list_init(&pf->label_temp);
    pf->label_temp_ptr  = 0;

    pf->label_main = 0;
    pf->label_isr  = 0;
    pf->label_isr_preamble = 0;

    pf->hex.pc_msw = (unsigned) -1;
    pf->hex.pc     = 0;
    pf->hex.ct     = 0;
    pf->flags      = flags;
    pf->debug_sub  = 0;
    pf->loader_offset = 0;
    pf->code_location = 0;
    pf->data_low      = 0;
    pf->data_high     = 0;
    pf->data_remove   = 0;
    pf->data_remove_ct = 0;
    pf->data_remove_alloc = 0;

    pf->vectors    = vectors;
    pf->vector_arg = arg;
    pf->include_path  = 0;
    pf->unnamed_vdefs = 0;
    pf->tag_list      = TAG_NONE;
    pf->tag_idx       = hash_alloc(pfile_tagname_hash,
        pfile_tagname_eq, 0);
    pf->src_list      = PFILE_SOURCE_NONE;
    pf->stats.lines   = 0;
    pf->stats.chars   = 0;
    pf->stats.files   = 0;
    pf->token_ct      = 0;

        /* allocate the predefined labels and variables */
    /* _isr_cleanup --> user jumps to this when isr processing
                        is finished
       _freq        --> clock frequency of the PIC */ 
    label_release(pfile_label_alloc(pf, "_isr_cleanup"));
    pf->label_isr_preamble = pfile_label_alloc(pf, "_isr_preamble");
    pf->task_ct = task_ct;
    pf->exit_label = LABEL_NONE;
    pf->multiply_ct = 0;
    pf->parse_suppress_implicit_data_ptr_deref = 0;
    pf->parse_count_operand = 0;
    pf->parse_lvalue_ctx = 0;
    pf->str_heap_defer  = 0;
    pf->dynstr_reg         = 0;
    pf->dynstr_reg_ct     = 0U;
    pf->dynstr_reg_alloc  = 0U;
    pf->jal_str_heap_alloc_policy  = 0U;  /* first_fit=0, best_fit=1 */
    pf->parse_runtime_block_depth = 0U;
    pf->jal_str_heap_alloc_retry  = 0U;   /* opt-in: pragma string retry on */

	  rc = pf->vectors->pf_open_fn(pf);
    if (RESULT_OK != rc) {
      pfile_close(pf);
    } else {
      *dst = pf;
    }
  }
  return rc;
}

/*
 * NAME
 *   pfile_hex_line_flush
 *
 * DESCRIPTION
 *   flush the current line in the hex buffer
 */
static void pfile_hex_line_flush(pfile_t *pf)
{
  if (pf->f_hex && pf->hex.ct) {
    unsigned ii;
    unsigned chk;

    fprintf(pf->f_hex, ":%02X%02X%02X00", 
        pf->hex.ct,
        (pf->hex.pc >> 8) & 0xff,
        (pf->hex.pc     ) & 0xff);
    chk = pf->hex.ct
        + ((pf->hex.pc >> 8) & 0xff)
        + ((pf->hex.pc     ) & 0xff);
    for (ii = 0; ii < pf->hex.ct; ii++) {
      chk += pf->hex.buf[ii];
      fprintf(pf->f_hex, "%02X", pf->hex.buf[ii]);
    }
    fprintf(pf->f_hex, "%02X\n", (unsigned char) (-chk));
  }
  pf->hex.ct = 0;
}

/*
 * NAME
 *   pfile_close
 *
 * DESCRIPTION
 *   close an open pfile
 */
void pfile_close(pfile_t *pf)
{
  mem_set_oom_handler(0, 0);
  COD_directory_free(pf->COD_dir);
  pfile_str_heap_defer_free(pf);
  pf->vectors->pf_cmd_cleanup(pf);
  pf->vectors->pf_close_fn(pf);
  cmd_list_free(pf->cmd_head);

  pfile_user_entry_set(pf, 0);
  /*pfile_isr_entry_set(pf, 0);*/
  label_release(pf->label_isr_preamble);
  pfile_proc_free(pf->proc_root, pf);

  label_list_reset(&pf->label_temp,
      (boolean_t) ((0 == pfile_errct_get(pf))
        || pfile_flag_test(pf, PFILE_FLAG_DEBUG_COMPILER)));

  hash_free(pf->const_idx);
  variable_list_reset(&pf->var_const);
  {
    size_t id;

    for (id = 0; id < pf->dynstr_reg_ct; id++) {
      if (pf->dynstr_reg[id]) {
        variable_release(pf->dynstr_reg[id]);
      }
    }
  }
  FREE(pf->dynstr_reg);
  pf->dynstr_reg = 0;
  FREE(pf->data_remove);
  pf->data_remove = 0;
  pf->dynstr_reg_ct    = 0;
  pf->dynstr_reg_alloc = 0;
  pfile_hex_line_flush(pf);
  if (pf->f_hex) {
    fprintf(pf->f_hex, ":00000001FF\n");
  }
  pfile_source_restore(pf, 0);
  while (pf->tag_list) {
    tag_t tag;

    tag = pf->tag_list;
    pf->tag_list = tag_link_get(tag);

    if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_COMPILER)) {
        if (tag_ref_ct_get(tag) != 1) {
            fprintf(stderr, "!!! tag 0x%lx: %s(%u) ct = %lu\n",
             (ulong)(uintptr_t) tag, tag_name_get(tag),
            tag_n_get(tag), (unsigned long) tag_ref_ct_get(tag));
      }
    }
    tag_release(tag);
  }
  hash_free(pf->tag_idx);
  variable_def_ugly_hack_cleanup();

  /* The value region dies with the compile.
   *
   * This used to be a diagnostic: values were refcounted objects with
   * manual release, and the count at close was a baseline to watch
   * (18f67j50_blink 89, 16f1825 pointers 1222, 18f4620 tcp_client 6649,
   * 105 left after the release fixes -- and it grew linearly across
   * compiles). Values are region-scoped now, so the count is an
   * INVARIANT: everything the compile allocated is reclaimed here.
   *
   * -debug=compiler keeps it on for a whole corpus run:
   *   jalv3 -debug=compiler ... 2>&1 | grep 'value arena' */
  {
    unsigned long released  = value_arena_destroy();
    unsigned long vreleased = variable_arena_destroy();

    /* the DESTROY is unconditional (it is the compile's lifetime); only
     * the report needs -debug=compiler */
    if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_COMPILER)
        && (0 == pfile_errct_get(pf))) {
      fprintf(stderr, "!!! value arena: %lu released, %lu live\n",
          released, value_live_ct());
      fprintf(stderr, "!!! variable arena: %lu released, %lu live\n",
          vreleased, variable_live_ct());
      fprintf(stderr, "!!! cmd(s) still live at close: %lu\n", cmd_live_ct());
    }
  }

  FREE(pf);
}

/*
 * NAME
 *   pfile_ch_get
 *
 * DESCRIPTION
 *   get the next character from the file
 *
 * RETURN
 *   character read, or EOF
 *
 * NOTES
 *   needed due to problems in some versions of ungetc()
 */
int pfile_ch_get(pfile_t *pf)
{
  int ch;

  ch = pfile_source_ch_get(pf->src);
  if ('\n' == ch) {
    pf->stats.lines++;
  }
  pf->stats.chars++;
  return ch;
}

/*
 * NAME
 *   pfile_ch_unget
 *
 * DESCRIPTION
 *   return a character to the file
 *
 * PARAMETERS
 *   pf : returned from pfile_open
 *   ch : last character read
 *
 * NOTES
 *   only one character can be unget()
 */
void pfile_ch_unget(pfile_t *pf, int ch)
{
  pfile_source_ch_unget(pf->src, ch);
  if ('\n' == ch) {
    pf->stats.lines--;
  }
  pf->stats.chars--;
}

/* unnamed constant find */

static boolean_t uncfind_cb(void *arg, const variable_t var, 
    const void *unused)
{
  uncfind_data_t *data;

  UNUSED(unused);

  data = arg;

  return (variable_is_const(var))
    && (data->n == variable_const_get(var, variable_def_get(var), 0))
    && (!data->def 
        || (variable_def_is_same(data->def, variable_def_get(var))));
}

/*
 * NAME
 *   pfile_constant_get
 *
 * DESCRIPTION
 *   return an unnamed constant whose value matches val
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   n        : constant value
 *   def      : definition (VARIABLE_DEF_NONE for a plain integer)
 *
 * RETURN
 *   the constant value
 */
value_t pfile_constant_get(pfile_t *pf, variable_const_t n, variable_def_t def)
{
  /* let's find a suitable constant or create one */
  uncfind_data_t data;
  variable_t     var;
  value_t        val;

  val = VALUE_NONE;
  data.n   = n;
  data.def = def;

  /* now that we know what to look for, find it!  every integer
   * constant in var_const is in the index (this is the only integer
   * append site), so a miss means absent; float constants stay on
   * the linear path in pfile_constant_float_get */
  var = pf->const_idx
    ? hash_find(pf->const_idx, &data)
    : variable_list_find(&pf->var_const, uncfind_cb, &data, 0);
  if (var && pf->const_idx) {
    variable_lock(var);
  }
  if (var) {
    val = value_alloc(var);
    variable_release(var);
  } else {
    val = value_constant_get(n, def);
    if (val) {
      variable_list_append(&pf->var_const, value_variable_get(val));
      if (pf->const_idx
          && !hash_add(pf->const_idx, &data, value_variable_get(val))) {
        hash_free(pf->const_idx);
        pf->const_idx = 0;
      }
    }
  }
  if (!val) {
    pfile_log_syserr(pf, ENOMEM);
  } 
  return val;
}

typedef struct uncffind_data_ {
  float            n;
  variable_def_t   def;
} uncffind_data_t;

static boolean_t uncffind_cb(void *arg, const variable_t var, 
    const void *unused)
{
  uncffind_data_t *data;

  UNUSED(unused);

  data = arg;

  /* compare BIT PATTERNS, not float equality: -0.0 == +0.0 numerically,
   * so an == dedup would merge a negative-zero literal onto an earlier
   * +0.0 entry and silently drop its sign.  The float read must happen
   * only for FLOAT consts -- cflt.array on a byte const array would
   * dereference a non-pointer. */
  if (variable_is_const(var)
      && (VARIABLE_DEF_TYPE_FLOAT == variable_type_get(var))) {
    unsigned long a = 0;
    unsigned long b = 0;
    float         vf;

    vf = variable_const_float_get(var, 0);
    memcpy(&a, &data->n, sizeof(data->n));
    memcpy(&b, &vf, sizeof(vf));
    return (a == b)
      && (!data->def 
          || (variable_def_is_same(data->def, variable_def_get(var))));
  }
  return BOOLEAN_FALSE;
}

value_t pfile_constant_float_get(pfile_t *pf, float n, variable_def_t def)
{
  /* let's find a suitable constant or create one */
  uncffind_data_t data;
  variable_t      var;
  value_t         val;

  val = VALUE_NONE;
  data.n   = n;
  data.def = def;

  /* now that we know what to look for, find it! */
  var = variable_list_find(&pf->var_const, uncffind_cb, &data, 0);
  if (var) {
    val = value_alloc(var);
    variable_release(var);
  } else {
    val = value_constant_float_get(n, def);
    if (val) {
      variable_list_append(&pf->var_const, value_variable_get(val));
    }
  }
  if (!val) {
    pfile_log_syserr(pf, ENOMEM);
  } 
  return val;
}
/*
 * NAME
 *   pfile_value_alloc
 *
 * DESCRIPTION
 *   allocate a variable and a value to contain it
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   which    : PFILE_VARIABLE_ALLOC_* scope
 *   name     : variable name, or 0
 *   def      : variable definition
 *   dst      : [out] holds the value
 *
 * RETURN
 *   RESULT_OK, RESULT_MEMORY, ...
 */
result_t pfile_value_alloc(pfile_t *pf, pfile_variable_alloc_t which,
    const char *name, variable_def_t def, value_t *dst)
{
  result_t   rc;
  variable_t var;

  rc = pfile_variable_alloc(pf, which, name, def, VARIABLE_NONE, &var);
  if (RESULT_OK == rc) {
    value_t val;

    val = value_alloc(var);
    variable_release(var);
    if (!val) {
      rc = RESULT_MEMORY;
    } else {
      rc = RESULT_OK;
      if (dst) {
        *dst = val;
      } else {
        value_release(val);
      }
    }
  }
  return rc;
}

/*
 * NAME
 *   pfile_value_temp_get
 *
 * DESCRIPTION
 *   return a temporary; allocate a new one if necessary
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   type     : temporary type
 *   sz       : size in bytes
 *
 * RETURN
 *   the temporary value
 */
value_t pfile_value_temp_get(pfile_t *pf, variable_def_type_t type,
    variable_sz_t sz)
{
  assert(sz);
  return pfile_proc_value_temp_get(pf->proc_active, pf, type, sz);
}

value_t pfile_value_temp_get_from_def(pfile_t *pf, variable_def_t def)
{
  assert(variable_def_sz_get(def));
  return pfile_proc_value_temp_get_from_def(pf->proc_active, pf, def);
}

/*
 * NAME
 *   pfile_line_get
 *
 * DESCRIPTION
 *   return the current line #
 *
 * PARAMETERS
 *   pf : returned by pfile_open()
 *
 * RETURN
 *   current line #
 *
 * NOTES
 */
unsigned pfile_line_get(const pfile_t *pf)
{
  return pfile_source_line_get(pf->src);
}

/*
 * NAME
 *   pfile_log_v
 *
 * DESCRIPTION
 *   log a message; the two public entry points below differ only in
 *   `force', which reports the message even while code generation is
 *   disabled (pfile_log drops everything in that state, because
 *   `if DEBUG then ... end if' bodies are not compiled and their
 *   unresolved names are expected)
 *
 * PARAMETERS
 *   pf    : returned by pfile_open()
 *   plog  : log level
 *   force : TRUE to bypass the codegen-disable suppression
 *   fmt   : log format
 *   lst   : the already-started argument list
 */
static void pfile_log_v(pfile_t *pf, pfile_log_t plog, boolean_t force,
  const char *fmt, va_list lst)
{
  if ((PFILE_LOG_NONE != plog) 
    && (force || !pfile_codegen_disable_get(pf))) {
    FILE       *dst;
    const char *sev_str;

    if (PFILE_LOG_ERR == plog) {
      pf->errct++;
    } else if (PFILE_LOG_WARN == plog) {
      pf->warnct++;
    }

    dst = (pf->f_log) ? pf->f_log : stdout;

    sev_str = "???";
    switch (plog) {
      case PFILE_LOG_CRIT: 
        sev_str = "critical: "; 
        break;
      case PFILE_LOG_ERR:  
        sev_str = pfile_line_get(pf) ? "" : "error: "; 
        break;
      case PFILE_LOG_WARN: 
        sev_str = "warning: "; 
        break;
      case PFILE_LOG_NONE: 
        sev_str = ""; 
        break;
      case PFILE_LOG_INFO: 
        sev_str = (pfile_flag_test(pf, PFILE_FLAG_MISC_QUIET)) ? 0 : ""; 
        break;
      case PFILE_LOG_DEBUG: 
        sev_str = (pfile_flag_test(pf, PFILE_FLAG_DEBUG_COMPILER)
            || (pf && ((pf->debug_sub & PFILE_DBGSUB_STACK) != 0))) ? "" : 0; 
        break;
    }
    if (sev_str) {
      if ((pf->statement_start.line
            && ((PFILE_LOG_ERR == plog) 
              || (PFILE_LOG_WARN == plog)
        || (PFILE_LOG_CRIT == plog)))) {
        fprintf(dst, "%s:%u: ", pfile_source_name_get(pf->statement_start.src),
            pf->statement_start.line);
      }
      fprintf(dst, "%s", sev_str);
      vfprintf(dst, fmt, lst);
      fputc('\n', dst);
      fflush(dst);
    }
  }
}

void pfile_log(pfile_t *pf, pfile_log_t plog, const char *fmt, ...)
{
  va_list lst;

  va_start(lst, fmt);
  pfile_log_v(pf, plog, BOOLEAN_FALSE, fmt, lst);
  va_end(lst);
}

/*
 * Log a message that must be reported even inside a compile-time-disabled
 * region (pfile_log drops everything while pfile_codegen_disable is set,
 * because `if DEBUG then ... end if' bodies are not compiled and their
 * unresolved names are expected).  A hard parser limit is not expected --
 * silently dropping it would turn "nested too deeply" into a truncated
 * program that compiles with 0 errors.
 */
void pfile_log_force(pfile_t *pf, pfile_log_t plog, const char *fmt, ...)
{
  va_list lst;

  va_start(lst, fmt);
  pfile_log_v(pf, plog, BOOLEAN_TRUE, fmt, lst);
  va_end(lst);
}

/*
 * Out-of-memory policy.
 *
 * Memory exhaustion is an environment failure, not a source error.  Before
 * this, pfile_log_syserr() logged "internal error out of memory" and every
 * caller carried on against objects that had never been created: a probe
 * limited to 15 MB produced 125 unrelated diagnostics, and at 8 MB the
 * compiler aborted inside the value-staleness detector.  There is no
 * meaningful way to finish building the IR after an allocation fails, so
 * the first failure reports once and stops the process with a non-zero
 * status -- the same choice every mainstream compiler makes.  Recovery is
 * deliberately NOT attempted: a half-built IR has no safe continuation.
 */
void pfile_oom_report(pfile_t *pf)
{
  FILE  *dst;

  dst = (pf && pf->f_log) ? pf->f_log : stdout;
  fprintf(dst, "error: out of memory; compilation stopped\n");
  fflush(dst);
  if (dst != stdout) {
    fflush(stdout);
  }
  exit(EXIT_FAILURE);
}

/*
 * mem_alloc()'s handler for the duration of a compile: report through the
 * compile's own log stream and stop.  Installing this for the whole
 * pfile_open .. pfile_close window is what makes the OOM policy hold for
 * EVERY allocation site instead of the handful that check their result.
 */
static void
pfile_oom_handler(void *context)
{
  pfile_oom_report((pfile_t *) context);
}

/*
 * NAME
 *   pfile_log_syserr
 *
 * DESCRIPTION
 *   log a system error
 *
 * PARAMETERS
 *   pf : pfile
 *   rc : result (a result_t, or errno's ENOMEM)
 *
 * NOTES
 *   Used mostly for ``out of memory'' and such.  A memory failure is
 *   fatal (see pfile_oom_report above); everything else is logged.
 */
void pfile_log_syserr(pfile_t *pf, result_t rc)
{
  if (RESULT_OK != rc) {
    const char *str;

    /* A memory failure is not a per-statement error: nothing downstream
     * can be trusted once an allocation has failed.  Callers pass either
     * the result_t code or errno's ENOMEM. */
    if ((RESULT_MEMORY == rc) || (ENOMEM == (int) rc)) {
      pfile_oom_report(pf);
      return;
    }
    str = "{??unknown??}";
    switch (rc) {
      case RESULT_OK:             str = " no error";       break;
      case RESULT_MEMORY:         str = " out of memory";  break;
      case RESULT_SYNTAX:         str = " syntax error";   break;
      case RESULT_NOT_FOUND :     str = " not found";      break;
      case RESULT_DIVIDE_BY_ZERO: str = " divide by zero"; break;
      case RESULT_EXISTS:         str = " exists";         break;
      case RESULT_RANGE:          str = " out of range";   break;
      case RESULT_INTERNAL:       str = " internal error"; break;
      case RESULT_INVALID:        str = " invalid";        break;
    }
    pfile_log(pf, PFILE_LOG_ERR, PFILE_MSG_INTERNAL_ERROR, str);
  }
}

/*
 * NAME
 *   pfile_variable_find
 *
 * DESCRIPTION
 *   find an existing variable
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   plog     : how to report a miss
 *   name     : name to find
 *   blk      : [out] block that holds it
 *
 * RETURN
 *   the variable, or VARIABLE_NONE
 */
variable_t pfile_variable_find(pfile_t *pf, pfile_log_t plog,
  const char *name, pfile_block_t **blk)
{
  variable_t    var;
  pfile_proc_t *proc;

  for (var = 0, proc = pf->proc_active;
       proc && !var;
       proc = pfile_proc_parent_get(proc)) {
    var = pfile_proc_variable_find(proc, name, blk);
  }
  if (!var) {
    pfile_log(pf, plog, PFILE_MSG_NOT_FOUND, name);
  }
  return var;
}

/*
 * NAME
 *   pfile_value_find
 *
 * DESCRIPTION
 *   find an existing variable & wrap it in a value
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   plog     : how to report a miss
 *   name     : name to find
 *
 * RETURN
 *   the value, or VALUE_NONE
 */
value_t pfile_value_find(pfile_t *pf, pfile_log_t plog,
  const char *name)
{
  variable_t var;
  value_t    val;

  val = 0;
  var = pfile_variable_find(pf, plog, name, 0);
  if (var) {
    val = value_alloc(var);
    if (!val) {
      pfile_log_syserr(pf, ENOMEM);
    }
    variable_release(var);
  }
  return val;
}

/*
 * NAME
 *   pfile_variable_alloc
 *
 * DESCRIPTION
 *   allocate a variable
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   which    : PFILE_VARIABLE_ALLOC_* scope
 *   name     : variable name, or 0
 *   def      : variable definition
 *   master   : master variable, or VARIABLE_NONE
 *   dst      : [out] holds the variable
 *
 * RETURN
 *   RESULT_OK, RESULT_EXISTS, ...
 */
result_t pfile_variable_alloc(pfile_t *pf, pfile_variable_alloc_t which,
    const char *name, variable_def_t def, variable_t master, variable_t *dst)
{
  result_t   rc;
  variable_t var;

  rc = pfile_proc_variable_alloc(
    (PFILE_VARIABLE_ALLOC_GLOBAL == which) 
      ? pf->proc_root : pf->proc_active, 
    which, (name) ? pfile_tag_alloc(pf, name) : TAG_NONE, def, master, pf, 
    &var);
  if (RESULT_OK != rc) {
    if (RESULT_EXISTS == rc) {
      pfile_log(pf, PFILE_LOG_ERR, PFILE_MSG_MULTI_DEF, name);
    } else {
      pfile_log_syserr(pf, rc);
    }
  } else {
    if (dst) {
      *dst = var;
    } else {
      variable_release(var);
    }
  }
  return rc;
}

label_t pfile_label_alloc(pfile_t *pf, const char *label)
{
  char    name[32];
  label_t lbl;

  if (label) {
    result_t rc;
    tag_t    tag;

    lbl = LABEL_NONE;
    tag = pfile_tag_alloc(pf, label);
    if (!tag) {
      /* OOM: a NULL tag would reach pfile_block_label_find() and strcmp()
       * against a NULL name (SIGSEGV at 7.5 MB); route it to the fatal
       * OOM policy instead of a normal codegen path. */
      pfile_log_syserr(pf, ENOMEM);
      return LABEL_NONE;
    }
    rc = pfile_proc_label_alloc(pf->proc_active, tag, &lbl);
    if (RESULT_EXISTS == rc) {
      pfile_log(pf, PFILE_LOG_ERR, "label exists");
      tag_release(tag);
    } else if (!lbl) {
      pfile_log_syserr(pf, ENOMEM);
      tag_release(tag);
    }
  } else {
    if (pf->label_temp_ptr) {
      lbl = pf->label_temp_ptr;
      pf->label_temp_ptr = label_next_get(pf->label_temp_ptr);
      label_lock(lbl);
    } else {
      sprintf(name, "_l%u", ++pf->label_temp_ct);
      lbl = label_alloc(pfile_tag_alloc(pf, name));
      if (!lbl) {
        pfile_log_syserr(pf, ENOMEM);
      } else {
        label_list_append(&pf->label_temp, lbl);
      }
    }
  }
  return lbl;
}

label_t pfile_label_temp_head_get(pfile_t *pf)
{
  return label_list_head(&pf->label_temp);
}

/*
 * NAME
 *   pfile_label_find
 *
 * DESCRIPTION
 *   find an existing label
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   plog     : how to report a miss
 *   name     : name to find
 *
 * RETURN
 *   the label, or LABEL_NONE
 */
label_t pfile_label_find(pfile_t *pf, pfile_log_t plog, const char *name)
{
  label_t       lbl;
  pfile_proc_t *proc;

  for (proc = pf->proc_active, lbl = LABEL_NONE;
       proc && !lbl;
       proc = pfile_proc_parent_get(proc)) {
    lbl = pfile_proc_label_find(proc, name);
  }
  if (!lbl) {
    pfile_log(pf, plog, PFILE_MSG_NOT_FOUND, name);
  }
  return lbl;
}

/*
 * NAME
 *   pfile_mem_minimize
 *
 * DESCRIPTION
 *   pre-allocation memory sweep -- currently a no-op
 *
 * NOTES
 *   it used to free unused labels and temporaries just before the
 *   allocator ran, when memory was at a premium. The sweep it called
 *   (pfile_label_remove_unused) no longer exists, so the calls are
 *   commented out in the body and the function returns immediately; the
 *   call site in pfile_cmd_dump() is kept so the pass order still reads
 *   the same.
 */

static void pfile_mem_minimize(pfile_t *pf)
{
  UNUSED(pf);
  /*pfile_label_remove_unused(pf, &pf->label_user, "user");*/
  /*pfile_label_remove_unused(pf, &pf->label_temp, "temporary");*/
}

/* this runs through the file and fixes up temporary variable offsets
 * a temporary value is fully defined by the (var/offset). since
 * offset.var is unique the constant value can be changed with no
 * ill effects.
 */ 
boolean_t value_is_temp(const value_t val)
{
  const char *ptr;
  size_t name_len;

  ptr = value_name_get(val);
  if (!ptr) return BOOLEAN_FALSE;
  
  name_len = strlen(ptr);
  
  /* Check bounds before memcmp to prevent buffer overflow */
  if (name_len < (sizeof(PFILE_TMP_VARNAME) - 1) && 
      name_len < (sizeof(PFILE_BTMP_VARNAME) - 1)) {
    return BOOLEAN_FALSE;
  }
  
  return (!memcmp(ptr, PFILE_TMP_VARNAME, sizeof(PFILE_TMP_VARNAME) - 1) 
          || !memcmp(ptr, PFILE_BTMP_VARNAME, sizeof(PFILE_BTMP_VARNAME) - 1)) 
         ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/*
 * Interval-based `_temp` offset allocation (replaces the per-statement
 * stack discipline, 2026-10-05).
 *
 * Every temp of a procedure lives inside that procedure's single `_temp`
 * variable; each temp value's byte offset rides in its private baseofs
 * constant. The old walk handed every destination temp a fresh offset and
 * only reset the cursor at STATEMENT_END, so any compiler-generated
 * expansion without statement markers (the heap-string assign/append
 * runtimes are one giant statement) stacked every temp it touched: a
 * single `s = "..."` on a 14-bit core grew `_temp` to 216 bytes although
 * only a fraction of those bytes are simultaneously live, which is what
 * made dynamic strings unusable on 128-byte-bank parts.
 *
 * Each temp's live interval is [first destination, last reference] over
 * the cmd list. Every dynamic access to a temp happens inside its static
 * interval (first-dst is the earliest write, last-ref the latest
 * read/write), so two temps whose intervals do not overlap can never be
 * live at the same dynamic point and may share bytes. Offsets are
 * allocated with a first-fit free list per `_temp` variable; the old
 * guarantee -- distinct offsets for simultaneously live temps -- is
 * preserved exactly, and strictly nested statement expressions keep their
 * old sequential offsets.
 */
struct pfile_temp_ent_ {
  value_t        baseofs;  /* the entry key: baseofs const or the value */
  variable_t     var;      /* the owning `_temp` variable */
  size_t         first;    /* cmd position of first destination */
  size_t         last;     /* cmd position of last reference */
  variable_sz_t  sz;
  variable_sz_t  offset;
  boolean_t      placed;
  boolean_t      was_read; /* read as an operand/parameter anywhere */
  boolean_t      has_const; /* key is a real baseofs const */
};

struct pfile_temp_set_ {
  struct pfile_temp_ent_ *ents;
  size_t                  ct;
  size_t                  alloc;
  /* open-addressing index over the baseofs const pointers */
  size_t                 *htab;
  size_t                  hsz;
};

#define PFILE_TEMP_ENT_NONE ((size_t) -1)

/* entry key: the temp's baseofs const (clones share it -- one storage
 * slot), or the value pointer itself for temps that carry no baseofs
 * (each such temp is its own slot; keying them all on NULL would merge
 * unrelated temps) */
static value_t pfile_temp_ent_key(const value_t val)
{
  value_t baseofs;

  baseofs = value_baseofs_get(val);
  return baseofs ? baseofs : val;
}

static size_t pfile_temp_ent_hash(const value_t key)
{
  return ((size_t) key) >> 3;
}

static size_t pfile_temp_ent_lookup(const struct pfile_temp_set_ *set,
    const value_t key)
{
  size_t hh;

  if (!set->hsz || !key) {
    return PFILE_TEMP_ENT_NONE;
  }
  for (hh = pfile_temp_ent_hash(key) & (set->hsz - 1);
      set->htab[hh];
      hh = (hh + 1) & (set->hsz - 1)) {
    if (set->ents[set->htab[hh] - 1].baseofs == key) {
      return set->htab[hh] - 1;
    }
  }
  return PFILE_TEMP_ENT_NONE;
}

static boolean_t pfile_temp_ent_add(struct pfile_temp_set_ *set, value_t val,
    size_t pos)
{
  value_t key;
  size_t  ii;

  /* value_clone copies the baseofs const by reference: clones are one
   * storage slot, so the slot's const is the entry identity -- keying
   * on the value pointer would let two clones be placed independently
   * while the shared const records only whichever offset was assigned
   * last. Temps with no baseofs const key on the value itself. */
  key = pfile_temp_ent_key(val);
  ii = pfile_temp_ent_lookup(set, key);
  if (PFILE_TEMP_ENT_NONE != ii) {
    if (pos > set->ents[ii].last) {
      set->ents[ii].last = pos;
    }
    if (pos < set->ents[ii].first) {
      set->ents[ii].first = pos;
    }
    return BOOLEAN_TRUE;
  }
  if (set->ct == set->alloc) {
    size_t naw;

    naw = set->alloc ? set->alloc * 2 : 64;
    set->ents = REALLOC(set->ents, naw * sizeof(*set->ents));
    if (!set->ents) {
      return BOOLEAN_FALSE;
    }
    set->alloc = naw;
  }
  if (set->ct * 2 >= set->hsz) {
    size_t nsz;
    size_t hh;

    nsz = set->hsz ? set->hsz * 2 : 256;
    set->htab = REALLOC(set->htab, nsz * sizeof(*set->htab));
    if (!set->htab) {
      return BOOLEAN_FALSE;
    }
    set->hsz = nsz;
    for (hh = 0; hh < set->hsz; hh++) {
      set->htab[hh] = 0;
    }
    for (hh = 0; hh < set->ct; hh++) {
      size_t jj;

      for (jj = pfile_temp_ent_hash(set->ents[hh].baseofs) & (set->hsz - 1);
          set->htab[jj];
          jj = (jj + 1) & (set->hsz - 1)) {
        ; /* null body */
      }
      set->htab[jj] = hh + 1;
    }
  }
  set->ents[set->ct].baseofs = key;
  set->ents[set->ct].var     = value_variable_get(val);
  set->ents[set->ct].first   = pos;
  set->ents[set->ct].last    = pos;
  set->ents[set->ct].sz      = value_sz_get(val);
  set->ents[set->ct].offset  = 0;
  set->ents[set->ct].placed  = BOOLEAN_FALSE;
  set->ents[set->ct].was_read = BOOLEAN_FALSE;
  set->ents[set->ct].has_const =
    (key != val) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
  {
    size_t hh;

    for (hh = pfile_temp_ent_hash(key) & (set->hsz - 1);
        set->htab[hh];
        hh = (hh + 1) & (set->hsz - 1)) {
      ; /* null body */
    }
    set->htab[hh] = set->ct + 1;
  }
  set->ct++;
  return BOOLEAN_TRUE;
}

static void pfile_temp_ent_touch(struct pfile_temp_set_ *set, value_t val,
    size_t pos, boolean_t is_read)
{
  size_t ii;

  if (!val) {
    return;
  }
  ii = pfile_temp_ent_lookup(set, pfile_temp_ent_key(val));
  if (PFILE_TEMP_ENT_NONE != ii) {
    if (pos > set->ents[ii].last) {
      set->ents[ii].last = pos;
    }
    if (pos < set->ents[ii].first) {
      /* reference before the first destination -- extend the interval
       * so the temp cannot alias an earlier temp over that span */
      set->ents[ii].first = pos;
    }
    if (is_read) {
      set->ents[ii].was_read = BOOLEAN_TRUE;
    }
  }
}

/* a subscripted value (heap-array element) is addressed at run time
 * through its baseofs chain: every temp in the chain is read here even
 * though it is not a direct cmd operand. Without this touch the temp
 * fixup can hand the chain's slot to another temp written between the
 * chain temp's last direct use and this use -- the load `t = 0;
 * t += heap[idx]` then zeroes idx and dereferences heap[0]. */
static void pfile_temp_ent_touch_baseofs(struct pfile_temp_set_ *set,
    value_t val, size_t pos)
{
  value_t  ofs;
  unsigned depth;

  for (ofs = val ? value_baseofs_get(val) : 0, depth = 0;
      ofs && (depth < 4);
      ofs = value_baseofs_get(ofs), depth++) {
    pfile_temp_ent_touch(set, ofs, pos, BOOLEAN_TRUE);
  }
}

struct pfile_temp_event_ {
  size_t   pos;
  unsigned kind;   /* 0 = allocate, 1 = free */
  size_t   ent;
};

/* a loop region is the position hull of one backward branch: any temp
 * whose interval touches it may execute around the back edge, so its
 * value must survive the whole region -- extend the interval to the hull
 * before placement or a loop-carried temp (written before the loop, read
 * at the loop top every iteration) could share bytes with a temp written
 * inside the loop whose static interval sits after the loop-top read */
struct pfile_temp_region_ {
  size_t lo;
  size_t hi;
};

struct pfile_temp_lblpos_ {
  label_t lbl;
  size_t  pos;
  boolean_t is_label;
};

static int pfile_temp_lblpos_cmp(const void *A, const void *B)
{
  const struct pfile_temp_lblpos_ *a = A;
  const struct pfile_temp_lblpos_ *b = B;

  if (a->lbl != b->lbl) {
    return ((uintptr_t) a->lbl > (uintptr_t) b->lbl)
      - ((uintptr_t) a->lbl < (uintptr_t) b->lbl);
  }
  if (a->pos != b->pos) {
    return (a->pos > b->pos) - (a->pos < b->pos);
  }
  return (int) a->is_label - (int) b->is_label;
}

static int pfile_temp_region_cmp(const void *A, const void *B)
{
  const struct pfile_temp_region_ *a = A;
  const struct pfile_temp_region_ *b = B;

  if (a->lo != b->lo) {
    return (a->lo > b->lo) - (a->lo < b->lo);
  }
  return (a->hi > b->hi) - (a->hi < b->hi);
}

static int pfile_temp_event_cmp(const void *A, const void *B)
{
  const struct pfile_temp_event_ *a = A;
  const struct pfile_temp_event_ *b = B;

  if (a->pos != b->pos) {
    return (a->pos > b->pos) - (a->pos < b->pos);
  }
  /* allocations sort before frees at one position: the read/write order
   * inside a single cmd is not guaranteed, so a temp first written where
   * another has its last reference must not take its bytes */
  return (int) a->kind - (int) b->kind;
}

/* one interval sweep over the entries sharing `var`; returns the extent */
static variable_sz_t pfile_temp_group_place(
    struct pfile_temp_set_ *set, variable_t var)
{
  struct pfile_temp_event_ *events;
  size_t                    evt_ct;
  variable_sz_t             top;
  variable_sz_t            *hole_off;
  variable_sz_t            *hole_sz;
  size_t                    hole_ct;
  size_t                    ii;

  events = MALLOC(set->ct * 2 * sizeof(*events));
  if (!events) {
    return 0;
  }
  evt_ct = 0;
  for (ii = 0; ii < set->ct; ii++) {
    if (set->ents[ii].var != var) {
      continue;
    }
    events[evt_ct].pos  = set->ents[ii].first;
    events[evt_ct].kind = 0;
    events[evt_ct].ent  = ii;
    evt_ct++;
    events[evt_ct].pos  = set->ents[ii].last;
    events[evt_ct].kind = 1;
    events[evt_ct].ent  = ii;
    evt_ct++;
  }
  qsort(events, evt_ct, sizeof(*events), pfile_temp_event_cmp);
  hole_off = MALLOC((evt_ct + 1) * sizeof(*hole_off));
  hole_sz  = MALLOC((evt_ct + 1) * sizeof(*hole_sz));
  if (!hole_off || !hole_sz) {
    FREE(events);
    FREE(hole_off);
    FREE(hole_sz);
    return 0;
  }
  hole_ct = 0;
  top     = 0;
  for (ii = 0; ii < evt_ct; ii++) {
    struct pfile_temp_ent_ *ent;

    ent = &set->ents[events[ii].ent];
    if (events[ii].kind) {
      /* free: merge into the offset-sorted hole list */
      size_t jj;
      size_t kk;

      for (jj = 0;
          (jj < hole_ct) && (hole_off[jj] < ent->offset);
          jj++) {
        ; /* null body */
      }
      for (kk = hole_ct; kk > jj; kk--) {
        hole_off[kk] = hole_off[kk - 1];
        hole_sz[kk]  = hole_sz[kk - 1];
      }
      hole_off[jj] = ent->offset;
      hole_sz[jj]  = ent->sz;
      hole_ct++;
      if ((jj + 1 < hole_ct)
        && (hole_off[jj] + hole_sz[jj] == hole_off[jj + 1])) {
        hole_sz[jj] += hole_sz[jj + 1];
        for (kk = jj + 1; kk + 1 < hole_ct; kk++) {
          hole_off[kk] = hole_off[kk + 1];
          hole_sz[kk]  = hole_sz[kk + 1];
        }
        hole_ct--;
      }
      if (jj && (hole_off[jj - 1] + hole_sz[jj - 1] == hole_off[jj])) {
        hole_sz[jj - 1] += hole_sz[jj];
        for (kk = jj; kk + 1 < hole_ct; kk++) {
          hole_off[kk] = hole_off[kk + 1];
          hole_sz[kk]  = hole_sz[kk + 1];
        }
        hole_ct--;
      }
    } else {
      size_t jj;

      for (jj = 0; jj < hole_ct; jj++) {
        if (hole_sz[jj] >= ent->sz) {
          break;
        }
      }
      if (jj < hole_ct) {
        ent->offset = hole_off[jj];
        if (hole_sz[jj] == ent->sz) {
          for (; jj + 1 < hole_ct; jj++) {
            hole_off[jj] = hole_off[jj + 1];
            hole_sz[jj]  = hole_sz[jj + 1];
          }
          hole_ct--;
        } else {
          hole_off[jj] += ent->sz;
          hole_sz[jj]  -= ent->sz;
        }
      } else {
        ent->offset = top;
        top        += ent->sz;
      }
      ent->placed = BOOLEAN_TRUE;
    }
  }
  FREE(events);
  FREE(hole_off);
  FREE(hole_sz);
  return top;
}

/* Grow V's definition to the slot VAL observes.  A `_temp` slot is
 * identified by its base-offset CONST, and one slot can be observed through
 * several variables once a body is DUPLICATED (pfile_cmd_block_dup copies
 * the body's `_temp` variable, and the copies keep the shared offset const):
 * the placement pass sees one entry per slot and records only the FIRST
 * variable, so the duplicate's variable kept its old definition while the
 * code addressed the same offsets -- an under-sized temp area that the
 * allocator then overlaid with live variables. */
static void pfile_temp_slot_grow(value_t val)
{
  variable_t     var;
  value_t        baseofs;
  variable_sz_t  need;
  variable_def_t def;

  if (!val || !value_is_temp(val) || value_is_boolean(val)) {
    return;
  }
  baseofs = value_baseofs_get(val);
  if (!baseofs || !value_is_const(baseofs)) {
    return;
  }
  var = value_variable_get(val);
  if (!var || (VARIABLE_NONE == var)
      || !variable_name_get(var)
      || strcmp(variable_name_get(var), PFILE_TMP_VARNAME)) {
    return;
  }
  need = (variable_sz_t) value_const_get(baseofs) + value_sz_get(val);
  if (variable_sz_get(var) >= need) {
    return;
  }
  def = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
      VARIABLE_DEF_FLAG_NONE, need);
  if (def) {
    variable_def_set(var, def);
  }
}

/* every variable that observes a placed temp slot must be big enough --
 * see pfile_temp_slot_grow */
static void pfile_temp_slot_fix_vars(pfile_t *pf)
{
  cmd_t cmd;

  for (cmd = pf->cmd_head; cmd; cmd = cmd_link_get(cmd)) {
    switch (cmd_type_get(cmd)) {
      case CMD_TYPE_OPERATOR:
        pfile_temp_slot_grow(cmd_opdst_get(cmd));
        pfile_temp_slot_grow(cmd_opval1_get(cmd));
        pfile_temp_slot_grow(cmd_opval2_get(cmd));
        break;
      case CMD_TYPE_BRANCH:
        {
          size_t        ct;
          value_t      *params;

          params = cmd_brproc_params_get(cmd);
          ct     = cmd_brproc_param_ct_get(cmd);
          while (params && ct--) {
            pfile_temp_slot_grow(params[ct]);
          }
        }
        pfile_temp_slot_grow(cmd_brval_get(cmd));
        break;
      case CMD_TYPE_ASSERT:
        pfile_temp_slot_grow(cmd_assert_value_get(cmd));
        break;
      case CMD_TYPE_ASM:
        pfile_temp_slot_grow(cmd_asm_val_get(cmd));
        break;
      default:
        break;
    }
  }
}

void pfile_temp_fixup(pfile_t *pf)
{
  struct pfile_temp_set_ set;
  cmd_t                  cmd;
  size_t                 pos;
  size_t                 ii;
  size_t                *eos_list;
  size_t                 eos_ct;
  unsigned char          inline_stk[128];
  unsigned               isp;

  UNUSED(pf);
  set.ents  = 0;
  set.ct    = 0;
  set.alloc = 0;
  set.htab  = 0;
  set.hsz   = 0;
  eos_list  = 0;
  eos_ct    = 0;
  isp       = 0;

  pos = 0;
  for (cmd = pf->cmd_head; cmd; cmd = cmd_link_get(cmd), pos++) {
    cmd_type_t type;

    type = cmd_type_get(cmd);
    if (CMD_TYPE_BLOCK_START == type) {
      if (isp < sizeof(inline_stk)) {
        inline_stk[isp++] =
          cmd_flag_test(cmd, CMD_FLAG_INLINE_DUP_BLOCK) ? 1 : 0;
      }
    } else if (CMD_TYPE_BLOCK_END == type) {
      if (isp) {
        isp--;
      }
    }
    if (CMD_TYPE_OPERATOR == type) {
      value_t dst;
      value_t val1;
      value_t val2;

      dst  = cmd_opdst_get(cmd);
      val1 = cmd_opval1_get(cmd);
      val2 = cmd_opval2_get(cmd);
      if (dst
        && value_is_temp(dst)
        && !value_is_boolean(dst)
        && !value_flag_test(dst, VALUE_FLAG_TEMPSET)) {
        value_flag_set(dst, VALUE_FLAG_TEMPSET);
        (void) pfile_temp_ent_add(&set, dst, pos);
      }
      pfile_temp_ent_touch(&set, val1, pos, BOOLEAN_TRUE);
      pfile_temp_ent_touch(&set, val2, pos, BOOLEAN_TRUE);
      pfile_temp_ent_touch(&set, dst, pos, BOOLEAN_FALSE);
      pfile_temp_ent_touch_baseofs(&set, val1, pos);
      pfile_temp_ent_touch_baseofs(&set, val2, pos);
      pfile_temp_ent_touch_baseofs(&set, dst, pos);
    } else if (CMD_TYPE_BRANCH == type) {
      const value_t *brproc_params;
      value_t        brval;
      size_t         ct;
      size_t         jj;

      brproc_params = cmd_brproc_params_get(cmd);
      brval         = cmd_brval_get(cmd);
      ct            = cmd_brproc_param_ct_get(cmd);
      if (brproc_params) {
        for (jj = 0; jj < ct; jj++) {
          value_t dst;
          boolean_t is_out;

          dst = brproc_params[jj];
          is_out = !jj
            || (dst && value_dflag_test(dst, VARIABLE_DEF_FLAG_OUT));
          if (dst
            && is_out
            && value_is_temp(dst)
            && !value_flag_test(dst, VALUE_FLAG_TEMPSET)
            && !value_is_boolean(dst)) {
            value_flag_set(dst, VALUE_FLAG_TEMPSET);
            (void) pfile_temp_ent_add(&set, dst, pos);
          }
          pfile_temp_ent_touch(&set, dst, pos, !is_out);
          pfile_temp_ent_touch_baseofs(&set, dst, pos);
        }
      }
      pfile_temp_ent_touch(&set, brval, pos, BOOLEAN_TRUE);
      pfile_temp_ent_touch_baseofs(&set, brval, pos);
    } else if (CMD_TYPE_ASSERT == type) {
      pfile_temp_ent_touch(&set, cmd_assert_value_get(cmd), pos,
          BOOLEAN_TRUE);
    } else if (CMD_TYPE_ASM == type) {
      pfile_temp_ent_touch(&set, cmd_asm_val_get(cmd), pos, BOOLEAN_TRUE);
    } else if (CMD_TYPE_STATEMENT_END == type) {
      unsigned kk;
      unsigned in_inline;

      /* an EOS inside an inlined procedure body (duplicate BLOCK from
       * pfile_cmd_block_dup) does not end the enclosing user statement
       * -- the caller's write-only temps may be consumed by codegen
       * addressing past it (jalv2compiler #26 shape) */
      in_inline = 0;
      for (kk = 0; kk < isp; kk++) {
        in_inline += inline_stk[kk];
      }
      if (!in_inline) {
        size_t *nl;

        nl = REALLOC(eos_list, (eos_ct + 1) * sizeof(*eos_list));
        if (nl) {
          eos_list = nl;
          eos_list[eos_ct] = pos;
          eos_ct++;
        }
      }
    }
  }

  /* a temp never read as an operand/parameter may still be consumed by
   * codegen-internal machinery (the word promotion of a byte temp reads
   * its slot AND its hi-twin's slot inside one ADD, invisible at cmd
   * level) -- keep such write-only temps alive to the end of their
   * statement, exactly the span the old per-statement discipline gave
   * them, so no later temp in the statement reuses their bytes */
  for (ii = 0; ii < set.ct; ii++) {
    if (!set.ents[ii].was_read) {
      size_t kk;

      for (kk = 0; kk < eos_ct; kk++) {
        if (eos_list[kk] > set.ents[ii].first) {
          if (eos_list[kk] > set.ents[ii].last) {
            set.ents[ii].last = eos_list[kk];
          }
          break;
        }
      }
      if (kk == eos_ct) {
        /* no statement end follows (proc tail / generated code) --
         * hold the slot to the end of the walk */
        if (pos > set.ents[ii].last) {
          set.ents[ii].last = pos;
        }
      }
    }
  }
  FREE(eos_list);

  /* loop regions: hulls of backward branches. A temp interval touching
   * a region is extended to the region hull (to fixpoint), because the
   * back edge carries values around that a straight-line interval model
   * would consider dead. */
  {
    struct pfile_temp_lblpos_  *lpos;
    size_t                       lpos_ct;
    struct pfile_temp_region_  *regions;
    size_t                       region_ct;
    size_t                       pos2;
    cmd_t                        cmd2;
    boolean_t                    changed;

    lpos     = MALLOC((pos + 1) * sizeof(*lpos));
    regions  = MALLOC((pos + 1) * sizeof(*regions));
    if (lpos && regions) {
      lpos_ct   = 0;
      region_ct = 0;
      for (cmd2 = pf->cmd_head, pos2 = 0; cmd2; cmd2 = cmd_link_get(cmd2), pos2++) {
        label_t lbl;

        if (CMD_TYPE_LABEL == cmd_type_get(cmd2)) {
          lbl = cmd_label_get(cmd2);
          if (lbl) {
            lpos[lpos_ct].lbl     = lbl;
            lpos[lpos_ct].pos     = pos2;
            lpos[lpos_ct].is_label = BOOLEAN_TRUE;
            lpos_ct++;
          }
        } else if (CMD_TYPE_BRANCH == cmd_type_get(cmd2)) {
          lbl = cmd_brdst_get(cmd2);
          if (lbl) {
            lpos[lpos_ct].lbl      = lbl;
            lpos[lpos_ct].pos      = pos2;
            lpos[lpos_ct].is_label = BOOLEAN_FALSE;
            lpos_ct++;
          }
        }
      }
      qsort(lpos, lpos_ct, sizeof(*lpos), pfile_temp_lblpos_cmp);
      /* per label group (ascending position): the LABEL record anchors
       * the site; every branch record after it is a backward branch */
      {
        size_t gg;

        gg = 0;
        while (gg < lpos_ct) {
          size_t hh;
          size_t anchor;

          anchor = PFILE_TEMP_ENT_NONE;
          for (hh = gg; hh < lpos_ct && lpos[hh].lbl == lpos[gg].lbl; hh++) {
            if (lpos[hh].is_label && PFILE_TEMP_ENT_NONE == anchor) {
              anchor = hh;
            }
          }
          if (PFILE_TEMP_ENT_NONE != anchor) {
            size_t ii2;

            for (ii2 = gg; ii2 < hh; ii2++) {
              if (!lpos[ii2].is_label && (lpos[ii2].pos > lpos[anchor].pos)) {
                regions[region_ct].lo = lpos[anchor].pos;
                regions[region_ct].hi = lpos[ii2].pos;
                region_ct++;
              }
            }
          }
          gg = hh;
        }
      }
      qsort(regions, region_ct, sizeof(*regions), pfile_temp_region_cmp);
      /* keep nested/overlapping hulls SEPARATE: a merged hull hides the
       * inner loop a temp is carried around (a temp written before an
       * inner loop but inside the merged outer hull looked "entirely
       * inside" and was not extended across the inner back edge). Only
       * exact duplicates (several branches to one label) are dropped. */
      {
        size_t rr;
        size_t gg2;

        rr = 0;
        for (gg2 = 1; gg2 < region_ct; gg2++) {
          if (regions[gg2].lo == regions[rr].lo
              && regions[gg2].hi == regions[rr].hi) {
            continue;
          }
          rr++;
          regions[rr] = regions[gg2];
        }
        region_ct = region_ct ? rr + 1 : 0;
      }
      /* extend crossing intervals to region hulls until stable. Only
       * temps that CROSS a region boundary are loop-carried: a temp
       * written before the region and read inside must survive every
       * iteration (extend `last` over the region), a temp written inside
       * and read after must not share with anything in the region
       * (extend `first` under it). A temp entirely inside the region is
       * rewritten before it is read on every path and may keep sharing. */
      do {
        size_t rr;

        changed = BOOLEAN_FALSE;
        for (rr = 0; rr < region_ct; rr++) {
          for (ii = 0; ii < set.ct; ii++) {
            if (set.ents[ii].first > regions[rr].hi) {
              continue;
            }
            if (set.ents[ii].last < regions[rr].lo) {
              continue;
            }
            if (set.ents[ii].first < regions[rr].lo) {
              /* enters the region from before */
              if (set.ents[ii].last < regions[rr].hi) {
                set.ents[ii].last = regions[rr].hi;
                changed = BOOLEAN_TRUE;
              }
            }
            if (set.ents[ii].last > regions[rr].hi) {
              /* leaves the region */
              if (set.ents[ii].first > regions[rr].lo) {
                set.ents[ii].first = regions[rr].lo;
                changed = BOOLEAN_TRUE;
              }
            }
          }
        }
      } while (changed);
    }
    FREE(lpos);
    FREE(regions);
  }

  /* place each procedure's temps as one interval group */
  for (ii = 0; ii < set.ct; ii++) {
    variable_t var;

    if (set.ents[ii].placed) {
      continue;
    }
    var = set.ents[ii].var;
    if (!pfile_temp_group_place(&set, var)) {
      /* allocation failure -- fall back to sequential packing for this
       * procedure's temps (the old stack shape) */
      variable_sz_t seq;
      size_t        jj;

      seq = 0;
      for (jj = ii; jj < set.ct; jj++) {
        if (set.ents[jj].var == var) {
          set.ents[jj].offset = seq;
          set.ents[jj].placed = BOOLEAN_TRUE;
          seq += set.ents[jj].sz;
        }
      }
    }
  }
  /* assign the offsets (and grow each `_temp` def to its peak) */
  for (ii = 0; ii < set.ct; ii++) {
    variable_sz_t need;

    if (pfile_debug_sub_test(pf, PFILE_DBGSUB_VALLOC)) {
      fprintf(stderr, "jal tempfix: sz=%u first=%lu last=%lu -> ofs=%u\n",
          (unsigned) set.ents[ii].sz,
          (unsigned long) set.ents[ii].first,
          (unsigned long) set.ents[ii].last,
          (unsigned) set.ents[ii].offset);
    }
    if (set.ents[ii].has_const) {
      value_const_set(set.ents[ii].baseofs, set.ents[ii].offset);
    }
    need = set.ents[ii].offset + set.ents[ii].sz;
    if (variable_sz_get(set.ents[ii].var) < need) {
      variable_def_t def;

      def = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
          VARIABLE_DEF_FLAG_NONE, need);
      variable_def_set(set.ents[ii].var, def);
    }
  }
  pfile_temp_slot_fix_vars(pf);
  FREE(set.ents);
  FREE(set.htab);
  /* a `_temp` variable is created lazily but its def is only grown by
   * entries above; if every temp it holds was eliminated from the cmd
   * list before this pass (or carried a zero-size def), placement would
   * see a zero-byte variable and abort. Inline-body duplication can
   * also copy a `_temp` into a caller block before any growth, so walk
   * every block, not just the proc's own slot. Reserve one byte -- the
   * same minimum the old sequential discipline left behind. */
  {
    pfile_proc_t *proc;

    for (proc = pfile_proc_root_get(pf); proc;
        proc = pfile_proc_next(proc)) {
      pfile_block_t *stk[64];
      size_t        sp;

      sp = 0;
      if (sp < sizeof(stk) / sizeof(*stk)) {
        stk[sp++] = pfile_proc_block_root_get(proc);
      }
      while (sp) {
        pfile_block_t *blk;
        variable_t     tvar;
        pfile_block_t *child;

        blk = stk[--sp];
        for (tvar = pfile_block_variable_list_head(blk); tvar;
            tvar = variable_link_get(tvar)) {
          const char *nm;

          nm = variable_name_get(tvar);
          if (nm
            && !strcmp(nm, PFILE_TMP_VARNAME)
            && !variable_sz_get(tvar)) {
            variable_def_t def;

            def = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
                VARIABLE_DEF_FLAG_NONE, 1);
            variable_def_set(tvar, def);
          }
        }
        for (child = pfile_block_child_get(blk); child;
            child = pfile_block_sibbling_get(child)) {
          if (sp < sizeof(stk) / sizeof(*stk)) {
            stk[sp++] = child;
          }
        }
      }
    }
  }
}

static void pfile_cexpr_reduction_val2(value_t *pval, value_t dst,
    value_t cval)
{
  if (value_baseofs_get(*pval) == dst) {
    value_baseofs_set(*pval, cval);
  } else if (*pval == dst) {
    *pval = cval;
  }
}

static void pfile_cexpr_reduction_val(cmd_t cmd,
    value_t (*val_get)(const cmd_t cmd),
    void (*val_set)(cmd_t cmd, value_t val), value_t dst, value_t cval)
{
  value_t val;

  val = val_get(cmd);
  pfile_cexpr_reduction_val2(&val, dst, cval);
  val_set(cmd, val);
}

/*
 * NAME
 *   pfile_cexpr_reduction
 *
 * DESCRIPTION
 *   constant expression reduction
 *
 * NOTES
 *   This replaces constant expressions with a simple assignment
 *   (`dst = const`).
 *   The branch that rewrote every reference to a temporary with the
 *   folded expression is compiled out in the body (`if (1) { ... }`);
 *   only the rewrite runs, so the claim does not apply.
 *
 *   nb: *don't* check for value_is_const, instead check for
 *       the value never being assigned!
 */
void pfile_cexpr_reduction(pfile_t *pf)
{
  if (pfile_flag_test(pf, PFILE_FLAG_OPT_CEXPR_REDUCTION)) {
    cmd_t    cmd;
    cmd_t    cmd_pv;
    unsigned ct;

    ct     = 0;
    cmd_pv = CMD_NONE;
    cmd    = pf->cmd_head;
    while (cmd) {
      if (CMD_TYPE_OPERATOR == cmd_type_get(cmd)) {
        value_t dst;
        value_t val1;
        value_t val2;

        dst  = cmd_opdst_get(cmd);
        val1 = cmd_opval1_get(cmd);
        val2 = cmd_opval2_get(cmd);

        if (value_is_pseudo_const(val1) && value_is_pseudo_const(val2)) {
          value_t cval;

          if (OPERATOR_ASSIGN == cmd_optype_get(cmd)) {
            cval = val1;
            value_lock(cval);
          } else {
            pf_const_t c;

            c = pfile_op_const_exec(pf, cmd_optype_get(cmd), val1, val2);
            cval = pf_const_to_const(pf, c, value_def_get(dst));
          }
          if (1) { /* !value_is_temp(dst)) { */
            cmd_optype_set(cmd, OPERATOR_ASSIGN);
            cmd_opval1_set(cmd, cval);
            cmd_opval2_set(cmd, VALUE_NONE);
          } else {
            cmd_t cmd_ptr;

            cmd_ptr = cmd;
            do {
              cmd_ptr = cmd_link_get(cmd_ptr);
              if (CMD_TYPE_OPERATOR == cmd_type_get(cmd_ptr)) {
                pfile_cexpr_reduction_val(cmd_ptr, cmd_opval1_get, 
                    cmd_opval1_set, dst, cval);
                pfile_cexpr_reduction_val(cmd_ptr, cmd_opval2_get, 
                    cmd_opval2_set, dst, cval);
              } else if (CMD_TYPE_BRANCH == cmd_type_get(cmd_ptr)) {
                size_t   param_ct;
                value_t *params;

                pfile_cexpr_reduction_val(cmd_ptr, cmd_brval_get,
                    cmd_brval_set, dst, cval);
                param_ct = cmd_brproc_param_ct_get(cmd_ptr);
                params   = cmd_brproc_params_get(cmd_ptr);
                while (param_ct--) {
                  pfile_cexpr_reduction_val2(params + param_ct,
                      dst, cval);
                }
              } else if (CMD_TYPE_ASM == cmd_type_get(cmd_ptr)) {
                pfile_cexpr_reduction_val(cmd_ptr, cmd_asm_val_get, 
                    cmd_asm_val_set, dst, cval);
              }
            } while ((CMD_TYPE_STATEMENT_END != cmd_type_get(cmd_ptr))
              && (dst != cmd_opdst_get(cmd_ptr)));
            if (cmd_pv) {
              cmd_link_set(cmd_pv, cmd_link_get(cmd));
            } else {
              pf->cmd_head = cmd_link_get(cmd);
            }
            cmd_free(cmd);
            ct++;
            cmd = cmd_pv;
          }
          value_release(cval);
        }
      }
      cmd_pv = cmd;
      cmd = cmd_link_get(cmd_pv);
    }
    pfile_log(pf, PFILE_LOG_DEBUG, 
        "%u commands removed by constant expression reduction", ct);
  }
}

/*
 * NAME
 *   pfile_expr_reduction
 *
 * DESCRIPTION
 *   cleans up trivial expressions
 *
 * NOTES
 *   this fixes up any operators and removes redundant
 *   assignments (x = x)
 */
void pfile_expr_reduction(pfile_t *pf)
{
  if (pfile_flag_test(pf, PFILE_FLAG_OPT_EXPR_REDUCTION)) {
    cmd_t    cmd;
    cmd_t    cmd_pv;
    value_t  value_zero;
    value_t  value_one;
    unsigned ct;

    cmd_pv = CMD_NONE;
    cmd    = pf->cmd_head;
    ct     = 0;

    value_zero = pfile_constant_get(pf, 0, VARIABLE_DEF_NONE);
    value_one  = pfile_constant_get(pf, 1, VARIABLE_DEF_NONE);
    while (cmd) {
      if (CMD_TYPE_OPERATOR == cmd_type_get(cmd)) {
        (void) cmd_op_reduction(cmd, value_zero, value_one);
        if ((OPERATOR_ASSIGN == cmd_optype_get(cmd))
            && (value_is_same(cmd_opdst_get(cmd), cmd_opval1_get(cmd)))) {
          if (cmd_pv) {
            cmd_link_set(cmd_pv, cmd_link_get(cmd));
          } else {
            pf->cmd_head = cmd_link_get(cmd);
          }
          ct++;
          cmd_free(cmd);
          cmd = cmd_pv;
        }
      }
      cmd_pv = cmd;
      cmd    = cmd_link_get(cmd_pv);
    }
    value_release(value_zero);
    value_release(value_one);
    pfile_log(pf, PFILE_LOG_DEBUG, 
        "%u commands removed by expression reduction", ct);
  }
}

/*
 * create expression trees & simplify expressions
 * at this point, all expressions are in 3-part form:
 *      dst = val1 op val2
 * this makes it difficult to determine if any optimizations are possible
 * for example, x = x + 1 + 2 + 3 comes out as:
 *      t0 = x + 1
 *      t1 = t0 + 2
 *      t2 = t1 + 3
 *      x  = t2
 * whereas it could be simplified to:
 *      x  = x + 6
 * to simplify, expressions are turned into n-way trees. Above would be
 * represented as:
 *        =
 *       / \
 *      x   \  
 *             +   +   +   +
 *           x   1   2   3
 *
 * This will also help with sub-expression elimination.
 * Note: some arithmetic identities can be used here, while others
 *       cannot. For example:
 *         y = x - 10 + 10
 *       is the same as:
 *         y = x
 *       whereas:
 *         y = x / 10 * 10
 *       if *not* the same as
 *         y = x
 *       as in integer arithmetic, the former has the effect of zeroing
 *       the least significant digit!
 * It will also be important to look for other identities such as:
 *   y = x + x + x
 * is the same as:
 *   y = 3 * x
 * or
 *   y = 2 * x + x
 * depending on how I chose to do it!
 */

/*
 * determine if two nodes are identical
 */
static boolean_t pfile_expr_node_equal(pfile_t *pf,
  expr_node_t node1, expr_node_t node2)
{
  boolean_t             rc;
  expr_node_op_array_t *children1;
  expr_node_op_array_t *children2;

  UNUSED(pf);
  rc = BOOLEAN_FALSE;

  children1 = expr_node_children_get(node1);
  children2 = expr_node_children_get(node2);
  if (children1 && children2) {
    /* compare the children. note order is not important here! */
    size_t ct1;
    size_t ct2;

    ct1 = expr_node_op_array_entry_ct(children1);
    ct2 = expr_node_op_array_entry_ct(children2);
    if (ct1 == ct2) {
      unsigned long ix_seen; /* make sure the same index isn't used twice */
      size_t        ii;

      ix_seen = 0;

      rc = BOOLEAN_TRUE;
      for (ii = 0; rc && (ii < ct1); ii++) {
        expr_node_op_t entry1;
        size_t         jj;

        entry1 = *expr_node_op_array_entry_get(children1, ii);
        rc = BOOLEAN_FALSE;
        for (jj = 0; !rc && (jj < ct2); jj++) {
          if (!(ix_seen & (1UL << jj))) {
            expr_node_op_t entry2;

            entry2 = *expr_node_op_array_entry_get(children2, jj);
            if ((expr_node_op_op_get(entry1) == expr_node_op_op_get(entry2))
              && (pfile_expr_node_equal(pf, 
                expr_node_op_node_get(entry1), 
                  expr_node_op_node_get(entry2)))) {
              ix_seen |= (1UL << jj);
              rc = BOOLEAN_TRUE;
            }
          }
        }
      }
    }
  } else if (!children1
    && !children2
    && (!value_is_temp(expr_node_value_get(node1)) 
      && !value_is_temp(expr_node_value_get(node2)) 
      && value_is_same(expr_node_value_get(node1),
        expr_node_value_get(node2)))) {
    rc = BOOLEAN_TRUE;
  }
  return rc;
}

/*
 * find a similar node in the existing list
 */
static expr_node_t pfile_expr_node_find(pfile_t *pf,
  expr_node_array_t *nodes, expr_node_t node)
{
  size_t      ct;
  size_t      ii;
  expr_node_t entry;

  UNUSED(pf);
  ct = expr_node_array_entry_ct(nodes);
  for (ii = 0; ii < ct; ii++) {
    entry = *expr_node_array_entry_get(nodes, ii);
    if (pfile_expr_node_equal(pf, entry, node)) {
      break;
    }
  }
  return (ii < ct) ? entry : EXPR_NODE_NONE;
}

/*
 * given a value, create a new node or return an existing one
 */
static expr_node_t pfile_expr_node_from_value(pfile_t *pf,
  expr_node_array_t *node_array, value_t val)
{
  expr_node_t node;

  UNUSED(pf);

  node = EXPR_NODE_NONE;
  if (val) {
    size_t ii;

    for (ii = 0; ii < expr_node_array_entry_ct(node_array); ii++) {
      value_t nval;

      node = *expr_node_array_entry_get(node_array, ii);
      nval = expr_node_value_get(node);
      if ((nval == val) 
          || (!value_is_temp(nval) 
            && !value_is_temp(val) 
            && value_is_same(nval, val))) {
        break;
      }
    }
    if (ii == expr_node_array_entry_ct(node_array)) {
      /* create a new one */
      node = expr_node_alloc(val);
      (void) expr_node_array_entry_append(node_array, &node);
    }
    expr_node_lock(node);
  }
  return node;
}

#define PFILE_EXPR_NODE_DUMP_FLAG_NONE  0x0000
#define PFILE_EXPR_NODE_DUMP_FLAG_FIRST 0x0001
#define PFILE_EXPR_NODE_DUMP_FLAG_LAST  0x0002
static void pfile_expr_node_dump(pfile_t *pf, const expr_node_t node, 
  operator_t op, unsigned indent, unsigned flags)
{
  value_t               val;
  expr_node_op_array_t *children;
  size_t                ct;

  children = expr_node_children_get(node);
  ct       = expr_node_op_array_entry_ct(children);

  if (indent) {
    unsigned ii;

    ii = indent;
    fputc('|', stdout);
    while (ii > 2) {
      fputs((flags && (ii <= 4))
        ? "  +" : "  |", stdout);
      ii -= 2;
    }
    while (ii--) {
      fputc((!ii && ct) ? '-' : '-', stdout);
    }
  }
  printf((OPERATOR_NULL == op) ? "     " : " (%s) ", operator_to_str(op));
  printf("%s{NODE(%u:%u)}", 
    (expr_node_flag_test(node, EXPR_NODE_FLAG_GENERATED)) ? "*" : "",
    expr_node_id_get(node), 
    expr_node_refct_get(node));
  val = expr_node_value_get(node);
  if (value_is_const(val)) {
    const char *fmt;

    fmt = (value_is_signed(val)) ? "%ld" : "%lu";
    printf(fmt, value_const_get(val));
  } else if (value_is_temp(val)) {
    printf("{T:%u}", value_id_get(val));
  } else {
    printf("{%s:%u}", value_name_get(val), value_id_get(val));
  }
  fputc('\n', stdout);
  if (ct) {
    size_t         ii;
    expr_node_op_t cnode;

    for (ii = 0; ii < ct; ii++) {
      unsigned cflags;

      cflags = PFILE_EXPR_NODE_DUMP_FLAG_NONE;
      if (0 == ii) {
        cflags |= PFILE_EXPR_NODE_DUMP_FLAG_FIRST;
      }
      if ((ii + 1) == ct) {
        cflags |= PFILE_EXPR_NODE_DUMP_FLAG_LAST;
      }
      cnode = *expr_node_op_array_entry_get(children, ii);

      pfile_expr_node_dump(pf, expr_node_op_node_get(cnode),
        expr_node_op_op_get(cnode), indent + 2, cflags);
    }
  }
}

static void pfile_expr_node_array_dump(pfile_t *pf, 
  const expr_node_array_t *nodes) 
{
  size_t ii;
  size_t ct;

  ct = expr_node_array_entry_ct(nodes);

  for (ii = 0; ii < ct; ii++) {
    expr_node_t node;

    node = *expr_node_array_entry_get(nodes, ii);
    pfile_expr_node_dump(pf, node, OPERATOR_NULL, 0, 
      PFILE_EXPR_NODE_DUMP_FLAG_NONE);
    fputc('\n', stdout);
  }
}

/*
 * replace the existing expression with an optimized one
 * cmd_prev  : the command immediately preceeding the expression
 * cmd_reset : the command immediately after the expression
 * nodes     : the node array (duh!)
 *
 * this will free everthing between {cmd_prev, cmd_reset} and replace
 * with the results of tree creation.
 * for the moment, the last entry in the node array will be the
 * correct entry to use. In the more general case, it will probably
 * be necessary to expand any node whose value is not a temporary.
 */
static void pfile_expr_generate_cmd(pfile_t *pf,
  cmd_t *cmd_prev, cmd_t cmd_reset, cmd_t cmd,
  operator_t op, value_t dst, value_t val1, value_t val2)
{
  cmd_t tcmd;

  UNUSED(pf);

  tcmd  = cmd_op_alloc(op, dst, val1, val2);
  cmd_link_set(*cmd_prev, tcmd);
  *cmd_prev = tcmd;
  cmd_link_set(tcmd, cmd_reset);
  cmd_line_set(tcmd, cmd_line_get(cmd));
  cmd_source_set(tcmd, cmd_source_get(cmd));
}

static value_t pfile_expr_generate(pfile_t *pf,
  cmd_t *cmd_prev, cmd_t cmd_reset, cmd_t cmd,
  const expr_node_t node, value_t dst);

static value_t pfile_expr_node_value_get(pfile_t *pf,
  cmd_t *cmd_prev, cmd_t cmd_reset, cmd_t cmd,
  expr_node_t node, value_t dst)
{
  if (!expr_node_flag_test(node, EXPR_NODE_FLAG_GENERATED)
    && value_is_temp(expr_node_value_get(node))) {
    value_t tdst;

    tdst = expr_node_value_get(node);
    if (value_variable_get(tdst)
      && (!dst 
        || !value_is_temp(tdst)
        || !variable_def_is_same(value_def_get(dst), value_def_get(tdst)))) {
      dst = tdst;
    }
    dst = pfile_expr_generate(pf, cmd_prev, cmd_reset, cmd, node, dst);
  } else {
    dst = expr_node_value_get(node);
  }
  return dst;
}

/*
 * When done, cmd_prev is changed to the last generated instruction
 * (whose link must be to cmd_reset)
 */ 
static value_t pfile_expr_generate(pfile_t *pf,
  cmd_t *cmd_prev, cmd_t cmd_reset, cmd_t cmd,
  const expr_node_t node, value_t dst)
{
  const expr_node_op_array_t *children;

  children = expr_node_children_get(node);
  if (!dst || !children) {
    dst = expr_node_value_get(node);
    if (!value_variable_get(dst)) {
      dst = VALUE_NONE;
    }
  }
  if (children) {
    expr_node_op_t cnode;
    size_t         ii;
    size_t         ct;
    value_t        val1;

    ct = expr_node_op_array_entry_ct(children);

    cnode = *expr_node_op_array_entry_get(children, 0);
    val1 = pfile_expr_node_value_get(pf, cmd_prev, cmd_reset,
      cmd, expr_node_op_node_get(cnode), dst);

    if (1 == ct) {
      pfile_expr_generate_cmd(pf, cmd_prev, cmd_reset, cmd,
         expr_node_op_op_get(cnode),
         dst,
         val1,
         VALUE_NONE);
    } else {
      value_t val2;

      val2 = VALUE_NONE;
      for (ii = 1; ii < ct; ii++) {

        cnode = *expr_node_op_array_entry_get(children, ii);
        val2 = pfile_expr_node_value_get(pf, cmd_prev, cmd_reset,
                 cmd, expr_node_op_node_get(cnode), val2);
        pfile_expr_generate_cmd(pf, cmd_prev, cmd_reset, cmd,
           expr_node_op_op_get(cnode),
           dst,
           val1,
           val2);
        val1 = dst;
      }
    }
    expr_node_flag_set(node, EXPR_NODE_FLAG_GENERATED);
  }
  return dst;
}

static void pfile_expr_replace(pfile_t *pf,
  cmd_t cmd_prev, cmd_t cmd_reset, const expr_node_array_t *nodes)
{
  size_t ct;
  size_t ii;
  cmd_t  cmd;

  ct  = expr_node_array_entry_ct(nodes);
  cmd = CMD_NONE;

  /* first, free all commands between cmd_prev & cmd_reset as
   * they're no longer needed */
  while (cmd_link_get(cmd_prev) != cmd_reset) {
    cmd_t tmp;

    tmp = cmd_link_get(cmd_prev);
    cmd_link_set(cmd_prev, cmd_link_get(tmp));
    if (!cmd) {
      cmd = tmp;
    } else {
      cmd_free(tmp);
    }
  }
  fflush(stdout);
  /*
   * generate all terminal nodes. terminal nodes have a reference
   * count of 1 (everything else is an internal node and will
   * be generated when the corresponding terminal node is generated)
   */
  for (ii = 0; ii < ct; ii++) {
    expr_node_t node;

    node = *expr_node_array_entry_get(nodes, ii);
    if ((expr_node_refct_get(node) == 1) 
      && !expr_node_flag_test(node, EXPR_NODE_FLAG_GENERATED)) {
      (void) pfile_expr_generate(pf, &cmd_prev, cmd_reset, 
        cmd, node, VALUE_NONE);
    }
  }
  cmd_free(cmd);
}

static void pfile_expr_node_array_reset(pfile_t *pf,
  expr_node_array_t *nodes)
{
  size_t ii;
  size_t ct;

  UNUSED(pf);
  ct = expr_node_array_entry_ct(nodes);

  for (ii = 0; ii < ct; ii++) {
    expr_node_t node;

    node = *expr_node_array_entry_get(nodes, ii);
    expr_node_release(node);
  }
  expr_node_array_entry_remove_all(nodes);
  expr_node_id_reset();
}

/*
 * this does a few different things depending on the operator:
 *    +, - : combine constants
 *           look for identities ( x + y - x --> y )
 *           group variables     ( x + y + x --> x + x + y)
 *                               (allows for x << 1 + y optimization)
 *    *    : combine constants throughout expression
 *    /    : combine consequetive constants (x / 2 / 3 --> x / 6)
 *    %    : none
 *    relationals : none
 *    logicals    : none
 *    &, | : combine constants
 *    ^    : none
 *    shift: combine consequetive constants
 */
#define PFILE_EXPR_NODE_FIXUP_FLAG_NONE                  0x0000U
#define PFILE_EXPR_NODE_FIXUP_FLAG_CONSTANTS_COMBINE     0x0001U
#define PFILE_EXPR_NODE_FIXUP_FLAG_CONSTANTS_COMBINE_CONSECUTIVE 0x0002U
#define PFILE_EXPR_NODE_FIXUP_FLAG_GROUP                 0x0004U
#define PFILE_EXPR_NODE_FIXUP_FLAG_IDENTITIES            0x0008U
static void pfile_expr_node_fixup(pfile_t *pf, expr_node_t node)
{
  expr_node_op_array_t *children;
  size_t                child_ct;

  children = expr_node_children_get(node);
  child_ct = expr_node_op_array_entry_ct(children);

  /* pointless to continue if we haven't at least two children */
  if (child_ct > 1) {
    expr_node_op_t child;
    operator_t     op;
    unsigned       fixup;

    child = *expr_node_op_array_entry_get(children, 0);
    op    = expr_node_op_op_get(child);
    fixup = PFILE_EXPR_NODE_FIXUP_FLAG_NONE;

    switch (op) {
    case OPERATOR_NULL:
    case OPERATOR_MOD:
    case OPERATOR_LT:
    case OPERATOR_LE:
    case OPERATOR_EQ:
    case OPERATOR_NE:
    case OPERATOR_GE:
    case OPERATOR_GT:
    case OPERATOR_ANDL:
    case OPERATOR_ORL:
    case OPERATOR_NOTL:
    case OPERATOR_XORB:
    case OPERATOR_CMPB:
    case OPERATOR_ASSIGN:
    case OPERATOR_POINTER_ASSIGN:
    case OPERATOR_NEG:
    case OPERATOR_INCR:
    case OPERATOR_DECR:
    case OPERATOR_LOGICAL:
    case OPERATOR_REFERENCE:
    case OPERATOR_DOT:
    case OPERATOR_CAST:
    case OPERATOR_SUBSCRIPT:
    case OPERATOR_CT:
      break;
    case OPERATOR_ADD:
    case OPERATOR_SUB: 
      fixup = PFILE_EXPR_NODE_FIXUP_FLAG_GROUP 
         | PFILE_EXPR_NODE_FIXUP_FLAG_CONSTANTS_COMBINE; 
      break;
    case OPERATOR_MUL: 
      fixup = PFILE_EXPR_NODE_FIXUP_FLAG_GROUP
         | PFILE_EXPR_NODE_FIXUP_FLAG_CONSTANTS_COMBINE; 
      break;
    case OPERATOR_DIV: 
      fixup = PFILE_EXPR_NODE_FIXUP_FLAG_CONSTANTS_COMBINE_CONSECUTIVE; 
      break;
    case OPERATOR_ANDB: 
      fixup = PFILE_EXPR_NODE_FIXUP_FLAG_GROUP
         | PFILE_EXPR_NODE_FIXUP_FLAG_CONSTANTS_COMBINE; 
      break;
    case OPERATOR_ORB:  
      fixup = PFILE_EXPR_NODE_FIXUP_FLAG_GROUP
         | PFILE_EXPR_NODE_FIXUP_FLAG_CONSTANTS_COMBINE; 
      break;
    case OPERATOR_SHIFT_LEFT: 
    case OPERATOR_SHIFT_RIGHT:
    case OPERATOR_SHIFT_RIGHT_ARITHMETIC:
      fixup = PFILE_EXPR_NODE_FIXUP_FLAG_CONSTANTS_COMBINE_CONSECUTIVE; 
      break;
    }
    if (fixup & (PFILE_EXPR_NODE_FIXUP_FLAG_CONSTANTS_COMBINE
        | PFILE_EXPR_NODE_FIXUP_FLAG_CONSTANTS_COMBINE_CONSECUTIVE)) {
      size_t ii;

      for (ii = 0; ii < child_ct - 1; ) {
        expr_node_op_t c1;
        expr_node_t    c1n;
        value_t        c1nv;

        c1    = *expr_node_op_array_entry_get(children, ii);
        c1n   = expr_node_op_node_get(c1);
        c1nv  = expr_node_value_get(c1n);
        if (value_is_const(c1nv)) {
          size_t           jj;
          variable_const_t accum;
          operator_t       c1_op;

          accum = value_const_get(expr_node_value_get(c1n));
          c1_op = expr_node_op_op_get(c1);

          for (jj = ii + 1; jj < child_ct; ) {
            expr_node_op_t c2;
            expr_node_t    c2n;
            value_t        c2nv;

            c2 = *expr_node_op_array_entry_get(children, jj);
            c2n = expr_node_op_node_get(c2);
            c2nv = expr_node_value_get(c2n);
            if (value_is_const(c2nv)) {
              variable_const_t c2v;
              operator_t       c2_op;

              c2v   = value_const_get(c2nv);
              c2_op = expr_node_op_op_get(c2);

              /* combine c1 & c2
               * possibilites (based on op):
               *   +/-   ( - c1 - c2 --> - ( c1 + c2 )
               *         ( - c1 + c2 -->   ( c2 - c1 )
               *         ( + c1 - c2 -->   ( c1 - c2 )
               *         ( + c1 + c2 -->   ( c1 + c2 )
               *   *     ( * constants   )
               *   /     ( * constants   )
               *   &     ( & constants   )
               *   |     ( | constants   )
               *   shift ( add constants )
               */
              /* how to combine the constants... */
              if (OPERATOR_SUB == c1_op) {
                if (OPERATOR_SUB == c2_op) {
                  accum += c2v;
                } else {
                  accum = c2v - accum;
                  c1_op = OPERATOR_ADD;
                }
              } else if (OPERATOR_ADD == c1_op) {
                if (OPERATOR_SUB == c2_op) {
                  accum -= c2v;
                } else {
                  accum += c2v;
                }
              } else if (OPERATOR_MUL == c2_op) {
                accum *= c2v;
              } else if (OPERATOR_DIV == c2_op) {
                accum *= c2v;
              } else if (OPERATOR_ANDB == c2_op) {
                accum &= c2v;
              } else if (OPERATOR_ORB == c2_op) {
                accum |= c2v;
              } else if ((OPERATOR_SHIFT_LEFT == c2_op)
                || (OPERATOR_SHIFT_RIGHT == c2_op)
                || (OPERATOR_SHIFT_RIGHT_ARITHMETIC == c2_op)) {
                accum += c2v;
              }
              expr_node_op_array_entry_remove(children, jj);
              child_ct--;
              expr_node_op_free(c2);
            } else if (fixup
              & PFILE_EXPR_NODE_FIXUP_FLAG_CONSTANTS_COMBINE_CONSECUTIVE) {
              break; /* nothing left to do here */
            } else {
              jj++;
            }
          }
          expr_node_op_op_set(c1, c1_op);
          if (accum != value_const_get(c1nv)) {
            value_t tmp;
            expr_node_t anode;

            tmp = pfile_constant_get(pf, accum, value_def_get(c1nv));
            anode = expr_node_alloc(tmp);
            expr_node_op_node_set(c1, anode);
            expr_node_release(anode);
            value_release(tmp);
          }
          ii = jj;
        } else {
          ii++;
        }
      }
    }
    if (fixup & PFILE_EXPR_NODE_FIXUP_FLAG_GROUP) {
    }
    if (fixup & PFILE_EXPR_NODE_FIXUP_FLAG_IDENTITIES) {
    }
  }
}

/*
 * operators are compatible if one is null, both are equal,
 * or both are either add/sub 
 */
static void pfile_expr_node_child_append(pfile_t *pf,
  expr_node_t node, expr_node_t child, operator_t op)
{
  expr_node_op_array_t *children;
  boolean_t             ops_similar;

  UNUSED(pf);

  children    = expr_node_children_get(child);
  ops_similar = BOOLEAN_FALSE;
  if (children) {
    operator_t cop;

    cop = expr_node_op_op_get(*expr_node_op_array_entry_get(children, 0));
    ops_similar = (op == cop)
      || (((op == OPERATOR_ADD) | (op == OPERATOR_SUB))
        && ((cop == OPERATOR_ADD) | (cop == OPERATOR_SUB)));
  }
  if (ops_similar 
    && (variable_def_is_same(value_def_get(expr_node_value_get(node)),
      value_def_get(expr_node_value_get(child))))) {
    /* this can be flattened */
    size_t ct;
    size_t ii;

    expr_node_noderef_add(node, child);
    ct = expr_node_op_array_entry_ct(children);
    for (ii = 0; ii < ct; ii++) {
      expr_node_op_t cnode;

      cnode = *expr_node_op_array_entry_get(children, ii);
      expr_node_child_append(node, expr_node_op_node_get(cnode),
        (0 == ii) ? op : expr_node_op_op_get(cnode));
    }
  } else {
    expr_node_child_append(node, child, op);
  }
}

static void pfile_expr_simplify(pfile_t *pf)
{
  cmd_t              cmd;
  cmd_t              cmd_prev;
  expr_node_array_t *nodes;

  nodes = expr_node_array_alloc(16);
  for (cmd_prev = CMD_NONE, cmd = pf->cmd_head; 
       cmd; 
       cmd_prev = cmd, cmd = cmd_link_get(cmd)) {
    if (CMD_TYPE_OPERATOR == cmd_type_get(cmd)) {
      printf("%s:%u\n", 
        pfile_source_name_get(cmd_source_get(cmd)),
        cmd_line_get(cmd));
      /*
       * note:
       * Currently the sub-expression elimination is limited to a
       * single expression. This should be trivial to generalize
       * in the global case as follows:
       *       + flush nodes whenever a cmd with a label is found
       *         (since we don't really know any state at that point)
       *       * flush nodes at any call (for fear a variable changed
       *         out from under us, might be a bit excessive)
       *       * for each cmd, look at cmd_kill_get, remove any nodes
       *         that are dependent upon any killed variable
       */
      do {
        expr_node_t node_left;
        expr_node_t node_right;
        expr_node_t node;
        expr_node_t tnode;
        operator_t  op;

        op = cmd_optype_get(cmd);

        node_left  = pfile_expr_node_from_value(pf, nodes, 
                       cmd_opval1_get(cmd));
        tnode = pfile_expr_node_find(pf, nodes, node_left);
        if (tnode) {
          expr_node_lock(tnode);
          expr_node_release(node_left);
          node_left = tnode;
        }

        node_right = pfile_expr_node_from_value(pf, nodes, 
                       cmd_opval2_get(cmd));
        tnode = pfile_expr_node_find(pf, nodes, node_right);
        if (tnode) {
          expr_node_lock(tnode);
          expr_node_release(node_right);
          node_right = tnode;
        }

        node       = expr_node_alloc(cmd_opdst_get(cmd));
        (void) expr_node_array_entry_append(nodes, &node);
        /*
         * operator probably needs to be set if it's unary
         */
        pfile_expr_node_child_append(pf, node, node_left, 
          (OPERATOR_SUB == op) ? OPERATOR_ADD : op);
        if (node_right) {
          pfile_expr_node_child_append(pf, node, node_right, op);
          pfile_expr_node_fixup(pf, node);
        }
        expr_node_release(node_left);
        expr_node_release(node_right);
        cmd = cmd_link_get(cmd);
      } while (CMD_TYPE_OPERATOR == cmd_type_get(cmd));
      /* 
       * at this point, cmd is the first command not used
       * in the expression
       */
      pfile_expr_replace(pf, cmd_prev, cmd, nodes);
      pfile_expr_node_array_dump(pf, nodes);
      pfile_expr_node_array_reset(pf, nodes);
      printf("-----\n");
      /*
       * we can safely continue *past* cmd as we know cmd
       * is not of type operator!
       */
    }
  }
  expr_node_array_free(nodes);
}

/* look for occurances of:
 *   _tmp = x
 *   y    = _tmp
 * and reduce to:
 *   y = x
 */

/* this attempts to eliminate unnecessary temporaries
   for example:
       _t0 = x & C0
       _t2 = y & C1
       _t5 = _t0 << 7
       y   = _t2 | _t5
   first, since y & _t2 are the same size and y is overwritten
   without being used again, _t2 can be eliminated leaving:
       _t0 = x & C0
       _y  = y & C1
       _t5 = _t0 << 7
       y   = y | _t5
   but, this can be further reduced! _t0 isn't used again after
   line 3 and is the same size as _t5, so this becomes:
       _t0 = x & C0
       _y  = y & C1
       _t0 = _t0 << 7
       y   = y | _t0
*/

static void pfile_temp_reduction(pfile_t *pf)
{
  cmd_t    cmd;
  unsigned ct = 0;

  for (cmd = pf->cmd_head; cmd; cmd = cmd_link_get(cmd)) {
    if (value_is_temp(cmd_opdst_get(cmd))) {
      /* we've _tx = blah */
      cmd_t     cptr;
      value_t   dst;

      dst  = cmd_opdst_get(cmd);

      cptr = cmd_link_get(cmd);
      if ((OPERATOR_ASSIGN == cmd_optype_get(cptr))
        && value_is_same(dst, cmd_opval1_get(cptr))
        /* don't fold through a float<->int conversion assign: deleting
         * it re-targets the producer into the differently-typed
         * destination and the raw bits flow unconverted (sdword(f * c)
         * stored f's bit pattern). value_is_same proves the temp
         * identity, not def compatibility. */
        && (value_is_float(dst) == value_is_float(cmd_opdst_get(cptr)))
        /* don't fold through a pointer dereference assign: `p = expr' stores
         * THROUGH the pointer (pic_op's dereference branch); deleting it
         * re-targets the producer into the pointer variable itself and the
         * expression value clobbers the address (classic cores). */
        && !value_is_pointer(cmd_opdst_get(cptr))
        /* the following is needed for `return expr' because the return
         * variable isn't allocated here; it's allocated by the PIC lib
         */
        && value_variable_get(cmd_opdst_get(cptr))) {
        /* this is:
             _t = ???
             v  = _t
         */
        cmd_opdst_set(cmd, cmd_opdst_get(cptr));
        cmd_link_set(cmd, cmd_link_get(cptr));
        cmd_free(cptr);
        ct++;
      } else if (pfile_flag_test(pf, PFILE_FLAG_OPT_TEMP_REDUCE)) {
        cmd_t cmd_last; /* last statement that accesses dst */

        cmd_last = CMD_NONE; /* there might not be any! */
        while (cptr && (CMD_TYPE_STATEMENT_END != cmd_type_get(cptr))) {
          flag_t val_access;

          val_access = cmd_value_accessed_get(cptr, dst);
          if (val_access & CMD_VARIABLE_ACCESS_FLAG_READ) {
            cmd_last = cptr;
          }
          cptr = cmd_link_get(cptr);
        }
        if (cmd_last != CMD_NONE) {
          /* look for an assignment to temp where the temp definition
           * matches dst, then replace all such assignments with dst
           */
          value_map_pair_t map_data;
          value_map_t      map;

          map.alloc    = 0;
          map.used     = 0;
          map.map      = &map_data;
          
          for (cptr = cmd_last;
               cptr && (CMD_TYPE_STATEMENT_END != cmd_type_get(cptr));
               cptr = cmd_link_get(cptr)) {
            value_t cdst;

            cdst = cmd_opdst_get(cptr);
            if (!(cmd_value_accessed_get(cptr, cdst) 
                & CMD_VARIABLE_ACCESS_FLAG_READ)
                && value_is_temp(cdst) 
                && variable_def_is_same(
                  value_def_get(cdst), value_def_get(dst))) {
              map_data.old = cdst;
              map_data.new = dst;
              map.used = 1;
              break;
            }
          }
          if (map.used) {
            while (cptr && (CMD_TYPE_STATEMENT_END != cmd_type_get(cptr))) {
              cmd_value_remap(cptr, &map);
              cptr = cmd_link_get(cptr);
            }
          }
        }
      }
    }
  }
  pfile_log(pf, PFILE_LOG_DEBUG, "Removed %u temporaries", ct);
}

static void pfile_callstack_dump_proc(pfile_t *pf, pfile_proc_t *proc,
  unsigned depth)
{
  const char *prname;
  size_t      call_ct;
  size_t      ii;

  prname = pfile_proc_tag_get(proc);
  pfile_write(pf, pfile_write_lst, "; %*s%s (depth=%u)\n",
    (int) (2 * depth),
    pfile_proc_flag_test(proc, PFILE_PROC_FLAG_VISITED) ? "*" : "",
    prname ? prname : "{root}",
    depth);
  if (!pfile_proc_flag_test(proc, PFILE_PROC_FLAG_VISITED)) {
    pfile_proc_flag_set(proc, PFILE_PROC_FLAG_VISITED);
    call_ct = pfile_proc_calls_ct_get(proc);
    for (ii = 0; ii < call_ct; ii++) {
      pfile_callstack_dump_proc(pf, pfile_proc_calls_get(proc, ii), depth + 1);
    }
    pfile_proc_flag_clr(proc, PFILE_PROC_FLAG_VISITED);
  }
}

static void pfile_callstack_dump(pfile_t *pf)
{
  pfile_proc_t *proc;
  /* first clear the visited flag from all procedures */

  pfile_write(pf, pfile_write_lst, "; --- call stack ---\n");
  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    pfile_proc_flag_clr(proc, PFILE_PROC_FLAG_VISITED);
  }
  pfile_callstack_dump_proc(pf, pfile_proc_root_get(pf), 0);
}

/*
 * given an assignment, (x = y), return TRUE if the data
 * at x(ofs...ofs+len-1) are the same as the constant y,
 * or FALSE if not (or if y is non constant)
 * entry:
 *    val   : contains the value being tested
 *    dmask : a bit mask to determine if a particular byte in
 *            val has been set
 *    data  : an array of bytes set in val
 *    src   : the source to be tested
 */
static boolean_t var_const_data_assign(value_t val,
  variable_sz_t data_sz, uchar *data_mask, uchar *data, value_t src)
{
  boolean_t rc;

  rc = value_is_const(src);
  if (rc) {
    variable_const_t n;
    variable_const_t v_ofs;
    variable_const_t v_sz;

    n     = value_const_get(src); /* a good start */
    v_ofs = value_const_get(value_baseofs_get(val));
    v_sz  = value_byte_sz_get(val);
    for ( ;
         v_sz && rc;
         v_sz--, v_ofs++) {
      uchar n_lsb;

      n_lsb = (uchar) (n & 0xff);
      n >>= 8;
      if (v_ofs < data_sz) {
        if (!(data_mask[v_ofs/8] & (1 << (v_ofs & 0x07)))) {
          /* first time being set */
          data[v_ofs] = n_lsb;
          data_mask[v_ofs/8] |= (1 << (v_ofs & 0x07));
        } else {
          rc = (data[v_ofs] == n_lsb);
        }
      }
    }
  }
  return rc;
}

/* return a new, constant value if val has become const,
 * otherwise return VALUE_NONE */
/* does this command reference var in any operand position? used to veto
 * const promotion when the variable is referenced before the candidate
 * assign (reads of the not-yet-assigned variable would silently fold to
 * the constant) */
static boolean_t
pfile_cmd_references_var(cmd_t cmd, variable_t var)
{
  size_t              ii;
  const value_t      *proc_params;
  size_t              proc_param_ct;

  if ((var == value_variable_get(cmd_opdst_get(cmd)))
      || (var == value_variable_get(cmd_opval1_get(cmd)))
      || (var == value_variable_get(cmd_opval2_get(cmd)))) {
    return BOOLEAN_TRUE;
  }
  proc_param_ct = cmd_brproc_param_ct_get(cmd);
  proc_params   = cmd_brproc_params_get(cmd);
  for (ii = 0; ii < proc_param_ct; ii++) {
    if (var == value_variable_get(proc_params[ii])) {
      return BOOLEAN_TRUE;
    }
  }
  if (CMD_TYPE_ASM == cmd_type_get(cmd)) {
    if ((var == value_variable_get(cmd_asm_val_get(cmd)))
        || (var == value_variable_get(cmd_asm_n_get(cmd)))) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

boolean_t pfile_opt_single_constant_assign_val(pfile_t *pf, cmd_t cmd,
  value_t val, value_t val1, unsigned pass)
{
  variable_t var;
  boolean_t  is_const;

  UNUSED(pass);

  is_const = BOOLEAN_FALSE;
  var = value_variable_get(val);
  /* no need to proceed if this has already been tested */
  if (var 
      && !variable_flag_test(var, VARIABLE_FLAG_CONST_TESTED)
      && !variable_is_const(var)) {
    variable_sz_t sz;
    boolean_t     referenced_before;
    cmd_t         cmd_scan;

    variable_flag_set(var, VARIABLE_FLAG_CONST_TESTED);
    /* nothing to do if the value is volatile or being assigned
       a non-constant */
    sz = (variable_is_array(var))
      ? variable_def_sz_get(
          variable_def_member_def_get(
            variable_def_member_get(
              variable_def_get(var))))
      : variable_sz_get(var);
    /* any reference to the variable before this assign reads storage
       that has not been assigned the constant yet; folding would
       silently change what those reads see */
    referenced_before = BOOLEAN_FALSE;
    for (cmd_scan = pf->cmd_head;
         (cmd_scan) && (cmd_scan != cmd);
         cmd_scan = cmd_link_get(cmd_scan)) {
      if (pfile_cmd_references_var(cmd_scan, var)) {
        referenced_before = BOOLEAN_TRUE;
        cmd_scan = CMD_NONE;
      }
    }
    /* an overlay host must not fold: writes through the overlay
       reference the overlay's variable, never the host */
    if (!variable_dflag_test(var, VARIABLE_DEF_FLAG_VOLATILE)
      && !referenced_before
      && !value_dflag_test(val, VARIABLE_DEF_FLAG_IN | VARIABLE_DEF_FLAG_OUT
          | VARIABLE_DEF_FLAG_BYREF)
      && !value_is_pointer(val)
      && !value_is_array(val)
      && !variable_master_get(var)
      && !variable_flag_test(var, VARIABLE_FLAG_OVERLAY_HOST)
      && !value_baseofs_get(val)
      && (!variable_is_array(var) || (1 == sz))
      && value_is_const(val1)) {
      uchar        *data_mask;
      uchar        *data;
      cmd_t         cmd_ptr;

      /*printf("%s --> %lu\n", value_name_get(val), value_const_get(val1));*/
      sz = variable_sz_get(var);
      if (variable_dflag_test(var, VARIABLE_DEF_FLAG_BIT)) {
        sz = (sz + 7) / 8; /* convert bit size to byte size */
      }

      data  = MALLOC(sz + (sz + 7) / 8);
      if (!data) {
        is_const = BOOLEAN_FALSE;
      } else {
        memset(data, 0, sz + (sz + 7) / 8);
        data_mask = data + sz;

        is_const = BOOLEAN_TRUE;
        /* let's look to all other uses of this variable. if it's
           not assigned again, or it's assigned the same constant,
           then change it to a constant, otherwise ignore it. */
        for (cmd_ptr = cmd;
             is_const && cmd_ptr;
             cmd_ptr = cmd_link_get(cmd_ptr)) {
          variable_t var2;

          val  = cmd_opdst_get(cmd_ptr);
          var2 = value_variable_get(val);
          if (var == var2) {
            if (OPERATOR_ASSIGN != cmd_optype_get(cmd_ptr)) {
              /* it's not simple assignment, therefore give it up */
              is_const = BOOLEAN_FALSE;
            } else {
              is_const = var_const_data_assign(val,
                sz, data_mask, data, cmd_opval1_get(cmd_ptr));
            }
          } else if (cmd_brproc_param_ct_get(cmd_ptr)) {
            /* if var is used as an OUT parameter to a function call,
               it must be assumed to be non const; if var is used as
               an IN parameter it's an implied assignment */
            const pfile_proc_t *proc;
            size_t              proc_param_ct;
            const value_t      *proc_params;
            size_t              ii;

            proc          = value_proc_get(cmd_brproc_get(cmd_ptr));
            proc_param_ct = cmd_brproc_param_ct_get(cmd_ptr);
            proc_params   = cmd_brproc_params_get(cmd_ptr);

            if (!proc) {
              /* indirect (pointer) call: the formal directions cannot
                 be known, so any appearance of var in the actuals must
                 veto (an OUT write would be missed) */
              for (ii = 0; is_const && (ii < proc_param_ct); ii++) {
                if (value_variable_get(proc_params[ii]) == var) {
                  is_const = BOOLEAN_FALSE;
                }
              }
            }
            for (ii = 0; is_const && (ii < proc_param_ct); ii++) {
              value_t pparam;

              pparam = pfile_proc_param_get(proc, ii);
              if ((value_variable_get(proc_params[ii]) == var) 
                && value_dflag_test(pparam, VARIABLE_DEF_FLAG_OUT)) {
                is_const = var_const_data_assign(proc_params[ii],
                    sz, data_mask, data, pparam);
              } else if ((value_variable_get(pparam) == var)
                && value_dflag_test(pparam, VARIABLE_DEF_FLAG_IN)) {
                is_const = var_const_data_assign(pparam,
                    sz, data_mask, data, proc_params[ii]);
              }
            }
          } else if (CMD_TYPE_ASM == cmd_type_get(cmd_ptr)) {
            /* if the variable is used in an inline assembly construct
             * it cannot be const */
            is_const = (var != value_variable_get(cmd_asm_val_get(cmd_ptr)))
              && (var != value_variable_get(cmd_asm_n_get(cmd_ptr)));
          }
        }
        if (!is_const) {
          FREE(data); /* no more use for this */
        } else {
          /* this is really a const. first change the variable to
             const and set the new data pointer */
          variable_def_t def;

          def = variable_def_get(var);
          def = variable_def_flags_change(def,
            variable_def_flags_get_all(def) | VARIABLE_DEF_FLAG_CONST);

          variable_def_set(var, def);
          variable_data_set(var, data);
        }
      }
    }
  }
  return is_const;
}

/* determine if a temporary value is const. formerly this was trivial
 * as a temporary was guarenteed to only be assigned once. With inline
 * function parameter substitution, this is no longer the case.
 *   temporary values have no variable attached, so the normal method
 * (above) cannot be used. instead, a far more involved method is
 * required.
 *   since there is no variable attached, we can simply compare the
 * values directly which simplifies things  
 */
static value_t pfile_opt_temp_is_const(pfile_t *pf, cmd_t cmd, value_t val)
{
  boolean_t        is_const;
  variable_const_t n;

  is_const = BOOLEAN_TRUE;
  n        = 0;
  if (value_flag_test(val, VALUE_FLAG_CONST_TESTED)) {
    is_const = BOOLEAN_FALSE;
  } else {
    boolean_t is_assigned; /* TRUE if n has been set */

    is_assigned = BOOLEAN_FALSE;
    value_flag_set(val, VALUE_FLAG_CONST_TESTED);
    while (cmd && is_const && (CMD_TYPE_PROC_LEAVE != cmd_type_get(cmd))) {
      if (CMD_TYPE_OPERATOR == cmd_type_get(cmd)) {
        /* is val assigned a non-const *or* different consts */
        if (val == cmd_opdst_get(cmd)) {
          if ((OPERATOR_ASSIGN == cmd_optype_get(cmd))
            && value_is_const(cmd_opval1_get(cmd))) {
            variable_const_t n1;

            n1 = value_const_get(cmd_opval1_get(cmd));
            is_const = !is_assigned || (n == n1);
            is_assigned = BOOLEAN_TRUE;
            n = n1;
          } else {
            is_const = BOOLEAN_FALSE;
          }
        }
      } else if (CMD_TYPE_BRANCH == cmd_type_get(cmd)) {
        /* check that val isn't used as an OUT parameter */
        pfile_proc_t *proc;
        
        proc = value_proc_get(cmd_brproc_get(cmd));
        if (proc) {
          size_t   ii;
          value_t *params;

          params = cmd_brproc_params_get(cmd);
          for (ii = 0; is_const && (ii < pfile_proc_param_ct_get(proc)); ii++) {
            is_const = (params[ii] != val)
              || !value_dflag_test(pfile_proc_param_get(proc, ii),
                  VARIABLE_DEF_FLAG_OUT);
          }
        }
      } else if (CMD_TYPE_ASM == cmd_type_get(cmd)) {
        /* if val exists in an asm, it *cannot* be const */
        is_const = (cmd_asm_n_get(cmd) != val) 
            && (cmd_asm_val_get(cmd) != val);

      }
      cmd = cmd_link_get(cmd);
    }
  }
  return (is_const)
    ? pfile_constant_get(pf, n, value_def_get(val))
    : VALUE_NONE;
}

static void pfile_opt_temp_replace(pfile_t *pf, cmd_t cmd_pv, cmd_t cmd,
  value_t val, value_t val_const)
{
  value_map_pair_t map_pair;
  value_map_t      map;

  UNUSED(pf);

  map_pair.old = val;
  map_pair.new = val_const;
  map.alloc    = 0;
  map.used     = 1;
  map.map      = &map_pair;
  while (cmd) {
    cmd_t cmd_next;

    cmd_next = cmd_link_get(cmd);
    if (val == cmd_opdst_get(cmd)) {
      /* delete this */
      cmd_link_set(cmd_pv, cmd_next);
      cmd_free(cmd);
      cmd = CMD_NONE;
    } else {
      cmd_value_remap(cmd, &map);
    }
    /* and...finish up */
    if (cmd) {
      cmd_pv = cmd;
    }
    cmd = cmd_next;
  }
}

boolean_t pfile_opt_single_constant_assign(pfile_t *pf, unsigned pass)
{
  cmd_t     cmd;
  cmd_t     cmd_next;
  cmd_t     cmd_pv;
  unsigned  rem_ct;
  boolean_t any_changed;

  any_changed = BOOLEAN_FALSE;

  /* first, clear the VARIABLE_FLAG_CONST_TESTED flags...
   * also clear the VALUE_FLAG_CONST_TESTED which is used
   * for temporaries */
  for (cmd = pf->cmd_head; cmd; cmd = cmd_link_get(cmd)) {
    pfile_proc_t *proc;

    variable_flag_clr(value_variable_get(cmd_opdst_get(cmd)),
          VARIABLE_FLAG_CONST_TESTED);
    value_flag_clr(cmd_opdst_get(cmd), VALUE_FLAG_CONST_TESTED);
    proc = value_proc_get(cmd_brproc_get(cmd));
    if (proc) {
      size_t ii;

      for (ii = 0; ii < pfile_proc_param_ct_get(proc); ii++) {
        variable_flag_clr(value_variable_get(
              pfile_proc_param_get(proc, ii)), VARIABLE_FLAG_CONST_TESTED);
        value_flag_clr(pfile_proc_param_get(proc, ii), 
          VALUE_FLAG_CONST_TESTED);
      }
    }
  }

  for (cmd_pv = CMD_NONE, cmd = pf->cmd_head, rem_ct = 0;
       cmd;
       cmd = cmd_next) {
    cmd_next = cmd_link_get(cmd);

    if (OPERATOR_ASSIGN == cmd_optype_get(cmd)) {
      value_t val;

      val = cmd_opdst_get(cmd);
      if (value_is_temp(val)) {
        value_t val_const;

        val_const = pfile_opt_temp_is_const(pf, cmd, val);
        if (val_const) {
          /* replace all occurances of val with val_const and remove
           * all occurances of assigning to _temp
           * nb: we can safely ignore proc parameters
           *     (since a temp used as an OUT parameter clearly isn't
           *     going to be const), and asm values (same reason)
           */
          {
            char cbuf[50];

            variable_const_str_get(value_const_get(val_const),
              value_is_signed(val_const), cbuf, sizeof(cbuf));
            pfile_log(pf, PFILE_LOG_DEBUG, "_temp is const!: %s", cbuf);
          }
          pfile_opt_temp_replace(pf, cmd_pv, cmd, val, val_const); 
          value_release(val_const);
          any_changed = BOOLEAN_TRUE;
          cmd_next = cmd_link_get(cmd_pv);
          cmd = CMD_NONE;
        }
      } else if (pfile_opt_single_constant_assign_val(pf, cmd, val,
            cmd_opval1_get(cmd), pass)) {
        cmd_t      cmd_pv2;
        cmd_t      cmd_next2;
        cmd_t      cmd_ptr;
        variable_t var;
        /* second, look for all assignments to this variable
           and remove them */

        any_changed = BOOLEAN_TRUE;
        var = value_variable_get(val);
#if 1
        {
          char cbuf[50];

          variable_const_str_get(value_const_get(cmd_opval1_get(cmd)),
            value_is_signed(cmd_opval1_get(cmd)), cbuf, sizeof(cbuf));
          pfile_log(pf, PFILE_LOG_DEBUG, "variable is const!: %s%u (%s)",
              variable_name_get(var), variable_tag_n_get(var), cbuf);
        }
#endif
        for (cmd_pv2 = cmd_pv, cmd_ptr = cmd;
             cmd_ptr;
             cmd_ptr = cmd_next2) {
          cmd_next2 = cmd_link_get(cmd_ptr);
          if (var == value_variable_get(cmd_opdst_get(cmd_ptr))) {
            cmd_link_set(cmd_pv2, cmd_next2);
            if (cmd_ptr == cmd_next) {
              cmd_next = cmd_next2;
            }
            cmd_free(cmd_ptr);
            if (cmd_ptr == cmd) {
              cmd = CMD_NONE;
            }
            rem_ct++;
          } else {
            cmd_pv2 = cmd_ptr;
          }
        }
      }
    } else if (cmd_brproc_get(cmd) && cmd_brproc_param_ct_get(cmd)) {
      /* scan for any IN parameters assigned to constants */
      pfile_proc_t *proc;
      value_t      *proc_params;
      size_t        ii;

      proc        = value_proc_get(cmd_brproc_get(cmd));
      proc_params = cmd_brproc_params_get(cmd);
      for (ii = 0; ii < pfile_proc_param_ct_get(proc); ii++) {
        value_t val;

        val = pfile_proc_param_get(proc, ii);
        /* Do not turn formals into constants from call arguments here. Open-array
         * formals can be written through by legacy libraries even when declared
         * with `in`, and marking the formal const turns those writes into lookup
         * table assignments. Local single-assignment const detection still runs
         * through the normal OPERATOR_ASSIGN path above. */
        if (value_dflag_test(val, VARIABLE_DEF_FLAG_OUT)) {
          if (pfile_opt_single_constant_assign_val(pf, cmd, proc_params[ii], 
                val, pass)) {
            any_changed = BOOLEAN_TRUE;
          }
        }
      }
    }

    if (CMD_NONE != cmd) {
      cmd_pv = cmd;
    }
  }
  return any_changed;
}

/* this does several things (despite its name, which I need to change):
 *   look for constant arrays with non-constant indices and mark as LOOKUP
 *   look for constant arrays assigned to pointers & mark as LOOKUP
 *   look for anything assigned to pointers and set the appropriate PTR_FLAG
 */
static boolean_t pfile_ptr_flag_set(variable_t dst, flag_t flag)
{
  boolean_t rc;

  rc = BOOLEAN_FALSE;
  /* a value-only pointer (e.g. a function's pointer return slot) has no
   * backing variable; "setting" a flag on NULL is a no-op and must NOT
   * count as a change, or pfile_lookup_mark's fixpoint never terminates */
  if (dst && !variable_flag_test(dst, flag)) {
    rc = BOOLEAN_TRUE;
    variable_flag_set(dst, flag);
  }
  return rc;
}

/* `const byte a[N]` may use an ARRAY def without CONST on the wrapper while the
 * element type is const; treat like variable_is_const for lookup / pointer `is`.
 */
static boolean_t pfile_variable_is_constish_array(variable_t var)
{
  variable_def_t        def;
  variable_def_member_t m;
  variable_def_t        elem;

  if (!var) {
    return BOOLEAN_FALSE;
  }
  def = variable_def_get(var);
  if (!def || VARIABLE_DEF_TYPE_ARRAY != variable_def_type_get(def)) {
    return BOOLEAN_FALSE;
  }
  m = variable_def_member_get(def);
  if (!m || variable_def_member_link_get(m)) {
    return BOOLEAN_FALSE;
  }
  elem = variable_def_member_def_get(m);
  return elem && variable_def_flag_test(elem, VARIABLE_DEF_FLAG_CONST);
}

/* `p is <var>`: the target's address escapes into the pointer slot, and
 * stores through the pointer are invisible to the use/assign counters.
 * Without this, a never-directly-assigned target fails the
 * assigned-and-used test in pfile_block_variable_fixup, its def is
 * rewritten CONST, pfile_lookup_mark_val then marks the pointer
 * PTR_LOOKUP (ROM table), and every store through the pointer is
 * refused ("Attempt to assign to a lookup table"). Counting the bind
 * as an assignment keeps the target allocated in RAM (the C
 * address-taken rule). Declared-const and constish-array targets keep
 * their ROM semantics -- those pointers are read-only by design. */
void pfile_pointer_bind_target_note(variable_t var)
{
  if (var
      && !variable_is_const(var)
      && !pfile_variable_is_constish_array(var)
      && !variable_is_pointer(var)) {
    variable_assign_ct_bump(var, CTR_BUMP_INCR);
  }
}

static boolean_t pfile_lookup_mark_val(value_t val, value_t dst)
{
  variable_t var;
  variable_t dvar;
  boolean_t  rc;

  var  = value_variable_get(val);
  dvar = value_variable_get(dst);
  rc   = BOOLEAN_FALSE;
  if (variable_is_const(var) || pfile_variable_is_constish_array(var)) {
    if (value_is_pointer(dst)) {
      variable_flag_set(var, VARIABLE_FLAG_LOOKUP);
      rc = pfile_ptr_flag_set(dvar, VARIABLE_FLAG_PTR_LOOKUP);
    } else {
      value_t baseofs;

      if (!variable_data_get(value_variable_get(val))) {
        value_baseofs_set(val, VALUE_NONE);
      }
      baseofs = value_baseofs_get(val);
      if (baseofs && !value_is_const(baseofs)) {
        variable_flag_set(var, VARIABLE_FLAG_LOOKUP);
      }
    }
  } else if (variable_is_pointer(var) && variable_is_pointer(dvar)) {
    /* assign pointer to pointer -- make sure all src pointer flags
     * are also present in dst */
    flag_t test_flags[] = {
      VARIABLE_FLAG_PTR_PTR,
      VARIABLE_FLAG_PTR_LOOKUP,
      VARIABLE_FLAG_PTR_EEPROM,
      VARIABLE_FLAG_PTR_FLASH
    };
    size_t ii;

    for (ii = 0; ii < COUNT(test_flags); ii++) {
      if (variable_flag_test(var, test_flags[ii])) {
        rc = pfile_ptr_flag_set(dvar, test_flags[ii]) || rc;
      }
    }
  } else if (value_is_pointer(dst)) {
    rc = pfile_ptr_flag_set(dvar, VARIABLE_FLAG_PTR_PTR);
  }
  /* Pointer-to-const-array (`var pointer const byte p[N]` … `is buf`): outer
   * pointee ARRAY may omit CONST; still ROM/lookup like `const byte buf[N]`. */
  if (value_is_pointer(dst) && var
      && VARIABLE_DEF_TYPE_ARRAY == variable_def_type_get(variable_def_get(var))) {
    variable_def_t        pdef;
    variable_def_member_t pm;
    variable_def_t      pto;
    variable_def_member_t am;
    variable_def_t      elem;

    pdef = value_def_get(dst);
    pm = pdef ? variable_def_member_get(pdef) : 0;
    pto = pm ? variable_def_member_def_get(pm) : VARIABLE_DEF_NONE;
    if (pto && VARIABLE_DEF_TYPE_ARRAY == variable_def_type_get(pto)) {
      am = variable_def_member_get(pto);
      elem = am ? variable_def_member_def_get(am) : VARIABLE_DEF_NONE;
      if (elem && variable_def_flag_test(elem, VARIABLE_DEF_FLAG_CONST)) {
        variable_flag_set(var, VARIABLE_FLAG_LOOKUP);
        rc = pfile_ptr_flag_set(dvar, VARIABLE_FLAG_PTR_LOOKUP) || rc;
      }
    }
  }
  return rc;
}

static void pfile_lookup_mark(pfile_t *pf)
{
  cmd_t     cmd;
  boolean_t rc;

  /* this must be repeated each time a dst flag propogate
   * a pointer being assigned to another pointer.
   */
  do {
    rc = BOOLEAN_FALSE;
    for (cmd = pf->cmd_head; cmd; cmd = cmd_link_get(cmd)) {
      if (!cmd_is_reachable(cmd)) {
        continue;
      }
      if (CMD_TYPE_OPERATOR == cmd_type_get(cmd)) {
        value_t dst;

        dst = cmd_opdst_get(cmd);
        rc = pfile_lookup_mark_val(cmd_opval1_get(cmd), dst) || rc;
        rc = pfile_lookup_mark_val(cmd_opval2_get(cmd), dst) || rc;
      } else if (CMD_TYPE_ASM == cmd_type_get(cmd)) {
        rc = pfile_lookup_mark_val(cmd_asm_val_get(cmd), VALUE_NONE) || rc;
      } else if (CMD_TYPE_BRANCH == cmd_type_get(cmd)) {
        value_t      *params;
        pfile_proc_t *proc;
        size_t        param_ct;

        (void) pfile_lookup_mark_val(cmd_brval_get(cmd), VALUE_NONE);
        param_ct = cmd_brproc_param_ct_get(cmd);
        params   = cmd_brproc_params_get(cmd);
        proc     = value_proc_get(cmd_brproc_get(cmd));
        while (param_ct--) {
          rc = pfile_lookup_mark_val(params[param_ct],
              pfile_proc_param_get(proc, param_ct)) || rc;
        }
      }
    }
  } while (rc);
}

/*
 * NAME
 *   pfile_opt_proc_return
 *
 * DESCRIPTION
 *   optimize the way procedure return values are handled
 *
 * NOTES
 *   In general, the return value of procedure is immediately
 *   assigned to another variable, or discarded. In the former
 *   case, the variable will take the place of the temporary,
 *   and in the later case the temporary will be removed altogether
 */

static void pfile_opt_proc_return(pfile_t *pf)
{
  cmd_t cmd;
  cmd_t cmd_next;

  for (cmd = pfile_cmdlist_get(pf);
       cmd;
       cmd = cmd_next) {
    value_t tmp;

    cmd_next = cmd_link_get(cmd);
    tmp = cmd_brproc_param_get(cmd, 0); /* get the return value */
    if (tmp && value_is_temp(tmp)) {
      /* make resure this isn't used elsewhere */
      cmd_t     cmd_ptr;
      boolean_t is_used;
      boolean_t is_assigned;

      cmd_ptr = cmd_next;
      if ((OPERATOR_ASSIGN == cmd_optype_get(cmd_next))
          && (tmp == cmd_opval1_get(cmd_next))
          && value_variable_get(cmd_opdst_get(cmd_next))) {
        is_assigned = BOOLEAN_TRUE;
        cmd_ptr = cmd_link_get(cmd_ptr);
      } else {
        is_assigned = BOOLEAN_FALSE;
      }

      for (is_used = BOOLEAN_FALSE;
           !is_used 
           && cmd_ptr 
           && (CMD_TYPE_PROC_LEAVE != cmd_type_get(cmd_ptr));
           cmd_ptr = cmd_link_get(cmd_ptr)) {
        is_used = (cmd_value_accessed_get(cmd_ptr, tmp) != 0);
      }
      if (!is_used) {
        if (!is_assigned) {
          cmd_brproc_param_set(cmd, 0, VALUE_NONE);
        } else {
          cmd_brproc_param_set(cmd, 0, cmd_opdst_get(cmd_next));
          cmd_link_set(cmd, cmd_link_get(cmd_next));
          cmd_free(cmd_next);
          cmd_next = cmd_link_get(cmd);
        }
      }
    }
  }
}

static void pfile_flags_write(pfile_t *pf)
{
  static const struct {
    flag_t flag;
    const char *name;
  } flag_map[] = {
    {PFILE_FLAG_BOOT_RICK,           "boot-rick"},
    {PFILE_FLAG_BOOT_FUSES,          "boot-fuse"},
    {PFILE_FLAG_BOOT_LONG_START,     "boot-long-start"},
    {PFILE_FLAG_MISC_CLEAR_BSS,      "misc-clear-bss"},
    {PFILE_FLAG_MISC_INTERRUPT_FAST, "misc-interrupt-fast"},
    {PFILE_FLAG_MISC_INTERRUPT_RAW,  "misc-interrupt-raw"},
    {PFILE_FLAG_MISC_QUIET,          "misc-quiet"},
    {PFILE_FLAG_DEBUG_COMPILER,      "debug-compiler"},
    {PFILE_FLAG_DEBUG_PCODE,         "debug-pcode"},
    {PFILE_FLAG_DEBUG_CODEGEN,       "debug-codegen"},
    {PFILE_FLAG_OPT_EXPR_REDUCTION,  "opt-expr-reduce"},
    {PFILE_FLAG_OPT_CEXPR_REDUCTION, "opt-cexpr-reduce"},
    {PFILE_FLAG_OPT_TEMP_REDUCE,     "opt_temp_reduce" },
    {PFILE_FLAG_OPT_CONST_DETECT,    "opt-const-detect"},
    {PFILE_FLAG_OPT_VARIABLE_REDUCE, "opt-variable-reduce"},
    {PFILE_FLAG_OPT_LOAD_REDUCE,     "opt-load-reduce"},
    {PFILE_FLAG_WARN_BACKEND,        "warn-backend"},
    {PFILE_FLAG_WARN_CONVERSION,     "warn-conversion"},
    {PFILE_FLAG_WARN_DIRECTIVES,     "warn-directives"},
    {PFILE_FLAG_WARN_MISC,           "warn-misc"},
    {PFILE_FLAG_WARN_RANGE,          "warn-range"},
    {PFILE_FLAG_WARN_STACK_OVERFLOW, "warn-stack-overflow"},
    {PFILE_FLAG_WARN_TRUNCATE,       "warn-truncate"}
  };
  size_t      ii;
  const char *sep;
  size_t      col;

  col = 0;
  sep = ";    ";

  pfile_write(pf, pfile_write_asm, "; compiler flags:\n");
  for (ii = 0; ii < COUNT(flag_map); ii++) {
    if (pfile_flag_test(pf, flag_map[ii].flag)) {
      const char *name;

      name = flag_map[ii].name;
      if (col + strlen(name) > 70) {
        pfile_write(pf, pfile_write_asm, "\n");
        sep = ";    ";
        col = 0;
      }
      col += pfile_write(pf, pfile_write_asm, "%s%s", sep, flag_map[ii].name);
      if (';' == sep[0]) {
        sep = ", ";
      }
    }
  }
  if (',' == sep[0]) {
    pfile_write(pf, pfile_write_asm, "\n");
  }
}

static void cmd_opt_proc_return(cmd_t cmd)
{
  while (cmd) {
    cmd_t next;

    next = cmd_link_get(cmd);
    if ((CMD_BRANCHTYPE_CALL == cmd_brtype_get(cmd))
      && value_proc_get(cmd_brproc_get(cmd))) {
      value_t      *proc_params;
      pfile_proc_t *proc;

      proc_params = cmd_brproc_params_get(cmd);
      proc        = value_proc_get(cmd_brproc_get(cmd));
      if (pfile_proc_param_ct_get(proc) 
          && value_is_temp(proc_params[0])
          && (OPERATOR_ASSIGN == cmd_optype_get(next))
          && (proc_params[0] == cmd_opval1_get(next))
          && (value_byte_sz_get(proc_params[0])
              >= value_byte_sz_get(cmd_opdst_get(next)))
          && !(value_is_bit(proc_params[0])
              ^ value_is_bit(cmd_opdst_get(next)))) {
        cmd_t tmp;

        tmp = next;
        value_release(proc_params[0]);
        proc_params[0] = VALUE_NONE;
        next = cmd_link_get(next);
        cmd_link_set(cmd, next);
        cmd_free(tmp);
      }
    }
    cmd = next;
  }
}

/*
 * determine the sizes used for mulitplication
 */
static void pfile_cmd_arithmetic_check(pfile_t *pf)
{
  cmd_t  cmd;

  for (cmd = pf->cmd_head; cmd; cmd = cmd_link_get(cmd)) {
    if (OPERATOR_MUL == cmd_optype_get(cmd)) {
      unsigned w1;
      unsigned w2;
      size_t   ii;

      if (value_is_float(cmd_opval1_get(cmd))
        || value_is_float(cmd_opval2_get(cmd))) {
        w1 = 3;
        w2 = 6;
      } else {
        w1 = value_byte_sz_get(cmd_opval1_get(cmd));
        w2 = value_byte_sz_get(cmd_opval2_get(cmd));
        if (value_is_universal(cmd_opval1_get(cmd))) {
          w1 = w2;
        }
        if (value_is_universal(cmd_opval2_get(cmd))) {
          w2 = w1;
        }
      }
      if (w1 > w2) {
        unsigned tmp;

        tmp = w1;
        w1 = w2;
        w2 = tmp;
      }
      for (ii = 0; 
           (ii < pf->multiply_ct)
           && ((pf->multiply_widths[ii].multiplier != w1)
             || (pf->multiply_widths[ii].multiplicand != w2)); 
           ii++)
        ; /* null body */
      if (ii == pf->multiply_ct) {
        if (PFILE_MULTIPLY_PAIR_MAX == pf->multiply_ct) {
          pfile_log(pf, PFILE_LOG_ERR, "too many different multiply pairs!");
        } else {
          pf->multiply_widths[ii].multiplier   = w1;
          pf->multiply_widths[ii].multiplicand = w2;
          pf->multiply_widths[ii].use_ct       = 1;
          pf->multiply_ct++;
        }
      } else {
        pf->multiply_widths[ii].use_ct++;
      }
    }
  }
}

/*
 * True if var is a procedure parameter (any formal); those are bound by the
 * caller / calling convention, not by `is` in the callee body.
 */
static boolean_t pfile_var_is_any_formal(pfile_t *pf, variable_t var)
{
  pfile_proc_t *proc;
  size_t        ii;
  unsigned      n;

  if (!var) {
    return BOOLEAN_FALSE;
  }
  for (proc = pfile_proc_root_get(pf); proc; proc = pfile_proc_next(proc)) {
    n = (unsigned) pfile_proc_param_ct_get(proc);
    for (ii = 0; ii < n; ii++) {
      value_t pv;

      pv = pfile_proc_param_get(proc, ii);
      if (pv && (value_variable_get(pv) == var)) {
        return BOOLEAN_TRUE;
      }
    }
  }
  return BOOLEAN_FALSE;
}

/*
 * Require every non-formal pointer variable that is used to be BOUND at
 * least once (`p is x`, a slot copy `q = p` / `p = arr`). This catches
 * dereferencing or reading through a pointer slot that was never given
 * an address. Boundness is tracked separately from ctr_assign because
 * store-through forms (`p = 42`) bump ctr_assign via cmd_opdst_set and
 * must NOT silence the check. Pointer SLOT arrays get the same test at
 * array granularity, plus an element-granular pass for const-indexed
 * accesses when every bind was const-indexed too.
 */
static void pfile_pointer_must_bind_check(pfile_t *pf, pfile_block_t *blk)
{
  variable_t v;

  if (!blk) {
    return;
  }
  for (v = pfile_block_variable_list_head(blk);
       v;
       v = variable_link_get(v)) {
    variable_def_t def;

    if (variable_is_alias(v) || variable_is_lookup(v)) {
      continue;
    }
    if (pfile_var_is_any_formal(pf, v)) {
      continue;
    }
    if (!variable_is_used(v)) {
      continue;
    }
    def = variable_def_get(v);
    if (variable_is_pointer(v)) {
      if (!variable_pointer_bound_p(v)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "pointer '%s' is used but never bound "
            "(use `is` to bind, copy a bound pointer, or pass it as a"
            " parameter)",
            variable_name_get(v));
      } else if (variable_pointer_use_before_bind_ct_get(v)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "pointer '%s' is used before it is bound "
            "(use `is` to bind it first)",
            variable_name_get(v));
      }
    } else if (def && (VARIABLE_DEF_TYPE_ARRAY == variable_def_type_get(def))) {
      variable_def_t        mdef;
      variable_def_member_t mbr;

      mbr  = variable_def_member_get(def);
      mdef = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
      if (mdef
          && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(mdef))) {
        if (!variable_pointer_bound_p(v)) {
          pfile_log(pf, PFILE_LOG_ERR,
              "pointer-array '%s' is used but no element is ever bound"
              " (use `slot[i] is ...`)",
              variable_name_get(v));
        } else if (variable_pointer_use_before_bind_ct_get(v)) {
          pfile_log(pf, PFILE_LOG_ERR,
              "pointer-array '%s' is used before any element is bound "
              "(use `slot[i] is ...` first)",
              variable_name_get(v));
        } else if (!variable_pointer_slot_rt_bind_ct_get(v)) {
          size_t ii;

          for (ii = 0; ii < variable_pointer_slot_use_ct_get(v); ii++) {
            variable_const_t ofs;

            ofs = variable_pointer_slot_use_get(v, ii);
            if (!variable_pointer_whereis_slot_target_get(v, ofs)) {
              pfile_log(pf, PFILE_LOG_ERR,
                  "pointer-array '%s': the element at slot offset %ld"
                  " is used but never bound",
                  variable_name_get(v), (long) ofs);
            }
          }
        }
      }
    }
  }
  {
    pfile_block_t *ch;

    for (ch = pfile_block_child_get(blk); ch; ch = pfile_block_sibbling_get(ch)) {
      pfile_pointer_must_bind_check(pf, ch);
    }
  }
}

void pfile_pointer_slot_bind_check(pfile_t *pf)
{
  pfile_proc_t *proc;

  if (!pf) {
    return;
  }
  for (proc = pfile_proc_root_get(pf); proc; proc = pfile_proc_next(proc)) {
    pfile_pointer_must_bind_check(pf, pfile_proc_block_root_get(proc));
  }
}

/* --- dynamic string handle registry (heap compaction, Phase A) --- */

boolean_t pfile_dynstr_reg_has(pfile_t *pf, variable_t var)
{
  size_t i;

  for (i = 0; i < pf->dynstr_reg_ct; i++) {
    if (pf->dynstr_reg[i] == var) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

static void pfile_dynstr_reg_add(pfile_t *pf, variable_t var)
{
  if (pfile_dynstr_reg_has(pf, var)) {
    return;
  }
  if (pf->dynstr_reg_ct >= pf->dynstr_reg_alloc) {
    size_t next_alloc;
    void  *n;

    next_alloc = (pf->dynstr_reg_alloc) ? (2 * pf->dynstr_reg_alloc) : 8U;
    n = REALLOC(pf->dynstr_reg, next_alloc * sizeof(*pf->dynstr_reg));
    if (!n) {
      pfile_log(pf, PFILE_LOG_ERR, "out of memory (dynamic string registry)");
      return;
    }
    pf->dynstr_reg         = n;
    pf->dynstr_reg_alloc = next_alloc;
  }
  variable_lock(var);
  pf->dynstr_reg[pf->dynstr_reg_ct++] = var;
}

static int pfile_dynstr_id_cmp(const void *a, const void *b)
{
  variable_t va;
  variable_t vb;
  unsigned   ida;
  unsigned   idb;

  va  = *(const variable_t *) a;
  vb  = *(const variable_t *) b;
  ida = variable_id_get(va);
  idb = variable_id_get(vb);
  if (ida < idb) {
    return -1;
  }
  if (ida > idb) {
    return 1;
  }
  return 0;
}

static void pfile_dynstr_reg_block(pfile_t *pf, pfile_block_t *blk)
{
  variable_t     v;
  pfile_block_t *ch;
  variable_t     stor;

  if (!blk) {
    return;
  }
  for (v = pfile_block_variable_list_head(blk);
       v;
       v = variable_link_get(v)) {
    if (variable_is_const(v) || (VARIABLE_DEF_TYPE_FUNCTION == variable_type_get(v))) {
      continue;
    }
    stor = v;
    if (variable_is_alias(v)) {
      stor = variable_master_get(v);
      if (!stor) {
        continue;
      }
    }
    /* N.B. VARIABLE_FLAG_AUTO is set for most data vars until the PIC
     * backend places them; banked globals are "auto" too. */
    if (!variable_dflag_test(stor, VARIABLE_DEF_FLAG_STRING
        | VARIABLE_DEF_FLAG_STRING_DYNAMIC)) {
      continue;
    }
    if (pfile_var_is_any_formal(pf, stor)) {
      continue;
    }
    pfile_dynstr_reg_add(pf, stor);
  }
  for (ch = pfile_block_child_get(blk);
       ch;
       ch = pfile_block_sibbling_get(ch)) {
    pfile_dynstr_reg_block(pf, ch);
  }
}

void pfile_dynstr_reg_build(pfile_t *pf)
{
  pfile_proc_t *proc;

  if (!pf) {
    return;
  }
  pf->dynstr_reg_ct = 0;
  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    pfile_dynstr_reg_block(pf, pfile_proc_block_root_get(proc));
  }
  if (pf->dynstr_reg_ct > 1U) {
    qsort(pf->dynstr_reg, pf->dynstr_reg_ct, sizeof(pf->dynstr_reg[0]),
        pfile_dynstr_id_cmp);
  }
}

size_t pfile_dynstr_reg_ct_get(const pfile_t *pf)
{
  if (!pf) {
    return 0;
  }
  return pf->dynstr_reg_ct;
}

variable_t pfile_dynstr_reg_get(const pfile_t *pf, size_t i)
{
  if (!pf || i >= pf->dynstr_reg_ct) {
    return VARIABLE_NONE;
  }
  return pf->dynstr_reg[i];
}

/*
 * NAME
 *   pfile_cmd_dump
 *
 * PARAMETERS
 *   pf        : pfile handle
 *   prog_name : compiler/date banner written into the asm header
 *   argc      : command-line argument count
 *   argv      : command line, echoed into the asm header
 */
void pfile_cmd_dump(pfile_t *pf, const char *prog_name,
     size_t argc, char **argv)
{
  cmd_t           cmd;
  unsigned        cmd_no;
  label_t         lbl;
  int             is_dead;
  boolean_t       first;
  boolean_t       pre_codegen_diag;
  pfile_source_t *src;
  pfile_proc_t   *proc;

  first = BOOLEAN_TRUE;
  pre_codegen_diag = BOOLEAN_FALSE;

  is_dead = 0;
  pfile_source_rewind(pf->src);
  /* first some optimizations */
  pfile_log(pf, PFILE_LOG_DEBUG, PFILE_MSG_PCODE_OPT);

  pfile_opt_proc_return(pf);
  /* this should come first */
  if (pfile_flag_test(pf, PFILE_FLAG_OPT_CONST_DETECT)) {
    unsigned        pass;

    pass = 0;
    do {
      pass++;
      pfile_cexpr_reduction(pf);
      (void) cmd_opt_branch4(pf, &pf->cmd_head);
    } while (pfile_opt_single_constant_assign(pf, pass));
  } else {
    pfile_cexpr_reduction(pf);
  }

  pfile_expr_reduction(pf);
  if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_CODEGEN)
      && pf->vectors->pf_cmd_pre_generate) {
    pf->vectors->pf_cmd_pre_generate(pf, &pf->cmd_head);
  }
  if (pfile_flag_test(pf, PFILE_FLAG_OPT_EXPR_SIMPLIFY)) {
    pfile_expr_simplify(pf);
  }
  /* Register dynamic string variables, then expand string_heap_compact()
   * p-code (NOP splice) before temp reduction / cexpr so the call's result
   * temp is assigned in the p-code and not marked an uninitialised const. */
  pfile_dynstr_reg_build(pf);
  jal_string_heap_compact_defer_expand(pf);
  /* `string_heap_compact()` expands at a NOP splice; `if !…` often leaves
   * NOTL on the result temp immediately before a branch on that temp.
   * cmd_opt_branch2 (see cmd_optm.c) must run here — not only under
   * PFILE_FLAG_DEBUG_DEADCODE — or the PIC back end sees a wrong polarity. */
  (void) cmd_opt_branch2(&pf->cmd_head);
  pfile_temp_reduction(pf);
  /* this needs to be done again because temp_reduction tends to
   * lead to a lot of assignments to self */
  pfile_expr_reduction(pf);
  pfile_temp_fixup(pf);
  /* pfile_temp_fixup() also marks unassigned variables CONST, so
   * this needs to be done again */
  pfile_cexpr_reduction(pf);

  pfile_proc_reentrant_test(pfile_proc_root_get(pf), 
      PFILE_PROC_FLAG_CONTEXT_USER, 0);
  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INTERRUPT)) {
      pfile_proc_reentrant_test(proc, PFILE_PROC_FLAG_CONTEXT_ISR, 0);
    }
  }

  /* now analyze the result to get rid of dead code */
  /* this call to cmd_opt_branch is needed to get the true destination
   * of a branch */
  (void) cmd_opt_branch(&pf->cmd_head);
  (void) cmd_opt_tail_return(&pf->cmd_head);
  (void) cmd_opt_branch(&pf->cmd_head);
  lbl = pfile_isr_entry_get(pf);
  if (lbl) {
    cmd_analyze(pf->cmd_head, cmd_label_find(pf->cmd_head, lbl),
        CMD_FLAG_INTERRUPT, 0, pf);
    label_release(lbl);
  }
  /* Numbered PIC32 OFFx ISRs are independent (no chain GOTO). Mark each. */
  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INTERRUPT)
        && (pfile_proc_irq_get(proc) >= 0)) {
      lbl = pfile_proc_label_get(proc);
      if (lbl) {
        cmd_analyze(pf->cmd_head, cmd_label_find(pf->cmd_head, lbl),
            CMD_FLAG_INTERRUPT, 0, pf);
      }
    }
  }
  lbl = pfile_user_entry_get(pf);
  if (lbl) {
    cmd_analyze(pf->cmd_head, cmd_label_find(pf->cmd_head, lbl),
        CMD_FLAG_USER, 0, pf);
    label_release(lbl);
  }
  (void) cmd_analyze_link_inline_procs_for_alloc(pf);
  /* remove all code that is unreachable.
   * note that pfile_cmd_remove_unreachable() must be called at least
   * once before the variable allocator runs or it will not see variables
   * in unused space & issue a bunch of errors! */
  (void) pfile_cmd_remove_unreachable(pf);

  if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_DEADCODE)) {
    boolean_t changed;
    unsigned  opt_pass;

    opt_pass = 0;
    cmd_opt_proc_return(pf->cmd_head);
    do {
      opt_pass++;
      changed = pfile_cmd_remove_unreachable(pf);
      changed = cmd_opt_branch2(&pf->cmd_head) || changed;
      changed = cmd_opt_branch(&pf->cmd_head) || changed;
      changed = pfile_cmd_remove_assignments(pf) || changed;
      changed = pfile_cmd_remove_empty_blocks(pf) || changed;
      changed = cmd_opt_branch4(pf, &pf->cmd_head) || changed;
    } while (changed && (opt_pass < OPT_PASS_INFINITE));
    if (opt_pass == OPT_PASS_INFINITE) {
      pfile_log(pf, PFILE_LOG_INFO, "opt pass has gone infinite!");
    } else {
      pfile_log(pf, PFILE_LOG_DEBUG, "opt pass %u", opt_pass);
    }
  }
  /* Late pass: other optimizations may expose call+assign+exit patterns */
  (void) cmd_opt_tail_return(&pf->cmd_head);
  (void) cmd_opt_branch(&pf->cmd_head);
  /* now that its been analyzed, add in the isr preamble */
  pfile_variable_fixup(pf, pfile_flag_get_all(pf));
  pfile_cexpr_reduction(pf);

  pfile_lookup_mark(pf);

  if (pf->label_isr) {
    pfile_isr_preamble(pf);
  }
  pfile_mem_minimize(pf);

  pfile_cmdlist_check(pf->cmd_head);

  /* due liveness analysis */
  cmd_variable_live_analyze(pf->cmd_head);
  /* build the interference graph */
  cmd_variable_interference_generate(pf->cmd_head);
  /* all backend variables will be allocated as globals */
  pf->proc_active = pf->proc_root;
  pfile_proc_block_reset(pf->proc_active);

  pfile_cmd_arithmetic_check(pf);
  pfile_pointer_slot_bind_check(pf);

  /* 12-bit text-support diagnostics are deferred until reachability has
   * removed procedures the program never calls.  Codegen would otherwise
   * hit the generic indirect-addressing error first; these are front-end
   * errors, so log them before the backend runs. */
  {
    cmd_t       diag;
    pfile_pos_t pos;

    for (diag = pf->cmd_head; diag; diag = cmd_link_get(diag)) {
      if (cmd_flag_test(diag, CMD_FLAG_PRE_CODEGEN_DIAG)
          && (CMD_TYPE_LOG == cmd_type_get(diag))
          && cmd_is_reachable(diag)) {
        cmd_pos_get(diag, &pos);
        pfile_statement_start_set(pf, &pos);
        pfile_log(pf, cmd_log_type_get(diag), "%s", cmd_log_str_get(diag));
        pre_codegen_diag = BOOLEAN_TRUE;
      }
    }
  }

  if (pfile_alias_dump_enabled()) {
    pfile_alias_summary_build(pf);
    pfile_alias_summary_dump(pf, stderr);
  }

  /* first, write the program name, version, and command line */
  pfile_write(pf, pfile_write_asm, "; compiler: %s\n", prog_name);
  pfile_write(pf, pfile_write_asm, "; command line: ");
  {
    size_t ii;

    for (ii = 0; ii < argc; ii++) {
      pfile_write(pf, pfile_write_asm, " %s", argv[ii]);
    }
    pfile_write(pf, pfile_write_asm, "\n");
  }
  if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_COMPILER)) {
    pfile_flags_write(pf);
  }
  /* Devirtualization rewrites p-code, so it must run before codegen.
   * With JALV2_ALIAS_DEVIRT off and the dump off, nothing is built. */
  if (pfile_alias_devirt_enabled() || pfile_alias_droparg_enabled()
      || pfile_alias_dump_enabled()) {
    pfile_alias_devirt_build(pf);
  }
  if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_CODEGEN)
      && !pre_codegen_diag) {
    pf->vectors->pf_cmd_generate(pf, pf->cmd_head);
  }
  /* The CALL actual/formal pairs are attached by codegen (they drive the
   * argument marshalling), so the pair-based points-to dump runs after
   * it.  Diagnostics only. */
  if (pfile_alias_dump_enabled()) {
    pfile_alias_points_to_build(pf);
    pfile_alias_points_to_dump(pf, stderr);
    pfile_alias_devirt_dump(pf, stderr);
  }
  pfile_log(pf, PFILE_LOG_INFO, PFILE_MSG_DUMPING_RESULT);
  /* dump all of the variables */
  src = cmd_source_get(pf->cmd_head);
  pfile_source_rewind(src);

  for (cmd = pf->cmd_head, cmd_no = 0; 
       cmd && !pfile_errct_get(pf); 
       cmd = cmd_link_get(cmd), cmd_no++) {
    int ch;

    pfile_pos_t pos;

    cmd_pos_get(cmd, &pos);
    pfile_statement_start_set(pf, &pos);
    if (!is_dead && !cmd_is_reachable(cmd)) {
      if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_PCODE)) {
        pfile_write(pf, pfile_write_lst, ";***dead code\n");
      }
      is_dead = 1;
    } else if (is_dead && cmd_is_reachable(cmd)) {
      if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_PCODE)) {
        pfile_write(pf, pfile_write_lst, ";************\n");
      }
      is_dead = 0;
    }
#if 0
    /* first, dump anything that isn't in the current file */
    if (src != cmd_source_get(cmd)) {
      while (src != cmd_source_get(cmd)) {
        pfile_write(pf, pfile_write_lst, ";%5u ", 
            pfile_source_line_get(src));
        
        while (EOF != (ch = pfile_source_ch_get(src))) {
          if ('\n' == ch) {
            pfile_write(pf, pfile_write_lst, "\n");
            break;
          } else {
            pfile_write(pf, pfile_write_lst, "%c", ch);
          }
        }
        src = cmd_source_get(cmd);
        pfile_source_rewind(src);
      }
    }
    ch = 0;
    while ((EOF != ch) && (cmd_line_get(cmd) != pfile_source_line_get(src))) {

      pfile_write(pf, pfile_write_lst, ";%5u ", 
          1 + pfile_source_line_get(src));
      
      while (EOF != (ch = pfile_source_ch_get(src))) {
        if ('\n' == ch) {
          pfile_write(pf, pfile_write_lst, "\n");
          break;
        } else {
          pfile_write(pf, pfile_write_lst, "%c", ch);
        }
      }
    }
#else
    /* here's an alternative - instead of trying to dump all of the
       source, only dump the line of source that contributes
       to this command */
    if (src != cmd_source_get(cmd)) {
      src = cmd_source_get(cmd);
      pfile_source_rewind(src);
      pfile_write(pf, pfile_write_lst, "; %s\n",
        pfile_source_name_get(src));
    }
    if (cmd_line_get(cmd) != pfile_source_line_get(src)) {
      do {
        ch = pfile_source_ch_get(src);
      } while ((EOF != ch) 
        && (cmd_line_get(cmd) != pfile_source_line_get(src)));
      if (EOF != ch) {
        assert(cmd_line_get(cmd) == pfile_source_line_get(src));
        pfile_write(pf, pfile_write_lst, ";%5u ",
          pfile_source_line_get(src));
        do {
          if ('\r' != ch) {
            pfile_write(pf, pfile_write_lst, "%c", ch);
          }
          if ('\n' == ch) {
            break;
          }
        } while (EOF != (ch = pfile_source_ch_get(src)));
        /* in case the file doesn't end with an EOL */
        if ('\n' != ch) {
          pfile_write(pf, pfile_write_lst, "\n");
        }
      }
    }
#endif
    if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_PCODE)) {
        if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_COMPILER)) {
            pfile_write(pf, pfile_write_lst, "; c(%lu) l(%u)", cmd_id_get(cmd),
                cmd_line_get(cmd));
       }
       else {
            pfile_write(pf, pfile_write_lst, " %lu", cmd_id_get(cmd));
       }

      pfile_write(pf, pfile_write_lst, "{%c%c} ", 
        (cmd_flag_test(cmd, CMD_FLAG_USER)) ? 'u' : '-',
        (cmd_flag_test(cmd, CMD_FLAG_INTERRUPT)) ? 'i' : '-');
    }

    if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_PCODE) && pf->f_lst) {
      cmd_dump(cmd, pf->f_lst);
    }
    if (!is_dead) {
      if ((CMD_TYPE_LOG == cmd_type_get(cmd))
          && !cmd_flag_test(cmd, CMD_FLAG_PRE_CODEGEN_DIAG)) {
        pfile_log(pf, cmd_log_type_get(cmd), "%s", cmd_log_str_get(cmd));
      }
      if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_CODEGEN)) {
        if (CMD_TYPE_BRANCH == cmd_type_get(cmd)) {
          value_t brproc;

          /*lbl    = cmd_brdst_get(cmd);*/
          brproc = cmd_brproc_get(cmd);
          proc   = value_proc_get(brproc);
          lbl    = pfile_proc_label_get(proc);
          if (lbl && !label_flag_test(lbl, LABEL_FLAG_DEFINED)) {
            pfile_log(pf, PFILE_LOG_ERR, "%s declared but not defined",
              label_name_get(lbl));
          }
        }
        pf->vectors->pf_cmd_dump(pf, cmd, first);
      }
      first = BOOLEAN_FALSE;
    }
  }
  if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_CODEGEN)) {
    if (!pfile_errct_get(pf)) {
      pf->vectors->pf_cmd_dump(pf, CMD_NONE, first);
      if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_EMULATOR)) {
        pf->vectors->pf_cmd_emu(pf);
      }
    }
    pf->vectors->pf_cmd_cleanup(pf);
  }

  if (!pfile_errct_get(pf)) {
    if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_COMPILER)) {
      pfile_write(pf, pfile_write_lst, "; --- procedures & call stack\n");
      pfile_proc_dump(pf->proc_root, pf, 0);
      pfile_callstack_dump(pf);
      pfile_label_dump(pf);
      pfile_variable_dump(pf);
    }
    COD_directory_write(pf->COD_dir, pf->COD_name);
  }
}

/*
 * NAME
 *   pfile_label_list_dump
 *
 * DESCRIPTION
 *   dump the label list
 *
 * PARAMETERS
 *   pf   : 
 *   lst  :
 *   name :
 *
 * NOTES
 *
 */
static void pfile_label_list_dump(pfile_t *pf, lbllist_t *lst, const char *name)
{
  label_t lbl;

  pfile_write(pf, pfile_write_lst, ";%s Labels\n", name);
  for (lbl = label_list_head(lst);
       lbl;
       lbl = label_next_get(lbl)) {
       pfile_write(pf, pfile_write_lst, ";%lx:%s(use=%u:ref=%u:pc=%04x)",
          (ulong)(uintptr_t)lbl,
          label_name_get(lbl), label_usage_get(lbl),
          label_ref_ct_get(lbl), label_pc_get(lbl));
      pfile_write(pf, pfile_write_lst, "\n");
  }
}

void pfile_label_dump(pfile_t *pf)
{
  pfile_label_list_dump(pf, &pf->label_temp, "Temporary");
}

/*
 * NAME
 *   pfile_variable_fixup
 *
 * DESCRIPTION
 *   look for any variables that are never assigned & set them to const
 *   also, look for any bit variable chains and fix them up
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   flags    : flags passed to pfile_proc_variable_fixup()
 */
void pfile_variable_fixup(pfile_t *pf, flag_t flags)
{
  pfile_proc_t *proc;

  for (proc = pf->proc_root; proc; proc = pfile_proc_next(proc)) {
    pfile_proc_param_fixup(proc);
  }

  for (proc = pf->proc_root; proc; proc = pfile_proc_next(proc)) {
    pfile_proc_variable_fixup(proc, pf, flags);
  }
  
  for (proc = pf->proc_root; proc; proc = pfile_proc_next(proc)) {
    pfile_proc_bitchain_fixup(proc, pf);
  }
}

/*
 * NAME
 *   pfile_variable_list_dump
 *
 * DESCRIPTION
 *   dump the variable list
 *
 * PARAMETERS
 *   pf    : pfile
 *   lst   :
 *   title :
 *
 * NOTES
 *
 */
static void pfile_variable_list_dump(pfile_t *pf, varlist_t *lst, 
      const char *title)
{
  variable_t var;

  pfile_write(pf, pfile_write_lst, ";%s Variables\n"
         ";============\n", title);
  for (var = variable_list_head(lst); var; var = variable_link_get(var)) {
    pfile_write(pf, pfile_write_lst, 
        ";%u:%s F(%c%c%c%c) sz(%u) n(%ld) use(%u)",
        variable_id_get(var),
        variable_name_get(var),
        (variable_is_const(var))    ? 'C' : '-',
        (variable_is_volatile(var)) ? 'V' : '-',
        (variable_assign_ct_get(var))                     ? 'A' : '-',
        (variable_use_ct_get(var))                        ? 'U' : '-',
        variable_sz_get(var),
        (unsigned long) variable_const_get(var, variable_def_get(var), 0),
        variable_use_ct_get(var));
    if (!(variable_is_const(var))) {
      pfile_write(pf, pfile_write_lst, " assign(%u) base(%x)", 
        variable_assign_ct_get(var),
        variable_base_get(var, 0));
    }
    pfile_write(pf, pfile_write_lst, "\n");
  }
}

void pfile_variable_dump(pfile_t *pf)
{
  pfile_variable_list_dump(pf, &pf->var_const, "Unnamed Constant");
}

unsigned pfile_errct_get(const pfile_t *pf)
{
  return pf->errct;
}

unsigned pfile_warnct_get(const pfile_t *pf)
{
  return pf->warnct;
}

/*
 * NAME
 *   pfile_isr_preamble
 *
 * DESCRIPTION
 *   no-op placeholder -- the back ends emit their own ISR preamble
 *
 * NOTES
 *   this used to emit the generic preamble (save the temporaries, jump
 *   to the first ISR). That code is gone; the call site is kept and the
 *   `_isr_preamble` label is still allocated at pfile_open(), but nothing
 *   reads it any more.
 */
void pfile_isr_preamble(pfile_t *pf)
{
  UNUSED(pf);
}

cmd_t pfile_cmdlist_get(pfile_t *pf)
{
  return pf->cmd_head;
}

cmd_t pfile_cmdlist_tail_get(pfile_t *pf)
{
  return pf->cmd_tail;
}

label_t pfile_lblptr_get(pfile_t *pf)
{
  return pf->label_temp_ptr;
}

void pfile_lblptr_set(pfile_t *pf, label_t lbl)
{
  pf->label_temp_ptr = lbl;
}

void pfile_rewind(pfile_t *pf)
{
  pfile_source_rewind(pf->src);
}

void pfile_user_entry_set(pfile_t *pf, label_t lbl)
{
  if (lbl) {
    label_lock(lbl);
    label_usage_bump(lbl, CTR_BUMP_INCR);
  }
  if (pf->label_main) {
    label_usage_bump(pf->label_main, CTR_BUMP_DECR);
    label_release(pf->label_main);
  }
  pf->label_main = lbl;
}

label_t pfile_user_entry_get(pfile_t *pf)
{
  label_t lbl;

  lbl = pf->label_main;
  if (lbl) {
    label_lock(lbl);
  }
  return lbl;
}

label_t pfile_isr_entry_get(pfile_t *pf) 
{
  label_t lbl;

  lbl = pf->label_isr;
  if (lbl) {
    label_lock(lbl);
  }
  return lbl;
}

/* Existence probe WITHOUT taking a reference: pfile_isr_entry_get
 * locks (ref+1), so boolean "is there an ISR" checks -- layout gates,
 * emission conditionals -- must use this one or they leak refs
 * (label_list_reset's "label leak" diagnostic fired on every ISR
 * compile; five such probes leaked in mips.c -- 2026-10-17). */
boolean_t pfile_isr_entry_active(const pfile_t *pf)
{
  return (pf->label_isr) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/*
 * nb : don't rely on the output of this, as the file written
 *      may not exist, hence the returned value will be 0
 */
int pfile_write(pfile_t *pf, pfile_write_t where, const char *fmt, ...)
{
  FILE   *out;
  int     rc;

  out = pf->f_lst;
  switch (where) {
    case pfile_write_lst: out = pf->f_lst; break;
    case pfile_write_asm: out = pf->f_asm; break;
  }
  if (out) {
    va_list vlst;

    va_start(vlst, fmt);
    rc = vfprintf(out, fmt, vlst);
    va_end(vlst);
  } else {
    rc = 0;
  }
  return rc;
}

void pfile_write_hex(pfile_t *pf, ulong pc, unsigned char data)
{
  if ((pc >> 16) != pf->hex.pc_msw) {
    /* this appears to set the MSW of the pc! */
    pfile_hex_line_flush(pf);
    pf->hex.pc_msw = pc >> 16;
    if (pf->f_hex && !pfile_flag_test(pf, PFILE_FLAG_BOOT_RICK)) {
      unsigned chk;

      chk = -(2 + 4 + (pf->hex.pc_msw >> 8) + (pf->hex.pc_msw & 0xff));
      fprintf(pf->f_hex, ":02000004%04X%02X\n", pf->hex.pc_msw, chk & 0xff);
    }
  }
  if (pc != pf->hex.pc + pf->hex.ct) {
    pfile_hex_line_flush(pf);
    pf->hex.pc = pc;
  }
  pf->hex.buf[pf->hex.ct] = data;
  pf->hex.ct++;
  if (!((pf->hex.pc + pf->hex.ct) & 0x0f)) {
    pfile_hex_line_flush(pf);
  }
}


boolean_t pfile_flag_test(const pfile_t *pf, flag_t flag)
{
  return (pf) ? ((pf->flags & flag) != 0) : 0;
}

flag_t pfile_flag_get_all(const pfile_t *pf)
{
  return (pf) ? pf->flags : 0;
}

void pfile_flag_set(pfile_t *pf, flag_t flag)
{
  pf->flags |= flag;
}

void pfile_flag_clr(pfile_t *pf, flag_t flag)
{
  pf->flags &= ~flag;
}

void pfile_flag_change(pfile_t *pf, flag_t mask, flag_t flag)
{
  pf->flags = (pf->flags & mask) | flag;
}

void pfile_relation_warning_hold(pfile_t *pf)
{
  if (pf) {
    pf->relwarn_hold++;
  }
}

void pfile_relation_warning_release(pfile_t *pf)
{
  assert(pf && pf->relwarn_hold);
  if (pf && pf->relwarn_hold) {
    pf->relwarn_hold--;
  }
}

void pfile_parse_lvalue_ctx_push(pfile_t *pf)
{
  if (pf) {
    pf->parse_lvalue_ctx++;
  }
}

void pfile_parse_lvalue_ctx_pop(pfile_t *pf)
{
  if (pf && pf->parse_lvalue_ctx) {
    pf->parse_lvalue_ctx--;
  }
}

boolean_t pfile_parse_lvalue_ctx(const pfile_t *pf)
{
  return (pf && pf->parse_lvalue_ctx) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

void pfile_parse_count_operand_push(pfile_t *pf)
{
  if (pf) {
    pf->parse_count_operand++;
  }
}

void pfile_parse_count_operand_pop(pfile_t *pf)
{
  if (pf && pf->parse_count_operand) {
    pf->parse_count_operand--;
  }
}

boolean_t pfile_parse_count_operand(const pfile_t *pf)
{
  return (pf && pf->parse_count_operand) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

void pfile_parse_call_data_ptr_arg_push(pfile_t *pf)
{
  if (pf) {
    pf->parse_suppress_implicit_data_ptr_deref++;
  }
}

void pfile_parse_call_data_ptr_arg_pop(pfile_t *pf)
{
  if (pf && pf->parse_suppress_implicit_data_ptr_deref) {
    pf->parse_suppress_implicit_data_ptr_deref--;
  }
}

boolean_t pfile_parse_call_data_ptr_arg(const pfile_t *pf)
{
  return pf && (0 != pf->parse_suppress_implicit_data_ptr_deref);
}

void pfile_runtime_block_push(pfile_t *pf)
{
  if (pf) {
    pf->parse_runtime_block_depth++;
  }
}

void pfile_runtime_block_pop(pfile_t *pf)
{
  if (pf && pf->parse_runtime_block_depth) {
    pf->parse_runtime_block_depth--;
  }
}

boolean_t pfile_runtime_block_test(const pfile_t *pf)
{
  return pf && (0 != pf->parse_runtime_block_depth);
}

void pfile_debug_sub_set(pfile_t *pf, flag_t sub)
{
  if (pf) {
    pf->debug_sub = sub;
  }
}

boolean_t pfile_debug_sub_test(const pfile_t *pf, flag_t bit)
{
  return (pf) && ((pf->debug_sub & bit) != 0);
}

void pfile_label_fixup(pfile_t *pf)
{
  pfile_proc_t *proc;

  for (proc = pf->proc_root; proc; proc = pfile_proc_next(proc)) {
    pfile_proc_label_fixup(proc);
  }
}

pfile_source_t *pfile_source_get(const pfile_t *pf)
{
  return pf->src;
}

void pfile_source_restore(pfile_t *pf, pfile_source_t *src)
{
  if (pf->src) {
    pfile_source_release(pf->src);
  }
  pf->src = src;
}

result_t pfile_source_set(pfile_t *pf, const char *fname)
{
  result_t rc;

  rc = pfile_source_open(&pf->src, fname, pf);
  if (RESULT_OK == rc) {
    cmd_t cmd;

    pfile_source_file_no_set(pf->src, 
        COD_name_entry_add(pf->COD_dir, (const uchar *) fname));
    for (cmd = pf->cmd_head;
         cmd && !cmd_source_get(cmd);
         cmd = cmd_link_get(cmd)) {
      cmd_source_set(cmd, pf->src);
      cmd_line_set(cmd, 1);
    }
    pfile_source_link_set(pf->src, pf->src_list);
    pfile_source_lock(pf->src);
    pfile_source_release(pf->src_list);
    pf->src_list = pf->src;
    pfile_rewind(pf);
  }
  return rc;
}

variable_def_t pfile_variable_def_find(pfile_t *pf, pfile_log_t plog,
  const char *tag)
{
  variable_def_t def;
  pfile_proc_t  *proc;

  for (def = 0, proc = pf->proc_active;
       proc && !def;
       proc = pfile_proc_parent_get(proc)) {
    def = pfile_proc_variable_def_find(proc, tag);
  }
  if (!def) {
    pfile_log(pf, plog, "variable type expected");
  }
  return def;
}

result_t pfile_variable_def_add(pfile_t *pf, variable_def_t def)
{
  return pfile_proc_variable_def_add(pf->proc_active, def);
}

/*
 * NAME
 *   pfile_proc_create
 *
 * DESCRIPTION
 *   create a new procedure
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   tag      : procedure name
 *   proc_def : function definition
 *
 * RETURN
 *   the new or existing procedure
 *
 * NOTES
 *   the JAL front end is what compares an existing procedure against a new
 *   definition (it reports a function-signature mismatch); this layer only
 *   creates the procedure on its first definition.
 */
pfile_proc_t *pfile_proc_create(pfile_t *pf, const char *tag, 
    variable_def_t proc_def)
{
  pfile_proc_t *proc;

  proc = pfile_proc_find(pf, PFILE_LOG_NONE, tag);
  if (proc) {
    /* check to make sure this has the same signature */
  } else {
    label_t entry_label;
    label_t skip_label;
    label_t exit_label;

    entry_label = pfile_label_alloc(pf, tag);
    skip_label  = pfile_label_alloc(pf, 0);
    exit_label  = pfile_label_alloc(pf, 0);

    proc = pfile_proc_alloc(pf->proc_active, entry_label, skip_label,
        exit_label, proc_def);
    if (!proc) {
      pfile_log_syserr(pf, ENOMEM);
    } else {
      /* let's allocate the corresponding variable. this has the same
       * name as the proc and is type variable_def_type_fn */
       variable_t var;

      if (RESULT_OK == pfile_variable_alloc(pf,
          PFILE_VARIABLE_ALLOC_LOCAL, tag, proc_def, VARIABLE_NONE, 
          &var)) {
        variable_proc_set(var, proc);
        variable_base_set(var, 0, 0);
        variable_release(var);
      }
    }
  }
  return proc;
}

/* enter a procedure */
result_t pfile_proc_enter(pfile_t *pf, const char *tag)
{
  pfile_proc_t *child;
  result_t      rc;

  for (child = pfile_proc_child_get(pf->proc_active);
       child && strcmp(tag, pfile_proc_tag_get(child));
       child = pfile_proc_sibbling_get(child))
    ; /* null body */
  if (child) {
    pf->proc_active = child;
    if (!pfile_proc_flag_test(child, PFILE_PROC_FLAG_INTERRUPT)) {
      pfile_cmd_special_add(pf, CMD_TYPE_PROC_ENTER, child);
    }

    rc = RESULT_OK;
  } else {
    rc = RESULT_NOT_FOUND;
  }
  return rc;
}

/* leave an existing procedure */
result_t pfile_proc_leave(pfile_t *pf)
{
  result_t rc;

  if (pf->proc_root == pf->proc_active) {
    rc = RESULT_INTERNAL;
  } else {
    if (!pfile_proc_flag_test(pf->proc_active, PFILE_PROC_FLAG_INTERRUPT)) {
      pfile_cmd_add(pf, cmd_proc_alloc(CMD_TYPE_PROC_LEAVE, pf->proc_active));
      if (pfile_proc_flag_test(pf->proc_active, PFILE_PROC_FLAG_NOSTACK)) {
        pfile_proc_ret_ptr_alloc(pf->proc_active, pf);
      }
    } else {
      /* Numbered PIC32 OFFx handlers return to their own stub. */
      if (pfile_proc_irq_get(pf->proc_active) >= 0) {
        pfile_cmd_special_add(pf, CMD_TYPE_ISR_CLEANUP, PFILE_PROC_NONE);
        if (!pf->label_isr) {
          pf->label_isr = pfile_proc_label_get(pf->proc_active);
        }
      } else if (pf->label_isr) {
        pfile_cmd_branch_add(pf, CMD_BRANCHTYPE_GOTO,
            CMD_BRANCHCOND_NONE, pf->label_isr, VALUE_NONE, VALUE_NONE,
            0);
        pf->label_isr = pfile_proc_label_get(pf->proc_active);
      } else {
        pfile_cmd_special_add(pf, CMD_TYPE_ISR_CLEANUP, PFILE_PROC_NONE);
        pf->label_isr = pfile_proc_label_get(pf->proc_active);
      }
    }
      
    pf->proc_active = pfile_proc_parent_get(pf->proc_active);
    rc = RESULT_OK;
  }
  return rc;
}

result_t pfile_block_enter(pfile_t *pf)
{
  return pfile_block_enter_flags(pf, PFILE_BLOCK_FLAG_NONE);
}

result_t pfile_block_enter_flags(pfile_t *pf, flag_t flags)
{
  result_t rc;
  flag_t   cmdf;

  rc = pfile_proc_block_enter(pf->proc_active);
  if (RESULT_OK == rc) {
    cmdf = 0;
    if (flags & PFILE_BLOCK_FLAG_INLINE_DUP) {
      cmdf |= CMD_FLAG_INLINE_DUP_BLOCK;
    }
    pfile_cmd_special_add_flags(pf, CMD_TYPE_BLOCK_START, 0, cmdf);
  }
  return rc;
}

result_t pfile_block_leave(pfile_t *pf)
{
  pfile_cmd_special_add(pf, CMD_TYPE_BLOCK_END, 0);
  return pfile_proc_block_leave(pf->proc_active);
}

/* look for procedure named, ``tag''. 
 *    1st -- search all children
 *    2nd -- move up the tree & repeat */
pfile_proc_t *pfile_proc_find(pfile_t *pf, pfile_log_t plog, const char *tag)
{
  pfile_proc_t *proc;
  pfile_proc_t *root;

  UNUSED(plog);

  root = pf->proc_active;

  proc = 0;
  while (root && !proc) {
    for (proc = pfile_proc_child_get(root); 
         proc && strcmp(pfile_proc_tag_get(proc), tag); 
         proc = pfile_proc_sibbling_get(proc))
      ;
    if (!proc) {
      root = pfile_proc_parent_get(root);
    }
  }
  return proc;
}

pfile_proc_t *pfile_proc_active_get(const pfile_t *pf)
{
  return pf->proc_active;
}

void pfile_proc_active_set(pfile_t *pf, pfile_proc_t *proc)
{
  pf->proc_active = proc;
}

pfile_proc_t *pfile_proc_root_get(const pfile_t *pf)
{
  return pf->proc_root;
}

/*
 * NAME
 *   pfile_include_process
 *
 * DESCRIPTION
 *   process an include file
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   fname_sz : length of fname, 0 to compute it
 *   fname    : include file name
 */
void pfile_include_process(pfile_t *pf, size_t fname_sz,
  const char *fname)
{
  const char *ptr;
  char       *token;

  pf->stats.files++;
  if (!fname_sz) {
    fname_sz = strlen(fname);
  }
  pfile_log(pf, PFILE_LOG_DEBUG, PFILE_MSG_DBG_INCLUDE, (int) fname_sz, fname);
  ptr = pf_token_get(pf, PF_TOKEN_CURRENT);
  token = MALLOC(1 + strlen(ptr));
  if (!token) {
    pfile_log_syserr(pf, RESULT_MEMORY);
  } else {
    pfile_source_t *psrc;
    char           *fpath;
    result_t        rc;

    strcpy(token, ptr);
    psrc = pfile_source_get(pf);

    fpath = MALLOC((size_t) (1 + FILENAME_MAX));
    if (!fpath) {
      pfile_log_syserr(pf, RESULT_MEMORY);
    } else {
      ptr = 0;
      do {
        size_t      sz;
        const char *ptr_nxt; /* points to the next element */

        if (!ptr) {
          sz = 0;
          rc = RESULT_OK;
          ptr_nxt = pfile_include_path_get(pf);
        } else {
          ptr_nxt = strchr(ptr, ';');
          if (ptr_nxt) {
            sz = (size_t) (ptr_nxt - ptr);
            ptr_nxt++;
            if (!*ptr_nxt) {
              ptr_nxt = 0;
            }
          } else {
            sz = strlen(ptr);
          }
        }
        /* note: i'm not going to deal with the edge case of
                 the requested file being exactly the maximum
                 path length */
        if ((int) (sz + 1 + fname_sz) >= FILENAME_MAX) {
          pfile_log(pf, PFILE_LOG_ERR, PFILE_MSG_PATH_TOO_LONG);
          rc = RESULT_RANGE;
        } else {
          if (sz) {
            /* copy over the path */
            memcpy(fpath, ptr, sz);
            /* add a path seperator if necessary */
            if ((fpath[sz-1] != '/') && (fpath[sz-1] != '\\')) {
              fpath[sz++] = '/';
            }
          } else {
            /* no path, hence no seperator */
            fpath[0] = 0;
          }
          memcpy(fpath + sz, fname, fname_sz);
          fpath[fname_sz + sz] = 0;
        }
        ptr = ptr_nxt;
        rc = pfile_source_set(pf, fpath);
        if (RESULT_OK == rc) {
          pfile_log(pf, PFILE_LOG_DEBUG, PFILE_MSG_DBG_INCLUDE, 
            (int) strlen(fpath), fpath);
        }
      } while (ptr && (RESULT_OK != rc));
      if (RESULT_OK != rc) {
        pfile_log(pf, PFILE_LOG_ERR, PFILE_MSG_CANNOT_OPEN, fname);
      } else {
        pfile_pos_t statement_start;
        pfile_pos_t token_start;

        pfile_statement_start_get(pf, &statement_start);
        pfile_token_start_get(pf, &token_start);
        pf->vectors->pf_include_fn(pf);
        ptr = pf_token_get(pf, PF_TOKEN_CURRENT);
        if (*ptr) {
          pfile_log(pf, PFILE_LOG_ERR, "unexpected token: \"%s\"", ptr);
        }
        pfile_token_start_set(pf, &token_start);
        pfile_statement_start_set(pf, &statement_start);
        pfile_source_restore(pf, psrc);
      }
      FREE(fpath);
    }
    pf_token_set(pf, token);
    FREE(token);
  }
}

const char *pfile_include_path_get(pfile_t *pf)
{
  return pf->include_path;
}

void pfile_mips_sim_hex_set(pfile_t *pf, unsigned on)
{
  if (pf) {
    pf->mips_sim_hex = (unsigned char) (on ? 1u : 0u);
  }
}

unsigned long mips_hex_addr(const pfile_t *pf, unsigned long addr)
{
  /* physical by default (direct ipecmd programming); KSEG virtual
   * under -sim-hex (QEMU loader form) -- see mips.h / mips_hex.c */
  return (pf && pf->mips_sim_hex) ? addr : (addr & 0x1FFFFFFFUL);
}

result_t pfile_include_path_set(pfile_t *pf, const char *inc_path)
{
  size_t   sz;
  result_t rc;

  rc = RESULT_OK;
  if (pf->include_path) {
    FREE(pf->include_path);
  }
  if (inc_path) {
    sz = strlen(inc_path) + 1;
    pf->include_path = MALLOC(sz);
    if (!pf->include_path) {
      rc = RESULT_MEMORY;
    } else {
      memcpy(pf->include_path, inc_path, sz);
    }
  } else {
    pf->include_path = 0;
  }
  return rc;
}

void *pfile_vector_arg_get(const pfile_t *pf)
{
  return pf->vector_arg;
}

void pfile_vector_arg_set(pfile_t *pf, void *arg)
{
  pf->vector_arg = arg;
}

void        pfile_codegen_disable(pfile_t *pf, boolean_t disable)
{
  if (disable) {
    pf->codegen_disable++;
  } else {
    assert(pf->codegen_disable);
    if (pf->codegen_disable) {
      pf->codegen_disable--;
    }
  }
}

boolean_t   pfile_codegen_disable_get(const pfile_t *pf)
{
  return pf->codegen_disable != 0;
}

void pfile_volatile_helper_note(pfile_t *pf)
{
  if (pf) {
    pf->volatile_helper = BOOLEAN_TRUE;
  }
}

boolean_t pfile_volatile_helper_p(const pfile_t *pf)
{
  return (pf && pf->volatile_helper) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

void pfile_statement_start_set(pfile_t *pf, const pfile_pos_t *pos)
{
  if (pos) {
    pfile_source_lock(pos->src);
  }
  if (pf->statement_start.src) {
    pfile_source_release(pf->statement_start.src);
  }
  /*pf->statement_start = pf->token_start;*/
  pf->statement_start = *pos;
}

void pfile_statement_start_get(pfile_t *pf, pfile_pos_t *pos)
{
  *pos = pf->statement_start;
}

void pfile_token_start_get(pfile_t *pf, pfile_pos_t *pos)
{
  *pos = pf->token_start;
}

void pfile_token_start_set(pfile_t *pf, const pfile_pos_t *pos)
{
  pf->token_start = *pos;
}

void pfile_pos_get(pfile_t *pf, pfile_pos_t *pos)
{
  if (pf && pos) {
    pos->src = pf->src;
    pos->line = pfile_source_line_get(pf->src);
  }
}

tag_t pfile_tag_alloc(pfile_t *pf, const char *name)
{
  tag_t tag;

  if (pf->tag_idx) {
    tag = hash_find(pf->tag_idx, name);
  } else {
    for (tag = pf->tag_list;
         tag && strcmp(tag_name_get(tag), name); 
         tag = tag_link_get(tag))
      ; /* null body */
  }
  if (!tag) {
    tag = tag_alloc(name);
    if (tag) {
      tag_link_set(tag, pf->tag_list);
      pf->tag_list = tag;
      /* the key must be the tag's own copy: callers may pass transient
       * token buffers, and a rehash reading a stale key would scatter
       * the entry into the wrong bucket */
      if (pf->tag_idx && !hash_add(pf->tag_idx, tag_name_get(tag), tag)) {
        hash_free(pf->tag_idx);
        pf->tag_idx = 0;
      }
    }
  }
  return tag;
}

pfile_source_t *pfile_source_list_head_get(pfile_t *pf)
{
  return pf->src_list;
}

void pfile_stats_get(pfile_t *pf, pfile_stats_t *stats)
{
  if (pf) {
    memcpy(stats, &pf->stats, sizeof(*stats));
  } else {
    memset(stats, 0, sizeof(*stats));
  }
}

pfile_token_ct_t pfile_token_ct_get(pfile_t *pf)
{
  return pf->token_ct;
}

/* set the cmd insertion point (aka cursor) to cmd */
void pfile_cmd_cursor_set(pfile_t *pf, cmd_t cmd)
{
  pf->cmd_cursor = cmd;
}

cmd_t pfile_cmd_head_get(const pfile_t *pf)
{
  return pf->cmd_head;
}

/* Real storage size of a def under a FLAT 32-bit address space (ESP32 /
 * PIC32 linear allocators): the built-in "pointer" def carries a nominal
 * size of 2 (the PIC FSR width) which under-allocates 4-byte pointers, so
 * pfile_pointer_width_get() overrides it; recurses through arrays,
 * structures and unions so pointer members are sized correctly.  Shared
 * from esp_var.c / mips_var.c (was duplicated as esp_/mips_def_storage_sz
 * -- sizing policy must not diverge between the 32-bit back ends). */
variable_sz_t pfile_flat_def_storage_sz(pfile_t *pf, variable_def_t def)
{
  variable_def_member_t mbr;
  variable_sz_t         need;

  if (!def) {
    return 0;
  }
  switch (variable_def_type_get(def)) {
    case VARIABLE_DEF_TYPE_POINTER:
      return pfile_pointer_width_get(pf);

    case VARIABLE_DEF_TYPE_ARRAY:
      mbr = variable_def_member_get(def);
      if (mbr && (VARIABLE_CT_UNKNOWN != variable_def_member_ct_get(mbr))) {
        variable_ct_t ct;

        ct = variable_def_member_ct_get(mbr);
        need = pfile_flat_def_storage_sz(pf, variable_def_member_def_get(mbr));
        return (variable_sz_t) (ct * need);
      }
      /* Open `name[]` formals are pointers at the call boundary. */
      return pfile_pointer_width_get(pf);

    case VARIABLE_DEF_TYPE_STRUCTURE:
      need = 0;
      for (mbr = variable_def_member_get(def);
           mbr;
           mbr = variable_def_member_link_get(mbr)) {
        variable_ct_t ct;

        ct = variable_def_member_ct_get(mbr);
        if (VARIABLE_CT_UNKNOWN == ct) {
          return variable_def_sz_get(def);
        }
        need += (variable_sz_t) (ct * pfile_flat_def_storage_sz(pf,
            variable_def_member_def_get(mbr)));
      }
      return need;

    case VARIABLE_DEF_TYPE_UNION:
      need = 0;
      for (mbr = variable_def_member_get(def);
           mbr;
           mbr = variable_def_member_link_get(mbr)) {
        variable_ct_t ct;
        variable_sz_t mneed;

        ct = variable_def_member_ct_get(mbr);
        if (VARIABLE_CT_UNKNOWN == ct) {
          return variable_def_sz_get(def);
        }
        mneed = (variable_sz_t) (ct * pfile_flat_def_storage_sz(pf,
            variable_def_member_def_get(mbr)));
        if (mneed > need) {
          need = mneed;
        }
      }
      return need;

    default:
      break;
  }
  if (variable_def_flag_test(def, VARIABLE_DEF_FLAG_BIT)) {
    variable_sz_t bits;

    bits = variable_def_sz_get(def);
    return (variable_sz_t) ((bits + 7) / 8);
  }
  return variable_def_sz_get(def);
}

unsigned pfile_task_ct_get(pfile_t *pf)
{
  return (pf) ? pf->task_ct : 0;
}

/* Effective scheduler slot count: every declared task plus main's slot
 * 0, minimum 2, optionally pre-sized by the -task CLI option.  There is
 * no language pragma: `task ... end task` alone sizes the scheduler. */
unsigned pfile_task_slot_ct_get(pfile_t *pf)
{
  pfile_proc_t *proc;
  unsigned      ct;
  unsigned      tasks;

  tasks = 0;
  for (proc = pfile_proc_root_get(pf); proc; proc = pfile_proc_next(proc)) {
    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)) {
      tasks++;
    }
  }
  ct = pfile_task_ct_get(pf);
  if (ct < tasks + 1U) {
    ct = tasks + 1U;
  }
  if (ct < 2U) {
    ct = 2U;
  }
  if (ct > 256U) {
    pfile_log(pf, PFILE_LOG_ERR,
        "too many tasks (%u); the scheduler supports at most 256 slots",
        ct);
    ct = 256U;
  }
  return ct;
}

FILE *pfile_asm_file_set(pfile_t *pf, FILE *f_asm)
{
  FILE *f;

  f = pf->f_asm;
  pf->f_asm = f_asm;
  return f;
}

FILE *pfile_hex_file_set(pfile_t *pf, FILE *f_hex)
{
  FILE *f;

  f = pf->f_hex;
  pf->f_hex = f_hex;
  return f;
}

COD_directory_t *pfile_COD_dir_get(pfile_t *pf)
{
  return pf->COD_dir;
}

/* See pfile.h: pointer SLOT width, not a def's storage unit. */
variable_sz_t pfile_pointer_width_get(pfile_t *pf)
{
  return pf->vectors->pf_pointer_size_get(pf);
}

label_t pfile_exit_label_get(const pfile_t *pf)
{
  return pf->exit_label;
}

label_t pfile_exit_label_set(pfile_t *pf, label_t lbl)
{
  label_t old;

  old = pf->exit_label;
  pf->exit_label = lbl;
  return old;
}

void pfile_loader_offset_set(pfile_t *pf, ulong offset)
{
  if (pf) {
    pf->loader_offset = offset;
  }
}

ulong pfile_loader_offset_get(pfile_t *pf)
{
  return (pf) ? pf->loader_offset : 0;
}

void pfile_code_location_set(pfile_t *pf, ulong addr)
{
  if (pf) {
    pf->code_location = addr;
  }
}

ulong pfile_code_location_get(pfile_t *pf)
{
  return (pf) ? pf->code_location : 0;
}

/* Record a `pragma data` range for back ends that size RAM from the
 * device file (libpic32).  The extents are the union of all ranges;
 * 0/0 means "no pragma data seen". */
void pfile_data_range_add(pfile_t *pf, ulong lo, ulong hi)
{
  if (!pf) {
    return;
  }
  if (hi < lo) {
    ulong tmp = lo;
    lo = hi;
    hi = tmp;
  }
  if (!pf->data_high && !pf->data_low) {
    pf->data_low  = lo;
    pf->data_high = hi;
    return;
  }
  if (lo < pf->data_low) {
    pf->data_low = lo;
  }
  if (hi > pf->data_high) {
    pf->data_high = hi;
  }
}

ulong pfile_data_high_get(const pfile_t *pf)
{
  return (pf) ? pf->data_high : 0;
}

void pfile_data_remove_add(pfile_t *pf, ulong lo, ulong hi)
{
  pfile_data_range_t *tmp;
  size_t              n;
  ulong               t;

  if (!pf) {
    return;
  }
  if (hi < lo) {
    t  = lo;
    lo = hi;
    hi = t;
  }
  if (pf->data_remove_ct == pf->data_remove_alloc) {
    n = pf->data_remove_alloc ? (2U * pf->data_remove_alloc) : 8U;
    tmp = REALLOC(pf->data_remove, n * sizeof(*tmp));
    if (!tmp) {
      return;
    }
    pf->data_remove       = tmp;
    pf->data_remove_alloc = n;
  }
  pf->data_remove[pf->data_remove_ct].lo = lo;
  pf->data_remove[pf->data_remove_ct].hi = hi;
  pf->data_remove_ct++;
}

size_t pfile_data_remove_ct_get(const pfile_t *pf)
{
  return (pf) ? pf->data_remove_ct : 0;
}

boolean_t pfile_data_remove_get(const pfile_t *pf, size_t ii,
    ulong *lo, ulong *hi)
{
  if (!pf || (ii >= pf->data_remove_ct)) {
    return BOOLEAN_FALSE;
  }
  if (lo) {
    *lo = pf->data_remove[ii].lo;
  }
  if (hi) {
    *hi = pf->data_remove[ii].hi;
  }
  return BOOLEAN_TRUE;
}

const pfile_multiply_width_table_entry_t *
    pfile_multiply_width_table_entry_get(pfile_t *pf, size_t ii)
{
  return (ii < pf->multiply_ct)
    ? pf->multiply_widths + ii
    : 0;
}

