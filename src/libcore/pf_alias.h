/************************************************************
 **
 ** pf_alias.h : whole-program alias/escape summary (Phase 1)
 **
 ** Copyright (c) 2026, Matthew Schinkel
 ** All rights reserved
 **
 ************************************************************/
#ifndef pf_alias_h__
#define pf_alias_h__

#include <stdio.h>

#include "pfile.h"
#include "variable.h"

/* Whole-program alias/escape summary skeleton.  Phase 1 builds the
 * per-procedure read/write variable sets over the final p-code and reuses
 * the proc->calls list for the direct call graph.  Phase 3 adds a dump-only
 * points-to probe (see below).  It changes no codegen:
 * JALV2_ALIAS_DUMP=1 prints the graph + summary + probe to stderr. */

/* Reset the per-compile table (call between compiles). */
void        pfile_alias_state_reset(void);
/* TRUE when JALV2_ALIAS_DUMP is on (checked once per compile). */
boolean_t   pfile_alias_dump_enabled(void);
/* Build the per-procedure read/write sets from pf's command list. */
void        pfile_alias_summary_build(pfile_t *pf);
/* Print the call graph + per-procedure read/write summary. */
void        pfile_alias_summary_dump(pfile_t *pf, FILE *out);

/* per-procedure query API (the later phases' consumers) */
variable_t *pfile_alias_proc_reads_get(pfile_proc_t *proc);
size_t      pfile_alias_proc_reads_ct(pfile_proc_t *proc);
variable_t *pfile_alias_proc_writes_get(pfile_proc_t *proc);
size_t      pfile_alias_proc_writes_ct(pfile_proc_t *proc);

/* Phase 2: transitive (whole-program) sets -- a proc's own reads/writes
 * plus every callee's, to a fixpoint. */
variable_t *pfile_alias_proc_reads_trans_get(pfile_proc_t *proc);
size_t      pfile_alias_proc_reads_trans_ct(pfile_proc_t *proc);
variable_t *pfile_alias_proc_writes_trans_get(pfile_proc_t *proc);
size_t      pfile_alias_proc_writes_trans_ct(pfile_proc_t *proc);

/* Phase 2: TRUE when the variable's address escapes (pointer-bound or
 * passed to an open-array/byref formal). */
boolean_t   pfile_alias_var_escaped(variable_t var);

/* Phase 3 probe (dump only): flow-insensitive may-alias points-to.
 * pfile_alias_points_to_build() collects, per pointer variable, the master
 * variables it can designate from `is` binds, address-of operands and the
 * CALL actual/formal pairs, then counts the two consumer shapes -- a store
 * through a pointer overwritten before a read, and a load through a pointer
 * after a store with no write between.  It changes no codegen and is only
 * called when JALV2_ALIAS_DUMP is on. */
void        pfile_alias_points_to_build(pfile_t *pf);
void        pfile_alias_points_to_dump(pfile_t *pf, FILE *out);

/* Phase 0 devirt probe (dump only, counts only): per-site verdicts for
 * indirect calls, with the function-value facts taken from the CALL
 * parameters.  Nothing is rewritten. */
void        pfile_alias_devirt_build(pfile_t *pf);
void        pfile_alias_devirt_dump(pfile_t *pf, FILE *out);
/* TRUE when JALV2_ALIAS_DEVIRT is on (default on; `=0` opts out): the
 * build rewrites singleton indirect calls to direct ones. */
boolean_t   pfile_alias_devirt_enabled(void);
/* TRUE when JALV2_ALIAS_DROPARG is on (default on; `=0` opts out): after
 * devirtualization the pass drops parameters that no longer have any use,
 * and E1 clears the INDIRECT flag the dropped actual kept alive. */
boolean_t   pfile_alias_droparg_enabled(void);

#endif /* pf_alias_h__ */
