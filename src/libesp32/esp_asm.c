/************************************************************
 **
 ** esp_asm.c : ESP32 (Xtensa LX6) inline assembly
 **
 ** The ESP32 back end's `asm` vocabulary.  As with the PIC32 side the
 ** front end splits the statement into register / constant /
 ** `offset(base)` operands and the table below resolves it at PARSE
 ** time.  Emission is into ordinary ESP_OP_* nodes (the code list has
 ** no scheduler that could move them), except fixed words which ride
 ** ESP_OP_RAW.
 **
 ** Only 24-bit core forms are offered; the density (16-bit) forms and
 ** the windowed-ABI instructions (entry/retw/call8) are deliberately
 ** absent, so a raw block cannot corrupt a window.  Encodings are
 ** pinned against GNU as (xtensa-lx106-elf-as --no-transform) by
 ** unit-tests/test_asm_32bit_pin.sh.
 **
 ** Copyright (c) 2026, Matthew Schinkel
 ** All rights reserved
 **
 ************************************************************/
#include <string.h>
#include <stdlib.h>
#include "../libcore/pf_log.h"
#include "../libutils/mem.h"
#include "esp.h"

boolean_t esp_asm_reg_get(const char *name, unsigned *reg)
{
  unsigned long n;
  char         *end;

  if (!name || ('a' != name[0]) || !name[1]) {
    return BOOLEAN_FALSE;
  }
  n = strtoul(name + 1, &end, 10);
  if (*end || (n > 15UL)) {
    return BOOLEAN_FALSE;
  }
  if (reg) {
    *reg = (unsigned) n;
  }
  return BOOLEAN_TRUE;
}

/* mnemonic ids */
typedef enum {
  EASM_NONE = 0,
  EASM_NOP, EASM_ISYNC, EASM_RSYNC, EASM_ESYNC, EASM_DSYNC, EASM_MEMW,
  EASM_WAITI, EASM_RFE,
  EASM_JX, EASM_CALLX0,
  EASM_MOVI, EASM_RSR, EASM_WSR,
  EASM_MOVE, EASM_NEG, EASM_SSL, EASM_SSR,
  EASM_SLL, EASM_SRL, EASM_SRA,
  EASM_ADD, EASM_SUB, EASM_AND, EASM_OR, EASM_XOR,
  EASM_ADDI,
  EASM_L8UI, EASM_L16UI, EASM_L16SI, EASM_L32I,
  EASM_S8I, EASM_S16I, EASM_S32I,
  EASM_LA, EASM_J, EASM_JAL,
  EASM_BEQ, EASM_BNE, EASM_BEQZ, EASM_BNEZ,
  EASM_BSF, EASM_BCF, EASM_BTST
} esp_asm_op_t;

