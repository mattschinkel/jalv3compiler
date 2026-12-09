/************************************************************
 **
 ** mips_asm.c : PIC32 (MIPS32) inline assembly
 **
 ** The PIC32 back end's `asm` vocabulary.  The front end splits an
 ** asm statement into register / constant / `offset(base)` operands;
 ** mips_asm_parse() resolves them against the tables below at PARSE
 ** time (so an invalid statement is an error even in code the
 ** optimizer later drops) and mips_asm_emit() encodes the instruction
 ** into opaque MIPS_OP_RAW nodes.  The optimizer treats a raw node as
 ** touching every register, so nothing folds, floats or is pruned
 ** across an asm block.
 **
 ** Encodings are pinned against GNU as (mips-linux-gnu-as -march=
 ** mips32r2 -EL) by unit-tests/test_asm_32bit_pin.sh.
 **
 ** Copyright (c) 2026, Matthew Schinkel
 ** All rights reserved
 **
 ************************************************************/
#include <string.h>
#include <stdlib.h>
#include <limits.h>
#include "../libcore/pf_log.h"
#include "../libutils/mem.h"
#include "mips.h"
#include "mips_reg.h"
#include "mips_alloc.h"

static const char *const mips_asm_reg_names[32] = {
  "zero", "at", "v0", "v1", "a0", "a1", "a2", "a3",
  "t0",   "t1", "t2", "t3", "t4", "t5", "t6", "t7",
  "s0",   "s1", "s2", "s3", "s4", "s5", "s6", "s7",
  "t8",   "t9", "k0", "k1", "gp", "sp", "fp", "ra"
};

