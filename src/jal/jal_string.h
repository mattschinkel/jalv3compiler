/************************************************************
 **
 ** jal_string.h : dynamic string runtime helpers
 **
 ** Copyright (c) 2026, Matthew Schinkel
 ** All rights reserved
 **
 ************************************************************/
#ifndef jal_string_h__
#define jal_string_h__

#include "../libcore/operator.h"
#include "../libcore/pfile.h"

boolean_t jal_string_is_dynamic(value_t val);
/* Report (once per compile) that this target core cannot host the dynamic
 * (heap) string type.  Every string entry point calls it; on a 12-bit core
 * the diagnostic keeps codegen from running, so the user sees one error
 * instead of a page of resolver failures. */
void      jal_string_core_gate(pfile_t *pf);
/* Report (once per compile) that a run-time string operation (assignment,
 * comparison, concatenation, casts, built-ins) needs indirect addressing
 * or the const table, which a 12-bit core does not have. */
void      jal_string_core_op_gate(pfile_t *pf);
/* ragged constant string arrays: the packed text blob, the const offset
 * table and the per-element exact strings are built once at the declaration;
 * a constant index keeps the exact capacity, a runtime index reads the table
 * and yields a runtime-length view (baseofs into the blob) */
typedef struct jal_string_ragged_info_ {
  variable_t      blob;     /* packed texts; shorter elements NUL-ended */
  variable_t      table;    /* const element-offset table */
  variable_t     *elems;    /* per-element exact const strings (static) */
  size_t         *offs;     /* byte offset of each element in the blob */
  size_t          ct;       /* element count */
  size_t          entry_sz; /* offset table entry width (1, 2 or 4) */
  variable_def_t  view_def; /* max-capacity fixed-string def (runtime) */
} jal_string_ragged_info_t;
boolean_t jal_string_ragged_array_p(value_t val);
void      jal_string_ragged_register(pfile_t *pf, variable_t var,
              const jal_string_ragged_info_t *info);
value_t   jal_string_ragged_element_get(pfile_t *pf, value_t val,
              value_t index);
/* stage a ragged runtime view into a local byte array for an open-array
 * formal (the byref view of a const sub-array has no static table) */
value_t   jal_string_ragged_arg_byte_array(pfile_t *pf, value_t src);
/* Validate a `const _string_heap_size = ...` initializer BEFORE it is
 * stored in its declared type (a word constant would already be truncated
 * to 16 bits, hiding 65599 -> 63). Returns FALSE after one diagnostic and
 * marks the heap unusable for the rest of the compile. */
boolean_t jal_string_heap_size_const_check(pfile_t *pf, const char *name,
    variable_def_t def, value_t expr);
value_t   jal_string_arg_payload_ptr(pfile_t *pf, value_t str,
    value_t *len_out);
/* the string payload as a VIEW for `out`/`in out` byte-array formals: the
 * actual becomes the heap array value; the base offset is staged into a
 * compiler word the back end installs as the formal map's base word */
value_t   jal_string_arg_payload_view(pfile_t *pf, value_t str,
    value_t *len_out);
void      jal_string_note_realloc(pfile_t *pf);
/* alias-aware reallocation taint (docs/fixes/2026/fix_string_arg_view.md): growth
 * sites that know their destination record the exact string variable;
 * the propagation substitutes a callee's formals with each call's
 * actuals; the consumer asks whether a callee can move ONE given string */
void      jal_string_note_realloc_dst(pfile_t *pf, value_t dst);
void      jal_string_grow_propagate(pfile_t *pf, pfile_proc_t *caller,
    pfile_proc_t *callee, value_t *parms, size_t param_ct);
boolean_t jal_string_grow_aliases(pfile_proc_t *callee, value_t actual);
/* clone guard: the callee can move the ACTUAL through a name that is not
 * the formal being cloned (the actual variable itself, an unnamed pointer
 * target, or another formal).  The clone's formal is a handle COPY, so such
 * a move is invisible to it -- the stale handle would then be used for a
 * write (docs/fixes/fix_string_arg_clone_alias.md) */
boolean_t jal_string_grow_aliases_other(pfile_proc_t *callee,
    variable_t formal, value_t actual);
/* stores/read subscripts through open-array formals (clone-vs-view and
 * 12-bit diagnostic decisions) */
void      jal_string_formal_store_note(pfile_t *pf, variable_t var);
boolean_t jal_string_formal_stored_get(pfile_proc_t *proc, variable_t var);
void      jal_string_formal_subscript_note(pfile_t *pf, variable_t var);
boolean_t jal_string_formal_subscripted_get(pfile_proc_t *proc, variable_t var);
void      jal_string_heap_size_legacy_declared(pfile_t *pf);
/* create `_string_error` + the error constants without allocating a heap
 * (used when the user defines `_error_hook`, whose body reads the cell) */
boolean_t jal_string_error_cell_ensure(pfile_t *pf);
boolean_t jal_string_pointer_dynamic_dst_p(value_t val);
boolean_t jal_string_runtime_ensure(pfile_t *pf);
variable_def_t jal_string_dynamic_def_alloc(pfile_t *pf);
variable_def_t jal_string_const_def_alloc(pfile_t *pf);
value_t jal_string_length_value_get(pfile_t *pf, value_t val);
/* the text length (up to the first zero) of a fixed or constant string; an
 * all-constant source folds, a const-array element with a runtime index
 * scans at run time */
