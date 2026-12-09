/************************************************************
 **
 ** pic_inst.h : PIC instructions declarations
 **
 ** Copyright (c) 2004-2005, Kyle A. York
 ** All rights reserved
 **
 ** Original Author: Kyle A. York
 ** Author: Matthew Schinkel, 2026
 ** Changes: minor fork edits
 **
 ************************************************************/
#ifndef pic_inst_h__
#define pic_inst_h__

#include "pic.h"

/* pic instruction generation */

/* d = W or F                */
/* f = file register         */
/* b = bit (0..7)            */
/* k = constant (0..255)     */
/* n = destination (0..2047) */
void      pic_instr_default_flag_set(pfile_t *pf, flag_t flags);
void      pic_instr_default_flag_clr(pfile_t *pf, flag_t flags);
boolean_t pic_instr_default_flag_test(pfile_t *pf, flag_t flags);
flag_t    pic_instr_default_flag_get_all(pfile_t *pf);

pic_code_t pic_instr_alloc(pfile_t *pf, label_t lbl, pic_opcode_t op);
pic_code_t pic_instr_append(pfile_t *pf, pic_opcode_t op);
pic_code_t pic_instr_append_label(pfile_t *pf, label_t lbl);
pic_code_t pic_instr_append_f_d(pfile_t *pf, pic_opcode_t op, value_t f, 
    size_t ofs, pic_opdst_t dst);
pic_code_t pic_instr_append_reg_d(pfile_t *pf, pic_opcode_t op, const char *reg,
  pic_opdst_t dst);
pic_code_t pic_instr_append_f(pfile_t *pf, pic_opcode_t op, value_t f, 
    size_t ofs);
pic_code_t pic_instr_append_reg(pfile_t *pf, pic_opcode_t op, const char *reg);
/* Load FSR0 (_fsr0l/_fsr0h) with an absolute file address on the wide
 * cores (PIC18 + 14H). ONE primitive: every indirect access goes through
 * whatever was loaded here last, so a hand-rolled copy that drifts is a
 * silent wrong-address access. The CLRF form is used for a zero byte
 * (same flags as MOVLW 0 + MOVWF, one word shorter). The classic 14-bit
 * core uses FSR + IRP and does NOT call this. */
void pic_fsr0_load_addr(pfile_t *pf, variable_base_t base);
pic_code_t pic_instr_append_f_b(pfile_t *pf, pic_opcode_t op, value_t f, 
    size_t ofs, value_t bit);
pic_code_t pic_instr_append_reg_bn(pfile_t *pf, pic_opcode_t op, 
    const char *reg, variable_const_t bit);
pic_code_t pic_instr_append_reg_flag(pfile_t *pf, pic_opcode_t op, 
    const char *reg, const char *flag);
pic_code_t pic_instr_append_f_bn(pfile_t *pf, pic_opcode_t op,
    value_t f, size_t ofs, variable_const_t n);
pic_code_t pic_instr_append_w_k(pfile_t *pf, pic_opcode_t op, 
    value_t k);
pic_code_t pic_instr_append_w_kn(pfile_t *pf, pic_opcode_t op,
    variable_const_t n);
pic_code_t pic_instr_append_n(pfile_t *pf, pic_opcode_t op, label_t dst);

const char *pic_opcode_str(pic_opcode_t op);
pic_optype_t pic_optype_get(pic_opcode_t op);
const char *pic_opdst_str(pic_opdst_t type);

boolean_t pic_opcode_is_branch_bit(pic_opcode_t op);

void pic_instr_append_daop(pfile_t *pf, value_t f, pic_opcode_t op,
    boolean_t force, size_t file_ofs);
/* Cleared when the PIC code list is reset between codegen passes. */
void pic_instr_emit_bsr_cache_reset(void);

/* Nested-skip bank repair: a code list is being discarded (forget pending
 * join labels), and a finished list is about to be optimized (attach them to
 * their skips' successors). */
void pic_instr_after_reset(pfile_t *pf);
void pic_instr_after_flush_all(pfile_t *pf);

boolean_t pic_are_variable_databits_different(pfile_t *pf, value_t a, 
    value_t b);

/* PIC18 / hybrid: annotate skip-cond + MOVLB with linear file byte for
 * pic_opt_verify_skip (same resolution as pic_code_bsr_verify_data_addr). */
void pic_instr_bank_op_linear_try_record(pfile_t *pf, pic_code_t code);

pic_opcode_t pic_value_datalo_get(pfile_t *pf, value_t val);
pic_opcode_t pic_value_datahi_get(pfile_t *pf, value_t val);

pic_code_t pic_instr_append_lfsr(pfile_t *pf, unsigned which,
    value_t val, size_t ofs);

/* True when the value operand is a direct banked file address; *paddr is the
 * full file address (same as pic_code_to_pcode's pre-mask sum for that case). */
boolean_t pic_code_bsr_verify_data_addr(pfile_t *pf, const pic_code_t code,
    unsigned long *paddr);
#endif

/* A4 teardown between compiles. */
void pic_inst_state_reset(void);
 /* pic_inst_h__ */