/* shape: r = register, i = immediate, m = `offset(base)` */
static const struct {
  const char  *name;
  esp_asm_op_t op;
  const char  *shape;
  boolean_t    optional_last;
} esp_asm_mnemonics[] = {
  {"nop",    EASM_NOP,    "",    BOOLEAN_FALSE},
  {"isync",  EASM_ISYNC,  "",    BOOLEAN_FALSE},
  {"rsync",  EASM_RSYNC,  "",    BOOLEAN_FALSE},
  {"esync",  EASM_ESYNC,  "",    BOOLEAN_FALSE},
  {"dsync",  EASM_DSYNC,  "",    BOOLEAN_FALSE},
  {"memw",   EASM_MEMW,   "",    BOOLEAN_FALSE},
  {"waiti",  EASM_WAITI,  "i",   BOOLEAN_TRUE},
  {"rfe",    EASM_RFE,    "",    BOOLEAN_FALSE},

  {"jx",     EASM_JX,     "r",   BOOLEAN_FALSE},
  {"callx0", EASM_CALLX0, "r",   BOOLEAN_FALSE},

  {"movi",   EASM_MOVI,   "ri",  BOOLEAN_FALSE},
  {"rsr",    EASM_RSR,    "ri",  BOOLEAN_FALSE},
  {"wsr",    EASM_WSR,    "ri",  BOOLEAN_FALSE},

  {"move",   EASM_MOVE,   "rr",  BOOLEAN_FALSE},
  {"neg",    EASM_NEG,    "rr",  BOOLEAN_FALSE},
  {"ssl",    EASM_SSL,    "r",   BOOLEAN_FALSE},
  {"ssr",    EASM_SSR,    "r",   BOOLEAN_FALSE},
  {"sll",    EASM_SLL,    "rr",  BOOLEAN_FALSE},
  {"srl",    EASM_SRL,    "rr",  BOOLEAN_FALSE},
  {"sra",    EASM_SRA,    "rr",  BOOLEAN_FALSE},

  {"add",    EASM_ADD,    "rrr", BOOLEAN_FALSE},
  {"sub",    EASM_SUB,    "rrr", BOOLEAN_FALSE},
  {"and",    EASM_AND,    "rrr", BOOLEAN_FALSE},
  {"or",     EASM_OR,     "rrr", BOOLEAN_FALSE},
  {"xor",    EASM_XOR,    "rrr", BOOLEAN_FALSE},
  {"addi",   EASM_ADDI,   "rri", BOOLEAN_FALSE},

  {"l8ui",   EASM_L8UI,   "rm",  BOOLEAN_FALSE},
  {"l16ui",  EASM_L16UI,  "rm",  BOOLEAN_FALSE},
  {"l16si",  EASM_L16SI,  "rm",  BOOLEAN_FALSE},
  {"l32i",   EASM_L32I,   "rm",  BOOLEAN_FALSE},
  {"s8i",    EASM_S8I,    "rm",  BOOLEAN_FALSE},
  {"s16i",   EASM_S16I,   "rm",  BOOLEAN_FALSE},
  {"s32i",   EASM_S32I,   "rm",  BOOLEAN_FALSE},

  {"la",     EASM_LA,     "ra",  BOOLEAN_FALSE},
  {"j",      EASM_J,      "b",   BOOLEAN_FALSE},
  {"jal",    EASM_JAL,    "b",   BOOLEAN_FALSE},
  {"call",   EASM_JAL,    "b",   BOOLEAN_FALSE},
  {"beq",    EASM_BEQ,    "rrb", BOOLEAN_FALSE},
  {"bne",    EASM_BNE,    "rrb", BOOLEAN_FALSE},
  {"beqz",   EASM_BEQZ,   "rb",  BOOLEAN_FALSE},
  {"bnez",   EASM_BNEZ,   "rb",  BOOLEAN_FALSE},
  {"bsf",    EASM_BSF,    "v",   BOOLEAN_FALSE},
  {"bcf",    EASM_BCF,    "v",   BOOLEAN_FALSE},
  {"btst",   EASM_BTST,   "rv",  BOOLEAN_FALSE}
};

static boolean_t esp_asm_imm_ok(pfile_t *pf, esp_asm_op_t op, long value)
{
  long lo;
  long hi;

  lo = 0;
  hi = 255;
  switch (op) {
    case EASM_MOVI:
      lo = -2048L;
      hi = 2047L;
      break;
    case EASM_WAITI:
      hi = 15;
      break;
    case EASM_ADDI:
      lo = -128L;
      hi = 127L;
      break;
    default:
      break;
  }
  if ((value < lo) || (value > hi)) {
    pfile_log(pf, PFILE_LOG_ERR, "asm immediate %ld out of range", value);
    return BOOLEAN_FALSE;
  }
  return BOOLEAN_TRUE;
}

/* load/store offset: byte offset, size-aligned, scaled for the encoding */
static boolean_t esp_asm_mem_ok(pfile_t *pf, esp_asm_op_t op, long offset,
    long *scaled)
{
  long size;
  long max;

  size = 1;
  if ((EASM_L16UI == op) || (EASM_L16SI == op) || (EASM_S16I == op)) {
    size = 2;
  } else if ((EASM_L32I == op) || (EASM_S32I == op)) {
    size = 4;
  }
  max = 255L * size;
  if ((offset < 0) || (offset > max) || ((offset % size) != 0)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "asm memory offset %ld must be a %ld-byte multiple in 0..%ld",
        offset, size, max);
    return BOOLEAN_FALSE;
  }
  *scaled = offset / size;
  return BOOLEAN_TRUE;
}