boolean_t mips_asm_reg_get(const char *name, unsigned *reg)
{
  unsigned ii;

  if (!name) {
    return BOOLEAN_FALSE;
  }
  if ((name[0] >= '0') && (name[0] <= '9')) {
    char         *end;
    unsigned long n;

    n = strtoul(name, &end, 10);
    if (*end || (n > 31UL)) {
      return BOOLEAN_FALSE;
    }
    if (reg) {
      *reg = (unsigned) n;
    }
    return BOOLEAN_TRUE;
  }
  if (0 == strcmp(name, "s8")) {
    if (reg) {
      *reg = MIPS_REG_GP + 2;      /* $s8 is $fp (30) */
    }
    return BOOLEAN_TRUE;
  }
  for (ii = 0; ii < 32; ii++) {
    if (0 == strcmp(name, mips_asm_reg_names[ii])) {
      if (reg) {
        *reg = ii;
      }
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* mnemonic ids */
typedef enum {
  MASM_NONE = 0,
  MASM_NOP, MASM_SYNC, MASM_EHB, MASM_ERET, MASM_DI, MASM_EI, MASM_WAIT,
  MASM_LI, MASM_MOVE,
  MASM_LUI, MASM_ORI, MASM_ANDI, MASM_XORI, MASM_ADDIU,
  MASM_LW, MASM_SW, MASM_LB, MASM_LBU, MASM_LH, MASM_LHU, MASM_SB, MASM_SH,
  MASM_ADDU, MASM_SUBU, MASM_AND, MASM_OR, MASM_XOR, MASM_SLT, MASM_SLTU,
  MASM_SLL, MASM_SRL, MASM_SRA, MASM_SLLV, MASM_SRLV, MASM_SRAV,
  MASM_MULT, MASM_MULTU, MASM_DIV, MASM_DIVU, MASM_MFHI, MASM_MFLO,
  MASM_MFC0, MASM_MTC0, MASM_CACHE, MASM_CLZ,
  MASM_JR, MASM_JALR, MASM_LA,
  MASM_J, MASM_JAL, MASM_BEQ, MASM_BNE, MASM_BEQZ, MASM_BNEZ,
  MASM_BSF, MASM_BCF, MASM_BTST
} mips_asm_op_t;

/* shape: r = register, i = immediate, m = `offset(base)` */
static const struct {
  const char   *name;
  mips_asm_op_t op;
  const char   *shape;
  boolean_t     optional_last;   /* last operand may be omitted */
} mips_asm_mnemonics[] = {
  {"nop",   MASM_NOP,   "",    BOOLEAN_FALSE},
  {"sync",  MASM_SYNC,  "",    BOOLEAN_FALSE},
  {"ehb",   MASM_EHB,   "",    BOOLEAN_FALSE},
  {"eret",  MASM_ERET,  "",    BOOLEAN_FALSE},
  {"di",    MASM_DI,    "",    BOOLEAN_FALSE},
  {"ei",    MASM_EI,    "",    BOOLEAN_FALSE},
  {"wait",  MASM_WAIT,  "",    BOOLEAN_FALSE},

  {"li",    MASM_LI,    "ri",  BOOLEAN_FALSE},
  {"move",  MASM_MOVE,  "rr",  BOOLEAN_FALSE},

  {"lui",   MASM_LUI,   "ri",  BOOLEAN_FALSE},
  {"lw",    MASM_LW,    "rm",  BOOLEAN_FALSE},
  {"sw",    MASM_SW,    "rm",  BOOLEAN_FALSE},
  {"lb",    MASM_LB,    "rm",  BOOLEAN_FALSE},
  {"lbu",   MASM_LBU,   "rm",  BOOLEAN_FALSE},
  {"lh",    MASM_LH,    "rm",  BOOLEAN_FALSE},
  {"lhu",   MASM_LHU,   "rm",  BOOLEAN_FALSE},
  {"sb",    MASM_SB,    "rm",  BOOLEAN_FALSE},
  {"sh",    MASM_SH,    "rm",  BOOLEAN_FALSE},
  {"ori",   MASM_ORI,   "rri", BOOLEAN_FALSE},
  {"andi",  MASM_ANDI,  "rri", BOOLEAN_FALSE},
  {"xori",  MASM_XORI,  "rri", BOOLEAN_FALSE},
  {"addiu", MASM_ADDIU, "rri", BOOLEAN_FALSE},

  {"addu",  MASM_ADDU,  "rrr", BOOLEAN_FALSE},
  {"subu",  MASM_SUBU,  "rrr", BOOLEAN_FALSE},
  {"and",   MASM_AND,   "rrr", BOOLEAN_FALSE},
  {"or",    MASM_OR,    "rrr", BOOLEAN_FALSE},
  {"xor",   MASM_XOR,   "rrr", BOOLEAN_FALSE},
  {"slt",   MASM_SLT,   "rrr", BOOLEAN_FALSE},
  {"sltu",  MASM_SLTU,  "rrr", BOOLEAN_FALSE},

  {"sll",   MASM_SLL,   "rri", BOOLEAN_FALSE},
  {"srl",   MASM_SRL,   "rri", BOOLEAN_FALSE},
  {"sra",   MASM_SRA,   "rri", BOOLEAN_FALSE},
  {"sllv",  MASM_SLLV,  "rrr", BOOLEAN_FALSE},
  {"srlv",  MASM_SRLV,  "rrr", BOOLEAN_FALSE},
  {"srav",  MASM_SRAV,  "rrr", BOOLEAN_FALSE},

  {"mult",  MASM_MULT,  "rr",  BOOLEAN_FALSE},
  {"multu", MASM_MULTU, "rr",  BOOLEAN_FALSE},
  {"div",   MASM_DIV,   "rr",  BOOLEAN_FALSE},
  {"divu",  MASM_DIVU,  "rr",  BOOLEAN_FALSE},
  {"mfhi",  MASM_MFHI,  "r",   BOOLEAN_FALSE},
  {"mflo",  MASM_MFLO,  "r",   BOOLEAN_FALSE},

  {"mfc0",  MASM_MFC0,  "rii", BOOLEAN_TRUE},
  {"mtc0",  MASM_MTC0,  "rii", BOOLEAN_TRUE},
  {"cache", MASM_CACHE, "im",  BOOLEAN_FALSE},
  {"clz",   MASM_CLZ,   "rr",  BOOLEAN_FALSE},

  {"jr",    MASM_JR,    "r",   BOOLEAN_FALSE},
  {"jalr",  MASM_JALR,  "rr",  BOOLEAN_TRUE},

  {"la",    MASM_LA,    "ra",  BOOLEAN_FALSE},
  {"j",     MASM_J,     "b",   BOOLEAN_FALSE},
  {"jal",   MASM_JAL,   "b",   BOOLEAN_FALSE},
  {"call",  MASM_JAL,   "b",   BOOLEAN_FALSE},
  {"beq",   MASM_BEQ,   "rrb", BOOLEAN_FALSE},
  {"bne",   MASM_BNE,   "rrb", BOOLEAN_FALSE},
  {"beqz",  MASM_BEQZ,  "rb",  BOOLEAN_FALSE},
  {"bnez",  MASM_BNEZ,  "rb",  BOOLEAN_FALSE},
  {"bsf",   MASM_BSF,   "v",   BOOLEAN_FALSE},
  {"bcf",   MASM_BCF,   "v",   BOOLEAN_FALSE},
  {"btst",  MASM_BTST,  "rv",  BOOLEAN_FALSE}
};

/* a constant operand's range, per mnemonic and operand position */
static boolean_t mips_asm_imm_ok(pfile_t *pf, mips_asm_op_t op,
    size_t which, long value)
{
  long lo;
  long hi;

  lo = 0;
  hi = 0xFFFF;
  switch (op) {
    case MASM_LI:
#if LONG_MAX > 2147483647L
      /* on an LP32 host `long` is already exactly 32 bits */
      if ((value < -2147483648L) || (value > 4294967295L)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "asm immediate %ld does not fit in 32 bits", value);
        return BOOLEAN_FALSE;
      }
#endif
      return BOOLEAN_TRUE;
    case MASM_ADDIU:
      lo = -32768L;
      hi = 32767L;
      break;
    case MASM_SLL:
    case MASM_SRL:
    case MASM_SRA:
      hi = 31;
      break;
    case MASM_MFC0:
    case MASM_MTC0:
      hi = (1 == which) ? 31 : 7;
      break;
    case MASM_CACHE:
      hi = 31;
      return ((value >= 0) && (value <= hi))
          ? BOOLEAN_TRUE : (pfile_log(pf, PFILE_LOG_ERR,
              "cache operation out of range 0..31"), BOOLEAN_FALSE);
    default:
      break;
  }
  if ((value < lo) || (value > hi)) {
    pfile_log(pf, PFILE_LOG_ERR, "asm immediate %ld out of range", value);
    return BOOLEAN_FALSE;
  }
  return BOOLEAN_TRUE;
}

static boolean_t mips_asm_mem_ok(pfile_t *pf, long offset)
{
  if ((offset < -32768L) || (offset > 32767L)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "asm memory offset %ld out of range -32768..32767", offset);
    return BOOLEAN_FALSE;
  }
  return BOOLEAN_TRUE;
}

boolean_t mips_asm_parse(pfile_t *pf, const char *mnemonic,
    size_t arg_ct, const cmd_asm_arg_in_t *args, cmd_asm_raw_t *raw)
{
  size_t   ii;
  size_t   shape_ct;
  size_t   found;
  unsigned reg;

  found = (size_t) -1;
  for (ii = 0; ii < COUNT(mips_asm_mnemonics); ii++) {
    if (0 == strcmp(mnemonic, mips_asm_mnemonics[ii].name)) {
      found = ii;
      break;
    }
  }
  if (((size_t) -1) == found) {
    pfile_log(pf, PFILE_LOG_ERR,
        "unknown PIC32 assembly mnemonic '%s'", mnemonic);
    return BOOLEAN_FALSE;
  }
  if (mips_micromips_enabled(pf)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "inline assembly is not supported with the microMIPS ISA");
    return BOOLEAN_FALSE;
  }
  shape_ct = strlen(mips_asm_mnemonics[found].shape);
  if ((arg_ct != shape_ct)
      && !(mips_asm_mnemonics[found].optional_last
        && (arg_ct + 1 == shape_ct))) {
    pfile_log(pf, PFILE_LOG_ERR,
        "'%s' expects %u operand%s", mnemonic,
        (unsigned) (mips_asm_mnemonics[found].optional_last
          ? shape_ct - 1 : shape_ct),
        (shape_ct > 1) ? "s" : "");
    return BOOLEAN_FALSE;
  }
  memset(raw, 0, sizeof(*raw));
  raw->op = (unsigned) mips_asm_mnemonics[found].op;
  raw->ct = (unsigned) arg_ct;
  for (ii = 0; ii < arg_ct; ii++) {
    char     want;
    boolean_t form_ok;

    want    = mips_asm_mnemonics[found].shape[ii];
    form_ok = BOOLEAN_FALSE;
    switch (want) {
      case 'r':
        form_ok = (CMD_ASM_ARG_REG == args[ii].kind);
        break;
      case 'i':
        form_ok = (CMD_ASM_ARG_IMM == args[ii].kind);
        break;
      case 'b':
        form_ok = (CMD_ASM_ARG_LABEL == args[ii].kind);
        break;
      case 'a':
        form_ok = (CMD_ASM_ARG_VAR == args[ii].kind)
            || (CMD_ASM_ARG_LABEL == args[ii].kind);
        break;
      case 'm':
        form_ok = (CMD_ASM_ARG_MEM == args[ii].kind)
            || (CMD_ASM_ARG_VAR == args[ii].kind)
            || (CMD_ASM_ARG_LABEL == args[ii].kind);
        break;
      case 'v':
        form_ok = (CMD_ASM_ARG_VAR == args[ii].kind);
        break;
      default:
        break;
    }
    if (!form_ok) {
      pfile_log(pf, PFILE_LOG_ERR,
          "'%s' operand %u has the wrong form", mnemonic, (unsigned) ii + 1);
      return BOOLEAN_FALSE;
    }
    raw->arg[ii].kind = (unsigned) args[ii].kind;
    if (CMD_ASM_ARG_REG == args[ii].kind) {
      if (!mips_asm_reg_get(args[ii].reg, &reg)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "unknown PIC32 register '%s'", args[ii].reg);
        return BOOLEAN_FALSE;
      }
      raw->arg[ii].reg = reg;
    } else if (CMD_ASM_ARG_MEM == args[ii].kind) {
      if (!mips_asm_reg_get(args[ii].base, &reg)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "unknown PIC32 base register '%s'", args[ii].base);
        return BOOLEAN_FALSE;
      }
      if (!mips_asm_mem_ok(pf, (long) args[ii].imm)) {
        return BOOLEAN_FALSE;
      }
      raw->arg[ii].base = reg;
      raw->arg[ii].imm  = (long) args[ii].imm;
    } else if (CMD_ASM_ARG_IMM == args[ii].kind) {
      raw->arg[ii].imm = (long) args[ii].imm;
      if (!mips_asm_imm_ok(pf, (mips_asm_op_t) raw->op, ii,
          (long) args[ii].imm)) {
        return BOOLEAN_FALSE;
      }
    } else if (CMD_ASM_ARG_LABEL == args[ii].kind) {
      raw->arg[ii].imm = (long) args[ii].imm;
      if (!mips_asm_mem_ok(pf, (long) args[ii].imm)) {
        return BOOLEAN_FALSE;
      }
    } else if (CMD_ASM_ARG_VAR == args[ii].kind) {
      variable_t v;
      boolean_t  is_bit;

      if (VALUE_NONE == args[ii].value) {
        pfile_log(pf, PFILE_LOG_ERR,
            "'%s' is missing its variable operand", mnemonic);
        return BOOLEAN_FALSE;
      }
      is_bit = value_is_bit(args[ii].value);
      if ((MASM_BSF == raw->op) || (MASM_BCF == raw->op)
          || (MASM_BTST == raw->op)) {
        if (!is_bit) {
          pfile_log(pf, PFILE_LOG_ERR,
              "'%s' expects a bit variable", mnemonic);
          return BOOLEAN_FALSE;
        }
      } else if (is_bit) {
        pfile_log(pf, PFILE_LOG_ERR,
            "bit operands are only supported by bsf/bcf/btst");
        return BOOLEAN_FALSE;
      }
      v = value_variable_get(args[ii].value);
      if ((MASM_SW == raw->op) || (MASM_SB == raw->op)
          || (MASM_SH == raw->op)) {
        if (v && variable_is_const(v)) {
          pfile_log(pf, PFILE_LOG_ERR,
              "cannot store to the constant '%s'",
              variable_name_get(v));
          return BOOLEAN_FALSE;
        }
      }
    }
  }
  return BOOLEAN_TRUE;
}

