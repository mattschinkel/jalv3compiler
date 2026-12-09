/************************************************************
 **
 ** cmd_asmd.h : inline assembly bits
 **
 ** Copyright (c) 2004-2005, Kyle A. York
 ** All rights reserved
 **
 ** Original Author: Kyle A. York
 ** Author: Matthew Schinkel, 2026
 ** Changes: opcode/opdst are the opaque cmd_asm types (cmd_asm.h) --
 **   no back-end header is included from libcore anymore; the command
 **   also carries the 32-bit raw instruction (kind/raw)
 **
 ************************************************************/
#ifndef cmdasmd_h__
#define cmdasmd_h__

#include "cmd_asm.h"

typedef struct cmd_asm_ {
  cmd_asm_op_t    op;
  cmd_asm_opdst_t opdst;
  value_t         val;
  size_t          valofs;
  value_t         n;
  label_t         lbl;
  flag_t          flags;
  size_t          data_sz;
  uchar          *data;
  cmd_asm_kind_t  kind;
  cmd_asm_raw_t   raw;
} cmd_asm_t;

#endif /*cmdasmd_h__ */