boolean_t esp_asm_parse(pfile_t *pf, const char *mnemonic,
    size_t arg_ct, const cmd_asm_arg_in_t *args, cmd_asm_raw_t *raw)
{
  size_t   ii;
  size_t   shape_ct;
  size_t   found;
  unsigned reg;

  found = (size_t) -1;
  for (ii = 0; ii < COUNT(esp_asm_mnemonics); ii++) {
    if (0 == strcmp(mnemonic, esp_asm_mnemonics[ii].name)) {
      found = ii;
      break;
    }
  }
  if (((size_t) -1) == found) {
    pfile_log(pf, PFILE_LOG_ERR,
        "unknown ESP32 assembly mnemonic '%s'", mnemonic);
    return BOOLEAN_FALSE;
  }
  shape_ct = strlen(esp_asm_mnemonics[found].shape);
  if ((arg_ct != shape_ct)
      && !(esp_asm_mnemonics[found].optional_last
        && (arg_ct + 1 == shape_ct))) {
    pfile_log(pf, PFILE_LOG_ERR,
        "'%s' expects %u operand%s", mnemonic,
        (unsigned) shape_ct, (shape_ct > 1) ? "s" : "");
    return BOOLEAN_FALSE;
  }
  memset(raw, 0, sizeof(*raw));
  raw->op = (unsigned) esp_asm_mnemonics[found].op;
  raw->ct = (unsigned) arg_ct;
  for (ii = 0; ii < arg_ct; ii++) {
    char      want;
    boolean_t form_ok;

    want    = esp_asm_mnemonics[found].shape[ii];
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
      case 'v':
        form_ok = (CMD_ASM_ARG_VAR == args[ii].kind);
        break;
      case 'm':
        form_ok = (CMD_ASM_ARG_MEM == args[ii].kind)
            || (CMD_ASM_ARG_VAR == args[ii].kind)
            || (CMD_ASM_ARG_LABEL == args[ii].kind);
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
      if (!esp_asm_reg_get(args[ii].reg, &reg)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "unknown ESP32 register '%s'", args[ii].reg);
        return BOOLEAN_FALSE;
      }
      raw->arg[ii].reg = reg;
    } else if (CMD_ASM_ARG_MEM == args[ii].kind) {
      long scaled;

      if (!esp_asm_reg_get(args[ii].base, &reg)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "unknown ESP32 base register '%s'", args[ii].base);
        return BOOLEAN_FALSE;
      }
      if (!esp_asm_mem_ok(pf, (esp_asm_op_t) raw->op,
          (long) args[ii].imm, &scaled)) {
        return BOOLEAN_FALSE;
      }
      raw->arg[ii].base = reg;
      raw->arg[ii].imm  = scaled;
    } else if (CMD_ASM_ARG_LABEL == args[ii].kind) {
      long scaled;

      raw->arg[ii].imm = (long) args[ii].imm;
      if ('m' == want) {
        if (!esp_asm_mem_ok(pf, (esp_asm_op_t) raw->op,
            (long) args[ii].imm, &scaled)) {
          return BOOLEAN_FALSE;
        }
        raw->arg[ii].imm = scaled;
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
      if ((EASM_BSF == raw->op) || (EASM_BCF == raw->op)
          || (EASM_BTST == raw->op)) {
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
      if ((EASM_S8I == raw->op) || (EASM_S16I == raw->op)
          || (EASM_S32I == raw->op)) {
        if (v && variable_is_const(v)) {
          pfile_log(pf, PFILE_LOG_ERR,
              "cannot store to the constant '%s'",
              variable_name_get(v));
          return BOOLEAN_FALSE;
        }
      }
    } else {
      raw->arg[ii].imm = (long) args[ii].imm;
      if (!esp_asm_imm_ok(pf, (esp_asm_op_t) raw->op,
          (long) args[ii].imm)) {
        return BOOLEAN_FALSE;
      }
    }
  }
  return BOOLEAN_TRUE;
}