/* encode one instruction through the shared MIPS32 encoder */
static unsigned long mips_asm_word(mips_opcode_t op, unsigned rd,
    unsigned rs, unsigned rt, int imm)
{
  struct mips_code_ code;

  memset(&code, 0, sizeof(code));
  code.op     = op;
  code.rd     = rd;
  code.rs     = rs;
  code.rt     = rt;
  code.imm    = imm;
  code.enc_sz = MIPS_WORD_SZ;
  return mips_inst_encode(&code);
}

static unsigned mips_asm_words(const cmd_asm_raw_t *raw, unsigned long *words)
{
  unsigned ct;
  unsigned long imm;

  ct  = 1;
  imm = (unsigned long) raw->arg[0].imm;
  switch ((mips_asm_op_t) raw->op) {
    case MASM_NOP:
      words[0] = mips_asm_word(MIPS_OP_NOP, 0, 0, 0, 0);
      break;
    case MASM_SYNC:
      words[0] = mips_asm_word(MIPS_OP_SYNC, 0, 0, 0, 0);
      break;
    case MASM_EHB:
      words[0] = mips_asm_word(MIPS_OP_EHB, 0, 0, 0, 0);
      break;
    case MASM_ERET:
      words[0] = mips_asm_word(MIPS_OP_ERET, 0, 0, 0, 0);
      break;
    case MASM_DI:
      words[0] = mips_asm_word(MIPS_OP_DI, 0, 0, 0, 0);
      break;
    case MASM_EI:
      words[0] = mips_asm_word(MIPS_OP_EI, 0, 0, 0, 0);
      break;
    case MASM_WAIT:
      words[0] = mips_asm_word(MIPS_OP_WAIT, 0, 0, 0, 0);
      break;

    case MASM_LI:
      /* 32-bit immediate: addiu when the signed 16-bit immediate
       * holds it, else lui+ori */
      if (((long) raw->arg[1].imm >= -32768L)
          && ((long) raw->arg[1].imm <= 32767L)) {
        words[0] = mips_asm_word(MIPS_OP_ADDIU, 0, MIPS_REG_ZERO,
            raw->arg[0].reg, (int) raw->arg[1].imm);
      } else {
        imm = (unsigned long) raw->arg[1].imm & 0xFFFFFFFFUL;
        words[0] = mips_asm_word(MIPS_OP_LUI, 0, 0, raw->arg[0].reg,
            (int) ((imm >> 16) & 0xFFFFUL));
        words[1] = mips_asm_word(MIPS_OP_ORI, 0, raw->arg[0].reg,
            raw->arg[0].reg, (int) (imm & 0xFFFFUL));
        ct = 2;
      }
      break;
    case MASM_MOVE:
      words[0] = mips_asm_word(MIPS_OP_ADDU, raw->arg[0].reg,
          raw->arg[1].reg, MIPS_REG_ZERO, 0);
      break;

    case MASM_LUI:
      words[0] = mips_asm_word(MIPS_OP_LUI, 0, 0, raw->arg[0].reg,
          (int) raw->arg[1].imm);
      break;
    case MASM_LW:
    case MASM_SW:
    case MASM_LB:
    case MASM_LBU:
    case MASM_LH:
    case MASM_LHU:
    case MASM_SB:
    case MASM_SH: {
      mips_opcode_t op;

      op = MIPS_OP_LW;
      if (MASM_SW == raw->op)       { op = MIPS_OP_SW;  }
      else if (MASM_LB == raw->op)  { op = MIPS_OP_LB;  }
      else if (MASM_LBU == raw->op) { op = MIPS_OP_LBU; }
      else if (MASM_LH == raw->op)  { op = MIPS_OP_LH;  }
      else if (MASM_LHU == raw->op) { op = MIPS_OP_LHU; }
      else if (MASM_SB == raw->op)  { op = MIPS_OP_SB;  }
      else if (MASM_SH == raw->op)  { op = MIPS_OP_SH;  }
      words[0] = mips_asm_word(op, 0, raw->arg[1].base,
          raw->arg[0].reg, (int) raw->arg[1].imm);
      break;
    }
    case MASM_ORI:
      words[0] = mips_asm_word(MIPS_OP_ORI, 0, raw->arg[1].reg,
          raw->arg[0].reg, (int) raw->arg[2].imm);
      break;
    case MASM_ANDI:
      words[0] = mips_asm_word(MIPS_OP_ANDI, 0, raw->arg[1].reg,
          raw->arg[0].reg, (int) raw->arg[2].imm);
      break;
    case MASM_XORI:
      words[0] = mips_asm_word(MIPS_OP_XORI, 0, raw->arg[1].reg,
          raw->arg[0].reg, (int) raw->arg[2].imm);
      break;
    case MASM_ADDIU:
      words[0] = mips_asm_word(MIPS_OP_ADDIU, 0, raw->arg[1].reg,
          raw->arg[0].reg, (int) raw->arg[2].imm);
      break;

    case MASM_ADDU:
    case MASM_SUBU:
    case MASM_AND:
    case MASM_OR:
    case MASM_XOR:
    case MASM_SLT:
    case MASM_SLTU: {
      mips_opcode_t op;

      op = MIPS_OP_ADDU;
      if (MASM_SUBU == raw->op)   { op = MIPS_OP_SUBU; }
      else if (MASM_AND == raw->op)  { op = MIPS_OP_AND;  }
      else if (MASM_OR == raw->op)   { op = MIPS_OP_OR;   }
      else if (MASM_XOR == raw->op)  { op = MIPS_OP_XOR;  }
      else if (MASM_SLT == raw->op)  { op = MIPS_OP_SLT;  }
      else if (MASM_SLTU == raw->op) { op = MIPS_OP_SLTU; }
      words[0] = mips_asm_word(op, raw->arg[0].reg, raw->arg[1].reg,
          raw->arg[2].reg, 0);
      break;
    }

    case MASM_SLL:
    case MASM_SRL:
    case MASM_SRA: {
      mips_opcode_t op;

      op = MIPS_OP_SLL;
      if (MASM_SRL == raw->op) { op = MIPS_OP_SRL; }
      else if (MASM_SRA == raw->op) { op = MIPS_OP_SRA; }
      words[0] = mips_asm_word(op, raw->arg[0].reg, 0, raw->arg[1].reg,
          (int) raw->arg[2].imm);
      break;
    }
    case MASM_SLLV:
    case MASM_SRLV:
    case MASM_SRAV: {
      mips_opcode_t op;

      op = MIPS_OP_SLLV;
      if (MASM_SRLV == raw->op) { op = MIPS_OP_SRLV; }
      else if (MASM_SRAV == raw->op) { op = MIPS_OP_SRAV; }
      words[0] = mips_asm_word(op, raw->arg[0].reg, raw->arg[2].reg,
          raw->arg[1].reg, 0);
      break;
    }

    case MASM_MULT:
    case MASM_MULTU:
    case MASM_DIV:
    case MASM_DIVU: {
      mips_opcode_t op;

      op = MIPS_OP_MULT;
      if (MASM_MULTU == raw->op) { op = MIPS_OP_MULTU; }
      else if (MASM_DIV == raw->op) { op = MIPS_OP_DIV; }
      else if (MASM_DIVU == raw->op) { op = MIPS_OP_DIVU; }
      words[0] = mips_asm_word(op, 0, raw->arg[0].reg, raw->arg[1].reg, 0);
      break;
    }
    case MASM_MFHI:
      words[0] = mips_asm_word(MIPS_OP_MFHI, raw->arg[0].reg, 0, 0, 0);
      break;
    case MASM_MFLO:
      words[0] = mips_asm_word(MIPS_OP_MFLO, raw->arg[0].reg, 0, 0, 0);
      break;

    case MASM_MFC0:
    case MASM_MTC0: {
      mips_opcode_t op;

      op = (MASM_MFC0 == raw->op) ? MIPS_OP_MFC0 : MIPS_OP_MTC0;
      /* encoder: GPR in rt, CP0 register in rd, select in imm */
      words[0] = mips_asm_word(op, (unsigned) raw->arg[1].imm, 0,
          raw->arg[0].reg, (int) ((raw->ct > 2) ? raw->arg[2].imm : 0));
      break;
    }
    case MASM_CACHE:
      /* encoder: op field in rt, base in rs, offset in imm */
      words[0] = mips_asm_word(MIPS_OP_CACHE, 0, raw->arg[1].base,
          (unsigned) raw->arg[0].imm, (int) raw->arg[1].imm);
      break;
    case MASM_CLZ:
      words[0] = mips_asm_word(MIPS_OP_CLZ, raw->arg[0].reg,
          raw->arg[1].reg, 0, 0);
      break;

    case MASM_JR:
      words[0] = mips_asm_word(MIPS_OP_JR, 0, raw->arg[0].reg, 0, 0);
      break;
    case MASM_JALR:
      if (2 == raw->ct) {
        words[0] = mips_asm_word(MIPS_OP_JALR, raw->arg[0].reg,
            raw->arg[1].reg, 0, 0);
      } else {
        words[0] = mips_asm_word(MIPS_OP_JALR, 0, raw->arg[0].reg, 0, 0);
      }
      break;
    default:
      words[0] = 0;
      break;
  }
  return ct;
}

