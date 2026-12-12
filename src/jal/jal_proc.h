/************************************************************
 **
 ** jal_proc.h : JAL procedure declarations
 **
 ** Copyright (c) 2004-2005, Kyle A. York
 ** All rights reserved
 **
 ** Original Author: Kyle A. York
 ** Author: Matthew Schinkel, 2026
 ** Changes: minor fork edits
 **
 ************************************************************/
#ifndef jal_proc_h__
#define jal_proc_h__

#include "../libcore/pfile.h"

typedef enum {
  JAL_PARSE_PROCEDURE,
  JAL_PARSE_FUNCTION,
  JAL_PARSE_TASK
} jal_parse_proc_type;

/*
 * Parse formal parameters after the opening `(` of a procedure, function,
 * task, or pointer signature. Consumes through the closing `)`.
 * formal_name_optional: TRUE for var pointer ( ... ) signatures — formal
 * names may be omitted (e.g. byte in); FALSE for procedures/functions/tasks.
 * Parameter variables are stored for jal_parse_procedure_common fixup and
 * must be released by the caller; pointer path in jal_vdef releases temps.
 */
void jal_parse_formal_parameter_list_after_open_paren(pfile_t *pf,
  const pfile_pos_t *statement_start,
  variable_def_t proc_def,
  jal_parse_proc_type type,
  variable_t **params,
  size_t *params_ct,
  size_t *params_alloc,
  boolean_t formal_name_optional,
  boolean_t allow_optional);

void jal_parse_procedure(pfile_t *pf, const pfile_pos_t *start);
void jal_parse_function(pfile_t *pf, const pfile_pos_t *start);
void jal_parse_return(pfile_t *pf, const pfile_pos_t *start);

#define JAL_PARSE_CALL_FLAG_NONE  0x0000
#define JAL_PARSE_CALL_FLAG_PUT   0x0001
#define JAL_PARSE_CALL_FLAG_GET   0x0002
#define JAL_PARSE_CALL_FLAG_START 0x0004

value_t jal_parse_call(pfile_t *pf, value_t val, flag_t jal_parse_call_flag);
/* static byref-view tag of VAL's type: >= 0 is the BYREF_TAG_* encoding,
 * -1 when the value has no byref encoding (record, procedure, bit scalar),
 * and JAL_VALUE_TAG_ARRAY_OTHER for an array whose element has no code */
#define JAL_VALUE_TAG_ARRAY_OTHER (-2)
int     jal_value_type_tag(value_t val);
/* `pragma target enable_cores N` in effect (1 when unset) */
unsigned jal_target_enable_cores_get(pfile_t *pf);
/* `_task_last_core[slot]` cell for `_task_core(proc())` (parse time) */
value_t  jal_task_last_core_cell_get(pfile_t *pf);
/* grow the cell to the final slot count (called after parsing) */
void     jal_task_core_finalize(pfile_t *pf);

void jal_parse_task(pfile_t *pf, const pfile_pos_t *start);
void jal_parse_start(pfile_t *pf, const pfile_pos_t *start);
void jal_parse_task_yield(pfile_t *pf, const pfile_pos_t *start);
void jal_parse_task_yield_deprecated(pfile_t *pf, const pfile_pos_t *start);
void jal_parse_task_suspend(pfile_t *pf, const pfile_pos_t *start);
void jal_parse_task_resume(pfile_t *pf, const pfile_pos_t *start);
void jal_parse_task_kill(pfile_t *pf, const pfile_pos_t *start);
void jal_parse_task_restart(pfile_t *pf, const pfile_pos_t *start);

void jal_proc_state_reset(void);

#endif /* jal_proc_h__ */

/* string-flavored clone (docs/investigations/string_clone_design_20261105.md):
 * mark the body being parsed as uncloneable (called by the include and
 * pragma parsers when they fire inside a body) */
void jal_proc_body_guard_note(pfile_t *pf);