/* the fixed 24-bit encodings (xtensa-lx106-elf-as --no-transform) */
static unsigned long esp_asm_fixed(esp_asm_op_t op, long imm)
{
  switch (op) {
    case EASM_NOP:   return 0x0020F0UL;
    case EASM_ISYNC: return 0x002000UL;
    case EASM_RSYNC: return 0x002010UL;
    case EASM_ESYNC: return 0x002020UL;
    case EASM_DSYNC: return 0x002030UL;
    case EASM_MEMW:  return 0x0020C0UL;
    case EASM_WAITI: return 0x007000UL | ((unsigned long) imm & 0xFUL);
    case EASM_RFE:   return 0x003000UL;
    default:         return 0;
  }
}

static void esp_asm_node(esp_opcode_t op, unsigned at, unsigned as, int imm)
{
  (void) esp_code_alloc(op, at, as, imm);
}

/* first a2-a7 not named in the statement (address materialization) */
static int esp_asm_scratch(const cmd_asm_raw_t *raw)
{
  unsigned r;

  for (r = ESP_REG_A2; r <= ESP_REG_A7; r++) {
    unsigned  ii;
    boolean_t used;

    used = BOOLEAN_FALSE;
    for (ii = 0; ii < raw->ct; ii++) {
      if ((CMD_ASM_ARG_REG == raw->arg[ii].kind)
          && (raw->arg[ii].reg == r)) {
        used = BOOLEAN_TRUE;
      }
    }
    if (!used) {
      return (int) r;
    }
  }
  return -1;
}

static void esp_asm_add_const(unsigned reg, long off)
{
  if (!off) {
    return;
  }
  if ((off >= -128L) && (off <= 127L)) {
    (void) esp_code_alloc(ESP_OP_ADDI, reg, reg, (int) off);
    return;
  }
  {
    unsigned scratch;

    scratch = (reg == ESP_REG_A6) ? ESP_REG_A7 : ESP_REG_A6;
    esp_emit_l32r(scratch, esp_pool_lit((unsigned long) off));
    (void) esp_code_alloc(ESP_OP_ADD, reg, reg, (int) scratch);
  }
}