/* a memory operand that is a JAL object: materialize its address into
 * $k1 (reserved for the back end) and rewrite the operand to 0($k1) */
static boolean_t mips_asm_var_base(pfile_t *pf, const cmd_asm_raw_t *raw,
    value_t var_val, label_t lbl, cmd_asm_raw_t *work)
{
  if (CMD_ASM_ARG_VAR == raw->arg[1].kind) {
    if (VALUE_NONE == var_val) {
      pfile_log(pf, PFILE_LOG_ERR, "asm: missing variable operand");
      return BOOLEAN_FALSE;
    }
    mips_emit_asm_address(pf, var_val, MIPS_REG_K1);
  } else if (CMD_ASM_ARG_LABEL == raw->arg[1].kind) {
    if (LABEL_NONE == lbl) {
      pfile_log(pf, PFILE_LOG_ERR, "asm: missing label operand");
      return BOOLEAN_FALSE;
    }
    mips_emit_label_addr(MIPS_REG_K1, lbl);
    *work = *raw;
    work->arg[1].kind = (unsigned) CMD_ASM_ARG_MEM;
    work->arg[1].base = MIPS_REG_K1;
    work->arg[1].imm  = raw->arg[1].imm;   /* label+offset */
    return BOOLEAN_TRUE;
  } else {
    return BOOLEAN_TRUE;
  }
  *work = *raw;
  work->arg[1].kind = (unsigned) CMD_ASM_ARG_MEM;
  work->arg[1].base = MIPS_REG_K1;
  work->arg[1].imm  = 0;
  return BOOLEAN_TRUE;
}

