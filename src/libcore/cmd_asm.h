/**********************************************************
 **
 ** cmd_asm.h : declarations for cmd_asm_t
 **
 ** Copyright (c) 2005, Kyle A. York
 ** All rights reserved
 **
 ** Original Author: Kyle A. York
 ** Author: Matthew Schinkel, 2026
 ** Changes: opcode made opaque; the classic-PIC semantics live in
 **   libpic12/pic_asmcmd.c and are registered via cmd_asm_semantics_set;
 **   the 32-bit back ends store a resolved raw instruction / goto on the
 **   same command (cmd_asm_kind_t)
 **
 ***********************************************************/
#ifndef cmd_asm_h__
#define cmd_asm_h__

#include <stdio.h>
#include "value.h"
#include "cmd.h"

/* The inline-assembly command stores the back-end's opcode vocabulary
 * OPAGUELY: libcore allocates, moves and compares it, while libpic12
 * defines it (pic_opco.h) and owns its semantics (pic_asmcmd.c,
 * registered below -- wired by jal_main like the back-end registry).
 * cmd_asm_op_t must stay wide enough for pic_opcode_t. */
typedef unsigned cmd_asm_op_t;    /* pic_opcode_t  */
typedef unsigned cmd_asm_opdst_t; /* pic_opdst_t   */

cmd_t cmd_asm_alloc(
    cmd_asm_op_t op, value_t val, size_t valofs, cmd_asm_opdst_t opdst,
    value_t n, label_t lbl, flag_t flags, size_t data_sz, uchar *data);

cmd_asm_op_t  cmd_asm_op_get(const cmd_t cmd);

value_t      cmd_asm_val_get(const cmd_t cmd);
void         cmd_asm_val_set(cmd_t cmd, value_t val);

size_t       cmd_asm_valofs_get(const cmd_t cmd);

cmd_asm_opdst_t cmd_asm_opdst_get(const cmd_t cmd);

value_t      cmd_asm_n_get(const cmd_t cmd);
void         cmd_asm_n_set(cmd_t cmd, value_t n);

label_t      cmd_asm_lbl_get(const cmd_t cmd);
void         cmd_asm_lbl_set(cmd_t cmd, label_t lbl);

boolean_t    cmd_asm_flag_test(const cmd_t cmd, flag_t flag);
flag_t       cmd_asm_flag_get_all(const cmd_t cmd);

size_t       cmd_asm_data_sz_get(const cmd_t cmd);
uchar       *cmd_asm_data_get(const cmd_t cmd);
void         cmd_asm_data_set(cmd_t cmd, size_t sz, uchar *data);

/* 32-bit back ends (PIC32 / ESP32) take their inline assembly through
 * the same IR command, but store a resolved instruction instead of a
 * classic PIC opcode.  The kind field keeps the two vocabularies apart:
 * generic libcore code (dump, use/def, successor, const analysis) only
 * ever sees the classic semantics. */
typedef enum {
  CMD_ASM_KIND_CLASSIC = 0,
  CMD_ASM_KIND_RAW,       /* one back-end instruction, operands resolved */
  CMD_ASM_KIND_GOTO,      /* transfer control to a label or the address
                           * in `val` */
  CMD_ASM_KIND_DATA       /* inline data bytes in `data` */
} cmd_asm_kind_t;

/* Input operand the front end builds for one raw statement. */
typedef enum {
  CMD_ASM_ARG_REG = 1,
  CMD_ASM_ARG_IMM,        /* constant value in `imm` */
  CMD_ASM_ARG_MEM,        /* `imm(base)` */
  CMD_ASM_ARG_VAR,        /* address of the lvalue in `value` */
  CMD_ASM_ARG_LABEL       /* code label named `reg` */
} cmd_asm_arg_kind_t;

typedef struct cmd_asm_arg_in_ {
  cmd_asm_arg_kind_t kind;
  const char        *reg;   /* REG / MEM base name, '$'-less */
  unsigned long      imm;   /* IMM value / MEM byte offset */
  const char        *base;  /* MEM base name */
  value_t            value; /* VAR: the lvalue whose address is used */
} cmd_asm_arg_in_t;

/* Resolved operand, stored on the command. */
#define CMD_ASM_RAW_ARG_MAX 3
typedef struct cmd_asm_raw_ {
  unsigned op;              /* back-end mnemonic id */
  unsigned ct;
  struct {
    unsigned kind;          /* cmd_asm_arg_kind_t */
    unsigned reg;           /* resolved register number */
    unsigned base;          /* resolved MEM base register */
    long     imm;           /* immediate / byte offset */
  } arg[CMD_ASM_RAW_ARG_MAX];
} cmd_asm_raw_t;

cmd_asm_kind_t cmd_asm_kind_get(const cmd_t cmd);
void           cmd_asm_kind_set(cmd_t cmd, cmd_asm_kind_t kind);
boolean_t      cmd_asm_raw_get(const cmd_t cmd, cmd_asm_raw_t *raw);
void           cmd_asm_raw_set(cmd_t cmd, const cmd_asm_raw_t *raw);

/* Back-end semantics for asm commands: dump rendering, use/def
 * classification, control-flow successors, and the two properties the
 * shared optimizer asks about. Registered once at startup; a NULL slot
 * is a no-op (and the predicates answer FALSE) when nothing is
 * registered. */
typedef struct cmd_asm_semantics_ {
  void               (*dump)(cmd_t cmd, FILE *dst);
  void               (*assigned_use_set)(cmd_t cmd);
  cmd_successor_rc_t (*successor_get)(cmd_t cmd, size_t ix, cmd_t *dst);
  boolean_t          (*flow_terminator_p)(cmd_asm_op_t op);
  boolean_t          (*cond_skip_p)(cmd_asm_op_t op);
  /* vocabulary values libcore needs as accessor defaults for non-asm
   * commands (PIC_OPCODE_NONE / PIC_OPDST_NONE) */
  cmd_asm_op_t        op_none;
  cmd_asm_opdst_t     opdst_none;
} cmd_asm_semantics_t;

void      cmd_asm_semantics_set(const cmd_asm_semantics_t *sem);
boolean_t cmd_asm_op_is_flow_terminator(cmd_asm_op_t op);
boolean_t cmd_asm_op_is_cond_skip(cmd_asm_op_t op);

#endif /* cmd_asm_h__ */