value_t jal_string_const_text_len_value_get(pfile_t *pf, value_t val);
value_t jal_string_arg_byte_array(pfile_t *pf, value_t src);
boolean_t jal_string_assignment_emit(pfile_t *pf, value_t dst, value_t src);
void      jal_string_handle_zero_emit(pfile_t *pf, value_t str);
boolean_t jal_string_assignment_parse_emit(pfile_t *pf, value_t dst);
boolean_t jal_string_is_fixed(value_t val);
/* heap-string subscripts: str[i] reads/writes the i-th CHARACTER */
boolean_t jal_string_subscript_value_is(value_t val);
boolean_t jal_string_subscript_split_public(pfile_t *pf, value_t elem,
    value_t *pbase, value_t *pidx);
value_t   jal_string_subscript_read_emit(pfile_t *pf, value_t elem);
boolean_t jal_string_store_outline_emit(pfile_t *pf, value_t dst,
    value_t src);
boolean_t jal_string_subscript_write_emit(pfile_t *pf, value_t dst,
    value_t src);
/* the target is the 12-bit PIC core (cached) */
boolean_t jal_string_core_is_12bit(pfile_t *pf);
/* fixed-string runtime character indexing (12-bit direct dispatch) */
boolean_t jal_string_fixed_index_p(value_t val);
boolean_t jal_string_12bit_fixed_runtime_base_p(pfile_t *pf, value_t val);
value_t   jal_string_12bit_fixed_index_read_emit(pfile_t *pf, value_t elem);
boolean_t jal_string_12bit_fixed_index_write_emit(pfile_t *pf, value_t dst,
    value_t src);
value_t   jal_string_12bit_fixed_index_read_pair_emit(pfile_t *pf,
    value_t base, value_t idx);
boolean_t jal_string_12bit_fixed_index_write_pair_emit(pfile_t *pf,
    value_t base, value_t idx, value_t src);
/* heap string, directly (`var string s`) or through a data pointer
 * (`var pointer p as var string`) */
boolean_t jal_string_pointer_is(value_t val);
boolean_t jal_string_is_source(value_t val);
/* a lexer-generated one-character string literal (`_cstrN`): a char code
 * in numeric contexts, a string when compared with another string */
boolean_t jal_string_char_literal_is(value_t val);
/* Stage a const/fixed string source into a compiler string cell
 * (`_string_chainN`) -- call-argument marshalling for literal actuals
 * into dynamic-string formals. Returns the assigned cell or
 * VALUE_NONE. */
value_t jal_string_stage_source_cell(pfile_t *pf, value_t src);
/* Stage a CONST string source into a compiler `var string*cap` cell
 * for a FIXED-string formal (string*N in s) -- literal actuals whose
 * char-count def cannot match the capacity def. Over-capacity literals
 * are a compile error. Returns the cell value or VALUE_NONE. */
value_t jal_string_stage_fixed_cell(pfile_t *pf, value_t src,
    variable_sz_t cap);
boolean_t jal_string_cast_is(const char *nm);
boolean_t jal_string_cast_hard_is(const char *nm);

/* text-cast parse: CURRENT is the cast name and ordinary symbol
 * resolution has already failed for it; only `name(` is the cast */
value_t   jal_string_cast_parse_emit(pfile_t *pf);
value_t   jal_string_concat_chain_emit(pfile_t *pf, value_t first);
/* operator-time `&`: concatenate when either operand is a string, else
 * VALUE_NONE (the numeric AND runs) */
value_t   jal_string_expr_concat_emit(pfile_t *pf, value_t left,
    value_t right);
/* declaration/initializer store: fixed destination -> fixed copy,
 * dynamic destination -> handle assign; TRUE when lowered here */
boolean_t jal_string_initializer_store_emit(pfile_t *pf, value_t dst,
    value_t src);
value_t jal_string_relation_operand_parse(pfile_t *pf);
/* silent speculative capture for the formal-relation deferral (refuses the
 * shapes that need the expression path, consuming nothing) */
value_t jal_string_relation_operand_probe(pfile_t *pf);
value_t jal_string_relation_emit(pfile_t *pf, value_t left, value_t right,
    operator_t op);
/* the semantic lowering owns the node's destination: write the comparison
 * result straight into DST (no `dst = temp` copy) */
boolean_t jal_string_relation_emit_into(pfile_t *pf, value_t dst,
    value_t left, value_t right, operator_t op);
boolean_t jal_string_builtin_is(const char *name);
value_t jal_string_builtin_parse_emit(pfile_t *pf, const char *name);
/* Expand deferred `string_heap_compact` NOPs after the pfile handle registry. */
void jal_string_heap_compact_defer_expand(pfile_t *pf);
void jal_string_error_rvalue_consumed(pfile_t *pf, int is_rvalue,
  value_t *pval);
/* End-of-parse heap-sizing diagnostic: warn when _string_heap_size is
 * below the recommendation for the const literals assigned (skipped
 * when any runtime-length assign exists; see jal_string.c). */
void jal_string_heap_sizing_report(pfile_t *pf);

/* TEARDOWN between compiles (A4): frees the string-heap-use table and
 * zeroes the module state. */
void jal_string_state_reset(void);

#endif /* jal_string_h__ */