void mips_asm_emit(pfile_t *pf, const cmd_t cmd, const cmd_asm_raw_t *raw)
{
  cmd_asm_raw_t work;
  value_t       var_val;
  label_t       lbl;
  unsigned long words[2];
  unsigned      ct;
  unsigned      ii;

  if (mips_micromips_enabled(pf)) {
    /* the pragma may follow the statement; the parse-time check then
     * could not see it */
    pfile_log(pf, PFILE_LOG_ERR,
        "inline assembly is not supported with the microMIPS ISA");
    return;
  }
  var_val = cmd_asm_val_get(cmd);
  lbl     = cmd_asm_lbl_get(cmd);
  /* every register is fair game to the block: flush dirty homes first
   * and cold the cache afterwards, so no variable is left only in a GPR
   * the user just overwrote */
  mips_alloc_region_reset();

  switch ((mips_asm_op_t) raw->op) {
    case MASM_LA:
      if (CMD_ASM_ARG_VAR == raw->arg[1].kind) {
        mips_emit_asm_address(pf, var_val, raw->arg[0].reg);
      } else if (CMD_ASM_ARG_LABEL == raw->arg[1].kind) {
        if (LABEL_NONE == lbl) {
          pfile_log(pf, PFILE_LOG_ERR, "asm: missing label operand");
          break;
        }
        mips_emit_label_addr(raw->arg[0].reg, lbl);
        if (0 != raw->arg[1].imm) {
          (void) mips_code_alloc(MIPS_OP_ADDIU, raw->arg[0].reg,
              raw->arg[0].reg, (int) raw->arg[1].imm);
        }
      } else {
        pfile_log(pf, PFILE_LOG_ERR, "asm: bad la operand");
      }
      mips_reg_cache_reset();
      return;

    case MASM_BSF:
    case MASM_BCF:
      if (VALUE_NONE == var_val) {
        pfile_log(pf, PFILE_LOG_ERR, "asm: missing bit operand");
        break;
      }
      mips_asm_bit_set(pf, var_val, (MASM_BSF == raw->op)
          ? BOOLEAN_TRUE : BOOLEAN_FALSE);
      mips_reg_cache_reset();
      return;
    case MASM_BTST:
      if (VALUE_NONE == var_val) {
        pfile_log(pf, PFILE_LOG_ERR, "asm: missing bit operand");
        break;
      }
      mips_asm_bit_get(pf, var_val, raw->arg[0].reg);
      mips_reg_cache_reset();
      return;

    case MASM_J:
      if (LABEL_NONE == lbl) {
        pfile_log(pf, PFILE_LOG_ERR, "asm: j needs a label");
        break;
      }
      (void) mips_emit_j(lbl);
      mips_reg_cache_reset();
      return;
    case MASM_JAL:
      if (LABEL_NONE == lbl) {
        pfile_log(pf, PFILE_LOG_ERR, "asm: call needs a label");
        break;
      }
      (void) mips_emit_jal(lbl);
      mips_reg_cache_reset();
      return;
    case MASM_BEQ:
    case MASM_BNE:
      if (LABEL_NONE == lbl) {
        pfile_log(pf, PFILE_LOG_ERR, "asm: branch needs a label");
        break;
      }
      (void) mips_emit_cond_branch((MASM_BEQ == raw->op) ? MIPS_OP_BEQ
          : MIPS_OP_BNE, raw->arg[0].reg, raw->arg[1].reg, lbl);
      mips_reg_cache_reset();
      return;
    case MASM_BEQZ:
    case MASM_BNEZ:
      if (LABEL_NONE == lbl) {
        pfile_log(pf, PFILE_LOG_ERR, "asm: branch needs a label");
        break;
      }
      (void) mips_emit_cond_branch((MASM_BEQZ == raw->op) ? MIPS_OP_BEQ
          : MIPS_OP_BNE, raw->arg[0].reg, MIPS_REG_ZERO, lbl);
      mips_reg_cache_reset();
      return;

    default:
      break;
  }
  work = *raw;
  if ((MASM_LW == raw->op) || (MASM_SW == raw->op)
      || (MASM_LB == raw->op) || (MASM_LBU == raw->op)
      || (MASM_LH == raw->op) || (MASM_LHU == raw->op)
      || (MASM_SB == raw->op) || (MASM_SH == raw->op)) {
    if (!mips_asm_var_base(pf, raw, var_val, lbl, &work)) {
      mips_reg_cache_reset();
      return;
    }
  }
  ct = mips_asm_words(&work, words);
  for (ii = 0; ii < ct; ii++) {
    (void) mips_code_alloc(MIPS_OP_RAW, 0, 0, (int) words[ii]);
  }
  mips_reg_cache_reset();
}