void esp_asm_emit(pfile_t *pf, const cmd_t cmd, const cmd_asm_raw_t *raw)
{
  esp_asm_op_t op;
  value_t      var_val;
  label_t      lbl;

  op      = (esp_asm_op_t) raw->op;
  var_val = cmd_asm_val_get(cmd);
  lbl     = cmd_asm_lbl_get(cmd);
  switch (op) {
    case EASM_NOP:
    case EASM_ISYNC:
    case EASM_RSYNC:
    case EASM_ESYNC:
    case EASM_DSYNC:
    case EASM_MEMW:
    case EASM_WAITI:
    case EASM_RFE: {
      esp_code_t node;

      node = esp_code_alloc(ESP_OP_RAW, 0, 0, 0);
      if (node) {
        node->imm32 = esp_asm_fixed(op,
            (raw->ct > 0) ? raw->arg[0].imm : 0L);
      }
      break;
    }

    case EASM_LA:
      if (CMD_ASM_ARG_VAR == raw->arg[1].kind) {
        esp_emit_asm_address(pf, var_val, raw->arg[0].reg);
      } else if (CMD_ASM_ARG_LABEL == raw->arg[1].kind) {
        if (LABEL_NONE == lbl) {
          pfile_log(pf, PFILE_LOG_ERR, "asm: missing label operand");
          break;
        }
        esp_emit_label_addr(pf, raw->arg[0].reg, lbl);
      } else {
        pfile_log(pf, PFILE_LOG_ERR, "asm: bad la operand");
        break;
      }
      esp_asm_add_const(raw->arg[0].reg, raw->arg[1].imm);
      break;

    case EASM_J:
    case EASM_JAL:
      if (LABEL_NONE == lbl) {
        pfile_log(pf, PFILE_LOG_ERR, "asm: jump needs a label");
        break;
      }
      esp_emit_label_addr(pf, ESP_REG_A5, lbl);
      (void) esp_code_alloc((EASM_J == op) ? ESP_OP_JX : ESP_OP_CALLX0,
          0, ESP_REG_A5, 0);
      break;
    case EASM_BEQ:
    case EASM_BNE: {
      esp_code_t br;

      if (LABEL_NONE == lbl) {
        pfile_log(pf, PFILE_LOG_ERR, "asm: branch needs a label");
        break;
      }
      br = esp_code_alloc((EASM_BEQ == op) ? ESP_OP_BEQ : ESP_OP_BNE,
          raw->arg[1].reg, raw->arg[0].reg, 0);
      esp_emit_asm_branch(pf, br, lbl);
      break;
    }
    case EASM_BEQZ:
    case EASM_BNEZ: {
      esp_code_t br;

      if (LABEL_NONE == lbl) {
        pfile_log(pf, PFILE_LOG_ERR, "asm: branch needs a label");
        break;
      }
      br = esp_code_alloc((EASM_BEQZ == op) ? ESP_OP_BEQZ : ESP_OP_BNEZ,
          0, raw->arg[0].reg, 0);
      esp_emit_asm_branch(pf, br, lbl);
      break;
    }

    case EASM_BSF:
    case EASM_BCF:
      if (VALUE_NONE == var_val) {
        pfile_log(pf, PFILE_LOG_ERR, "asm: missing bit operand");
        break;
      }
      esp_asm_bit_set(pf, var_val, (EASM_BSF == op)
          ? BOOLEAN_TRUE : BOOLEAN_FALSE);
      break;
    case EASM_BTST:
      if (VALUE_NONE == var_val) {
        pfile_log(pf, PFILE_LOG_ERR, "asm: missing bit operand");
        break;
      }
      esp_asm_bit_get(pf, var_val, raw->arg[0].reg);
      break;

    case EASM_JX:
      esp_asm_node(ESP_OP_JX, 0, raw->arg[0].reg, 0);
      break;
    case EASM_CALLX0:
      esp_asm_node(ESP_OP_CALLX0, 0, raw->arg[0].reg, 0);
      break;
    case EASM_MOVI:
      esp_asm_node(ESP_OP_MOVI, raw->arg[0].reg, 0, (int) raw->arg[1].imm);
      break;
    case EASM_RSR:
      esp_asm_node(ESP_OP_RSR, raw->arg[0].reg, 0, (int) raw->arg[1].imm);
      break;
    case EASM_WSR:
      esp_asm_node(ESP_OP_WSR, raw->arg[0].reg, 0, (int) raw->arg[1].imm);
      break;

    case EASM_MOVE:
      /* `move at, as` is `or at, as, as` */
      esp_asm_node(ESP_OP_OR, raw->arg[0].reg, raw->arg[1].reg,
          (int) raw->arg[1].reg);
      break;
    case EASM_NEG:
      esp_asm_node(ESP_OP_NEG, raw->arg[0].reg, raw->arg[1].reg, 0);
      break;
    case EASM_SSL:
      esp_asm_node(ESP_OP_SSL, 0, raw->arg[0].reg, 0);
      break;
    case EASM_SSR:
      esp_asm_node(ESP_OP_SSR, 0, raw->arg[0].reg, 0);
      break;
    case EASM_SLL:
      esp_asm_node(ESP_OP_SLL, raw->arg[0].reg, raw->arg[1].reg, 0);
      break;
    case EASM_SRL:
      esp_asm_node(ESP_OP_SRL, raw->arg[0].reg, raw->arg[1].reg, 0);
      break;
    case EASM_SRA:
      esp_asm_node(ESP_OP_SRA, raw->arg[0].reg, raw->arg[1].reg, 0);
      break;

    case EASM_ADD:
      esp_asm_node(ESP_OP_ADD, raw->arg[0].reg, raw->arg[1].reg,
          (int) raw->arg[2].reg);
      break;
    case EASM_SUB:
      esp_asm_node(ESP_OP_SUB, raw->arg[0].reg, raw->arg[1].reg,
          (int) raw->arg[2].reg);
      break;
    case EASM_AND:
      esp_asm_node(ESP_OP_AND, raw->arg[0].reg, raw->arg[1].reg,
          (int) raw->arg[2].reg);
      break;
    case EASM_OR:
      esp_asm_node(ESP_OP_OR, raw->arg[0].reg, raw->arg[1].reg,
          (int) raw->arg[2].reg);
      break;
    case EASM_XOR:
      esp_asm_node(ESP_OP_XOR, raw->arg[0].reg, raw->arg[1].reg,
          (int) raw->arg[2].reg);
      break;
    case EASM_ADDI:
      esp_asm_node(ESP_OP_ADDI, raw->arg[0].reg, raw->arg[1].reg,
          (int) raw->arg[2].imm);
      break;

    case EASM_L8UI:
    case EASM_L16UI:
    case EASM_L16SI:
    case EASM_L32I:
    case EASM_S8I:
    case EASM_S16I:
    case EASM_S32I: {
      unsigned base;
      int      imm;
      esp_opcode_t eop;

      eop = ESP_OP_L8UI;
      if (EASM_L16UI == op) { eop = ESP_OP_L16UI; }
      else if (EASM_L16SI == op) { eop = ESP_OP_L16SI; }
      else if (EASM_L32I == op) { eop = ESP_OP_L32I; }
      else if (EASM_S8I == op) { eop = ESP_OP_S8I; }
      else if (EASM_S16I == op) { eop = ESP_OP_S16I; }
      else if (EASM_S32I == op) { eop = ESP_OP_S32I; }
      base = raw->arg[1].base;
      imm  = (int) raw->arg[1].imm;
      if ((CMD_ASM_ARG_VAR == raw->arg[1].kind)
          || (CMD_ASM_ARG_LABEL == raw->arg[1].kind)) {
        int scratch;

        scratch = esp_asm_scratch(raw);
        if (scratch < 0) {
          pfile_log(pf, PFILE_LOG_ERR,
              "asm: no free scratch register for the address");
          break;
        }
        if (CMD_ASM_ARG_VAR == raw->arg[1].kind) {
          esp_emit_asm_address(pf, var_val, (unsigned) scratch);
          imm = 0;
        } else {
          if (LABEL_NONE == lbl) {
            pfile_log(pf, PFILE_LOG_ERR, "asm: missing label operand");
            break;
          }
          esp_emit_label_addr(pf, (unsigned) scratch, lbl);
        }
        base = (unsigned) scratch;
      }
      esp_asm_node(eop, raw->arg[0].reg, base, imm);
      break;
    }

    default:
      pfile_log(pf, PFILE_LOG_ERR, "esp32 asm: unhandled mnemonic");
      break;
  }
}

void esp_asm_data_emit(pfile_t *pf, const cmd_t cmd)
{
  size_t sz;
  uchar *src;
  size_t off;

  sz  = cmd_asm_data_sz_get(cmd);
  src = cmd_asm_data_get(cmd);
  if (!sz || !src) {
    return;
  }
  off = 0;
  while (off < sz) {
    size_t    chunk;
    esp_code_t node;

    chunk = sz - off;
    if (chunk > 65532U) {
      chunk = 65532U;          /* multiple of 4 */
    }
    node = esp_code_alloc(ESP_OP_ASM_DATA, (int) chunk, 0, 0);
    if (!node) {
      pfile_log(pf, PFILE_LOG_ERR,
          "inline assembly data block could not be emitted");
      return;
    }
    {
      unsigned char *copy;

      copy = MALLOC(chunk);
      if (!copy) {
        pfile_log(pf, PFILE_LOG_ERR,
            "inline assembly data block could not be emitted");
        return;
      }
      memcpy(copy, src + off, chunk);
      node->cdata = copy;
      node->owned = copy;
    }
    node->enc_sz = 0;
    off += chunk;
  }
}