void mips_asm_goto(pfile_t *pf, const cmd_t cmd)
{
  label_t       lbl;
  value_t       val;
  unsigned long jr;

  lbl = cmd_asm_lbl_get(cmd);
  val = cmd_asm_val_get(cmd);
  mips_alloc_region_reset();
  if (LABEL_NONE != lbl) {
    /* same-image transfer: a real J node so forward labels use the
     * existing fixup pass */
    (void) mips_emit_j(lbl);
  } else {
    mips_load_value(pf, val, MIPS_REG_K0);
    jr = mips_asm_word(MIPS_OP_JR, 0, MIPS_REG_K0, 0, 0);
    (void) mips_code_alloc(MIPS_OP_RAW, 0, 0, (int) jr);
    (void) mips_code_alloc(MIPS_OP_RAW, 0, 0, 0);   /* delay slot */
  }
  mips_reg_cache_reset();
}

void mips_asm_data_emit(pfile_t *pf, const cmd_t cmd)
{
  size_t sz;
  uchar *src;

  sz  = cmd_asm_data_sz_get(cmd);
  src = cmd_asm_data_get(cmd);
  if (!sz || !src) {
    return;
  }
  /* MIPS_OP_DATA keeps its size in a 16-bit field; split a larger run
   * on 4-byte boundaries (db runs are padded, dw is 4n) */
  {
    size_t off;

    off = 0;
    while (off < sz) {
      size_t chunk;

      chunk = sz - off;
      if (chunk > 65532U) {
        chunk = 65532U;          /* multiple of 4 */
      }
      if (!mips_code_data_alloc(src + off, chunk)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "inline assembly data block could not be emitted");
        return;
      }
      off += chunk;
    }
  }
}
