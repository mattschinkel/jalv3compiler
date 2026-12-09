/************************************************************
 **
 ** pic.c : pic code generation definitions
 **
 ** Copyright (c) 2004-2007, Kyle A. York
 **               2018-2023, Rob Jansen
 ** All rights reserved
 **
 ** Original Authors: Kyle A. York, Rob Jansen
 ** Author: Matthew Schinkel, 2026
 ** Changes: fork extensions (heavy rework)
 **
 ************************************************************/
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <assert.h>

#include "../libutils/mem.h"
#include "../libcore/pfile.h"
#include "../libcore/variable.h"
#include "../libcore/cmd_asm.h"
#include "../libcore/cmd_brch.h"
#include "../libcore/cmd_op.h"
#include "../libcore/cmd_usec.h"
#include "../libcore/pf_proc.h"
#include "../libcore/task_alg.h"
#include "../libcore/pf_msg.h"
#include "../libcore/pf_cmd.h"
#include "piccolst.h"
#include "pic_access.h"
#include "pic_brop.h"
#include "picbsrop.h"
#include "picmovlpop.h"
#include "pic_daop.h"
#include "pic_inst.h"
#include "pic_msg.h"
#include "pic_op.h"
#include "pic_opfn.h"
#include "pic_stvar.h"
#include "pic_var.h"
#include "pic_stk.h"
#include "picdelay.h"
#include "pic_wopt.h"
#include "pic_emu.h"
#include "pic.h"
#include "pic12.h"
#include "pic14.h"
#include "pic14h.h"
#include "pic16.h"

#define PIC_LABEL_COLUMN_SZ 32
#define PIC_OPCODE_COLUMN_SZ 8
#define STRINGIZE2(x) #x
#define STRINGIZE(x) STRINGIZE2(x)


/*
 * Per-compile state, in ONE object (Tier-A A4; see fix_pic_state_reset.md).
 *
 * NOT here: pic_backend_registry[] further down. That is PROCESS-level
 * wiring installed once by jal_main (which backend serves which core), not
 * something a new compile resets -- zeroing it would unregister every
 * back end and every lookup would miss.
 */
typedef struct {
  variable_t v;
  ctr_t        u;
  ctr_t        a;
} pic_var_use_stash_t;

typedef struct {
  pfile_proc_t *proc;
  variable_t    bucket;
  boolean_t     used;
} pic_reentrancy_scan_t;

typedef struct pic_state_ {
  pic_target_cpu_t       target_cpu;
  unsigned               target_page_size;
  unsigned               target_bank_size;
  boolean_t              in_isr_flag;
  unsigned               code_gen_pass;
  pic_target_instr_set_t target_instr_set;
  unsigned               bitarg_ct;
  pic_code_t             code_out;
  pic_var_use_stash_t   *var_use_stash;
  size_t                 var_use_stash_n;
  size_t                 var_use_stash_alloc;
  pic_reentrancy_scan_t *reentrancy_scan;
  size_t                 reentrancy_scan_n;
  boolean_t              reentrancy_scan_valid;
  boolean_t              indirect_refused;  /* P3c: 12-bit capability said once */
  unsigned               flag;
} pic_state_t;

static pic_state_t pic_state;

/*
 * Teardown: release the two per-compile tables and zero everything so a
 * second compile in the same process starts clean (A4). The module's own
 * per-pass resets (pic_var_use_stash_reset, pic_reentrancy_scan_reset)
 * stay as they are -- they run mid-compile; this one runs between compiles.
 */
void pic_state_reset(void)
{
  if (pic_state.var_use_stash) {
    FREE(pic_state.var_use_stash);
  }
  FREE(pic_state.reentrancy_scan);
  memset(&pic_state, 0, sizeof(pic_state));
}

const char *pic_opcode_str(pic_opcode_t op)
{
  const char *ostr;

  ostr = "{unknown}";
  switch (op) {
    case PIC_OPCODE_NONE:   ostr = "{none}"; break;
    /* 12 & 14 bit instructions */
    case PIC_OPCODE_ORG:    ostr = "org";    break;
    case PIC_OPCODE_END:    ostr = "end";    break;
    case PIC_OPCODE_ADDWF:  ostr = "addwf";  break;
    case PIC_OPCODE_ANDWF:  ostr = "andwf";  break;
    case PIC_OPCODE_XORWF:  ostr = "xorwf";  break;
    case PIC_OPCODE_IORWF:  ostr = "iorwf";  break;
    case PIC_OPCODE_SUBWF:  ostr = "subwf";  break;
    case PIC_OPCODE_COMF:   ostr = "comf";   break;
    case PIC_OPCODE_DECF:   ostr = "decf";   break;
    case PIC_OPCODE_DECFSZ: ostr = "decfsz"; break;
    case PIC_OPCODE_INCF:   ostr = "incf";   break;
    case PIC_OPCODE_INCFSZ: ostr = "incfsz"; break;
    case PIC_OPCODE_RLF:    ostr = "rlf";    break;
    case PIC_OPCODE_RLCF:   ostr = "rlcf";   break;
    case PIC_OPCODE_RRF:    ostr = "rrf";    break;
    case PIC_OPCODE_RRCF:   ostr = "rrcf";   break;
    case PIC_OPCODE_MOVF:   ostr = "movf";   break;
    case PIC_OPCODE_SWAPF:  ostr = "swapf";  break;
    case PIC_OPCODE_CLRF:   ostr = "clrf";   break;
    case PIC_OPCODE_CLRW:   ostr = "clrw";   break;
    case PIC_OPCODE_MOVWF:  ostr = "movwf";  break;
    case PIC_OPCODE_NOP:    ostr = "nop";    break;
    case PIC_OPCODE_RETFIE: ostr = "retfie"; break;
    case PIC_OPCODE_RETURN: ostr = "return"; break;
    case PIC_OPCODE_SLEEP:  ostr = "sleep";  break;
    case PIC_OPCODE_CLRWDT: ostr = "clrwdt"; break;
    case PIC_OPCODE_BCF:    ostr = "bcf";    break;
    case PIC_OPCODE_BSF:    ostr = "bsf";    break;
    case PIC_OPCODE_BTFSC:  ostr = "btfsc";  break;
    case PIC_OPCODE_BTFSS:  ostr = "btfss";  break;
    case PIC_OPCODE_ADDLW:  ostr = "addlw";  break;
    case PIC_OPCODE_ANDLW:  ostr = "andlw";  break;
    case PIC_OPCODE_IORLW:  ostr = "iorlw";  break;
    case PIC_OPCODE_MOVLW:  ostr = "movlw";  break;
    case PIC_OPCODE_SUBLW:  ostr = "sublw";  break;
    case PIC_OPCODE_XORLW:  ostr = "xorlw";  break;
    case PIC_OPCODE_CALL:   ostr = "call";   break;
    case PIC_OPCODE_GOTO:   ostr = "goto";   break;
    case PIC_OPCODE_RETLW:  ostr = "retlw";  break;
    /* 16 bit instructions */
    case PIC_OPCODE_MULLW:  ostr = "mullw";  break;
    case PIC_OPCODE_ADDWFc: ostr = "addwfc"; break;
    case PIC_OPCODE_DCFSNZ: ostr = "dcsfnz"; break;
    case PIC_OPCODE_INFSNZ: ostr = "infsnz"; break;
    case PIC_OPCODE_RLNCF:  ostr = "rlncf";  break;
    case PIC_OPCODE_RRNCF:  ostr = "rrncf";  break;
    case PIC_OPCODE_SUBFWB: ostr = "subfwb"; break;
    case PIC_OPCODE_SUBWFB: ostr = "subwfb"; break;
    case PIC_OPCODE_CPFSEQ: ostr = "cpfseq"; break;
    case PIC_OPCODE_CPFSGT: ostr = "cpfsgt"; break;
    case PIC_OPCODE_CPFSLT: ostr = "cpfslt"; break;
    case PIC_OPCODE_MULWF:  ostr = "mulwf";  break;
    case PIC_OPCODE_NEGF:   ostr = "negf";   break;
    case PIC_OPCODE_SETF:   ostr = "setf";   break;
    case PIC_OPCODE_TSTFSZ: ostr = "tstfsz"; break;
    case PIC_OPCODE_BTG:    ostr = "btg";    break;
    case PIC_OPCODE_BC:     ostr = "bc";     break;
    case PIC_OPCODE_BN:     ostr = "bn";     break;
    case PIC_OPCODE_BNC:    ostr = "bnc";    break;
    case PIC_OPCODE_BNN:    ostr = "bnn";    break;
    case PIC_OPCODE_BNOV:   ostr = "bnov";   break;
    case PIC_OPCODE_BNZ:    ostr = "bnz";    break;
    case PIC_OPCODE_BOV:    ostr = "bov";    break;
    case PIC_OPCODE_BZ:     ostr = "bz";     break;
    case PIC_OPCODE_BRA:    ostr = "bra";    break;
    case PIC_OPCODE_RCALL:  ostr = "rcall";  break;
    case PIC_OPCODE_DAW:    ostr = "daw";    break;
    case PIC_OPCODE_POP:    ostr = "pop";    break;
    case PIC_OPCODE_PUSH:   ostr = "push";   break;
    case PIC_OPCODE_RESET:  ostr = "reset";  break;
    case PIC_OPCODE_LFSR:   ostr = "lfsr";   break;
    case PIC_OPCODE_MOVFF:  ostr = "movff";  break;
    case PIC_OPCODE_MOVLB:  ostr = "movlb";  break;
    case PIC_OPCODE_MOVLP:  ostr = "movlp";  break;
    case PIC_OPCODE_TBLRD:  ostr = "tblrd";  break;
    case PIC_OPCODE_TBLWT:  ostr = "tblwt";  break;
    /* macro & misc */
    case PIC_OPCODE_DATALO_SET:   ostr = "datalo_set";   break;
    case PIC_OPCODE_DATALO_CLR:   ostr = "datalo_clr";   break;
    case PIC_OPCODE_DATAHI_SET:   ostr = "datahi_set";   break;
    case PIC_OPCODE_DATAHI_CLR:   ostr = "datahi_clr";   break;
    case PIC_OPCODE_IRP_SET:      ostr = "irp_set";      break;
    case PIC_OPCODE_IRP_CLR:      ostr = "irp_clr";      break;
    case PIC_OPCODE_BRANCHLO_SET: ostr = "branchlo_set"; break;
    case PIC_OPCODE_BRANCHLO_CLR: ostr = "branchlo_clr"; break;
    case PIC_OPCODE_BRANCHLO_NOP: ostr = "branchlo_nop"; break;
    case PIC_OPCODE_BRANCHHI_SET: ostr = "branchhi_set"; break;
    case PIC_OPCODE_BRANCHHI_CLR: ostr = "branchhi_clr"; break;
    case PIC_OPCODE_BRANCHHI_NOP: ostr = "branchhi_nop"; break;
    case PIC_OPCODE_MOVLP_NOP:    ostr = "movlp_nop";    break;
    case PIC_OPCODE_OPTION:       ostr = "option";       break;
    case PIC_OPCODE_TRIS:         ostr = "tris";         break;
    case PIC_OPCODE_DB:           ostr = "db";           break;
  }
  return ostr;
}

pic_optype_t pic_optype_get(pic_opcode_t op)
{
  pic_optype_t type;

  type = PIC_OPTYPE_NONE;
  switch (op) {
    case PIC_OPCODE_NONE:
    case PIC_OPCODE_ORG:
    case PIC_OPCODE_END:
    case PIC_OPCODE_CLRW:
    case PIC_OPCODE_NOP:
    case PIC_OPCODE_RETFIE:
    case PIC_OPCODE_RETURN:
    case PIC_OPCODE_SLEEP:
    case PIC_OPCODE_CLRWDT:
    case PIC_OPCODE_OPTION:
    case PIC_OPCODE_DB:
    case PIC_OPCODE_POP:
    case PIC_OPCODE_PUSH:
    case PIC_OPCODE_RESET:
    case PIC_OPCODE_DAW:
      type = PIC_OPTYPE_NONE;
      break;
    case PIC_OPCODE_CLRF:
    case PIC_OPCODE_MOVWF:
    case PIC_OPCODE_DATALO_SET:
    case PIC_OPCODE_DATALO_CLR:
    case PIC_OPCODE_DATAHI_SET:
    case PIC_OPCODE_DATAHI_CLR:
    case PIC_OPCODE_IRP_SET:
    case PIC_OPCODE_IRP_CLR:
    case PIC_OPCODE_CPFSEQ:
    case PIC_OPCODE_CPFSGT:
    case PIC_OPCODE_CPFSLT:
    case PIC_OPCODE_MULWF:
    case PIC_OPCODE_NEGF:
    case PIC_OPCODE_SETF:
    case PIC_OPCODE_TSTFSZ:
      type = PIC_OPTYPE_F;
      break;
    case PIC_OPCODE_ADDWF:
    case PIC_OPCODE_ANDWF:
    case PIC_OPCODE_XORWF:
    case PIC_OPCODE_IORWF:
    case PIC_OPCODE_SUBWF:
    case PIC_OPCODE_COMF:
    case PIC_OPCODE_DECF:
    case PIC_OPCODE_DECFSZ:
    case PIC_OPCODE_INCF:
    case PIC_OPCODE_INCFSZ:
    case PIC_OPCODE_RLF:
    case PIC_OPCODE_RLCF:
    case PIC_OPCODE_RRF:
    case PIC_OPCODE_RRCF:
    case PIC_OPCODE_MOVF:
    case PIC_OPCODE_SWAPF:
    case PIC_OPCODE_DCFSNZ:
    case PIC_OPCODE_INFSNZ:
    case PIC_OPCODE_ADDWFc:
    case PIC_OPCODE_RLNCF:
    case PIC_OPCODE_RRNCF:
    case PIC_OPCODE_SUBFWB:
    case PIC_OPCODE_SUBWFB:
      type = PIC_OPTYPE_F_D;
      break;
    case PIC_OPCODE_BCF:
    case PIC_OPCODE_BSF:
    case PIC_OPCODE_BTFSC:
    case PIC_OPCODE_BTFSS:
    case PIC_OPCODE_BTG:
      type = PIC_OPTYPE_F_B;
      break;
    case PIC_OPCODE_ADDLW:
    case PIC_OPCODE_ANDLW:
    case PIC_OPCODE_IORLW:
    case PIC_OPCODE_MOVLW:
    case PIC_OPCODE_SUBLW:
    case PIC_OPCODE_XORLW:
    case PIC_OPCODE_RETLW:
    case PIC_OPCODE_TRIS:
    case PIC_OPCODE_MULLW:
    case PIC_OPCODE_TBLRD:
    case PIC_OPCODE_TBLWT:
      type = PIC_OPTYPE_N;
      break;
    case PIC_OPCODE_CALL:
    case PIC_OPCODE_GOTO:
    case PIC_OPCODE_BC:
    case PIC_OPCODE_BN:
    case PIC_OPCODE_BNC:
    case PIC_OPCODE_BNN:
    case PIC_OPCODE_BNOV:
    case PIC_OPCODE_BNZ:
    case PIC_OPCODE_BOV:
    case PIC_OPCODE_BZ:
    case PIC_OPCODE_BRA:
    case PIC_OPCODE_RCALL:

    case PIC_OPCODE_BRANCHLO_SET:
    case PIC_OPCODE_BRANCHLO_CLR:
    case PIC_OPCODE_BRANCHLO_NOP:
    case PIC_OPCODE_BRANCHHI_SET:
    case PIC_OPCODE_BRANCHHI_CLR:
    case PIC_OPCODE_BRANCHHI_NOP:
      type = PIC_OPTYPE_K;
      break;
    case PIC_OPCODE_LFSR:
    case PIC_OPCODE_MOVFF:
    case PIC_OPCODE_MOVLB:
    case PIC_OPCODE_MOVLP:
    case PIC_OPCODE_MOVLP_NOP:
      type = PIC_OPTYPE_NONE;
      break;
  }
  return type;
}

const char *pic_opdst_str(pic_opdst_t type)
{
  const char *str;

  str = "{none}";
  switch (type) {
    case PIC_OPDST_NONE: break;
    case PIC_OPDST_W:    str = "w"; break;
    case PIC_OPDST_F:    str = "f"; break;
  }
  return str;
}


/************************************************************
 **
 ** utility functions
 **
 ************************************************************/

label_t pic_label_find(pfile_t *pf, const char *name, boolean_t alloc)
{
  label_t lbl;

  lbl = pfile_label_find(pf, PFILE_LOG_NONE, name);
  if (!lbl && alloc) {
    lbl = pfile_label_alloc(pf, name);
  }
  return lbl;
}

value_t pic_value_find_or_alloc(pfile_t *pf, const char *name,
  variable_def_type_t type, variable_sz_t sz)
{
  value_t val;

  val = pfile_value_find(pf, PFILE_LOG_NONE, name);
  if (!val) {
    variable_def_t def;

    def = variable_def_alloc(0, type, VARIABLE_DEF_FLAG_NONE, sz);
    (void) pfile_value_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL,
      name, def, &val);
  }
  return val;
}

/* return the parameter number that will be passed in W
 * flag = VARIABLE_FLAG_IN or VARIABLE_FLAG_OUT
 */
#define PIC_PROC_W_PARAM_NONE ((size_t) -1)

size_t pic_proc_w_param_get(pfile_t *pf, const pfile_proc_t *proc,
    flag_t flag)
{
  size_t ii;

  if (((VARIABLE_DEF_FLAG_IN == flag)
    && (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INDIRECT)
      || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)))
      || ((VARIABLE_DEF_FLAG_OUT == flag)
        && pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT))
      || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)
      || pic_is_12bit(pf)
      || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_NOSTACK)) {
    /* a function that is called indirectly *never* gets a parameter
     * passed in W, likewise a re-entrant function cannot ever return
     * a value in W */
    ii = PIC_PROC_W_PARAM_NONE;
  } else {
    for (ii = 0; ii < pfile_proc_param_ct_get(proc); ii++) {
      value_t val;

      val = pfile_proc_param_get(proc, ii);
      if (value_dflag_test(val, flag)
          && (1 == value_sz_get(val))
          && !value_dflag_test(val, VARIABLE_DEF_FLAG_BIT)
          && !variable_is_const(value_variable_get(val))
          /*&& !value_is_const(val)
          && value_variable_get(val)*/) {
        break;
      }
    }
  }
  if (ii == pfile_proc_param_ct_get(proc)) {
    ii = PIC_PROC_W_PARAM_NONE;
  }

  return ii;
}

/* move a one-byte value in val to W */
void pic_value_move_to_w(pfile_t *pf, value_t val)
{
  pic_op(pf, OPERATOR_ASSIGN, VALUE_NONE, val, VALUE_NONE);
}

/*
 * start a new task
 *    FOR task_ct USING task_idx loop
 *      IF !task_list[task_idx] THEN
 *        task_list[task_idx] = val
 *        RETURN
 *      END IF
 *    END LOOP
 */
static const task_alg_ops_t pic_task_alg_ops;   /* fwd */
static void pic_task_yield(pfile_t *pf);        /* fwd (defined below) */

value_t pic_task_list_val(pfile_t *pf)
{
  value_t list;

  list = task_alg_list_get(pf, &pic_task_alg_ops,
      (unsigned) pic_pointer_size_get(pf));
  /* The yield dispatcher walks the list with 8-bit FSR arithmetic
   * (ADDWF/DECF fsr0l, no carry into FSR0H / the 14-bit IRP bank), so
   * the whole scan excursion must stay inside one 256-byte bank:
   * worst excursion is base + psz*(ct + ct) + psz (wrap reload + scan
   * down). Bases are final from pass 1; error loudly instead of
   * dispatching to wrapped addresses (silent jump-to-nowhere). */
  {
    variable_base_t base;

    base = list ? variable_base_real_get(value_variable_get(list), 0)
        : VARIABLE_BASE_UNKNOWN;
    if ((VARIABLE_BASE_UNKNOWN != base)
        && (base
          + (variable_base_t) pic_pointer_size_get(pf)
            * (2U * pfile_task_slot_ct_get(pf) + 1U)
          > 256UL)) {
      pfile_log(pf, PFILE_LOG_ERR,
          "_task_list at %lu does not fit one 256-byte FSR bank for %u "
          "slots (classic task dispatcher limit)",
          (unsigned long) base, pfile_task_slot_ct_get(pf));
    }
  }
  return list;
}

value_t pic_task_paused_val(pfile_t *pf)
{
  return task_alg_paused_get(pf, &pic_task_alg_ops);
}

value_t pic_task_active_val(pfile_t *pf)
{
  return task_alg_active_get(pf, &pic_task_alg_ops);
}

/* pass-1 variable allocation places lazily created globals; nothing to
 * do at creation time (the 32-bit targets place immediately) */
static void pic_task_value_ensure(pfile_t *pf, value_t val)
{
  UNUSED(pf);
  UNUSED(val);
}

/* _task_list[slot] = <entry label address>: MOVLW (label fixup) per
 * pointer byte, stored directly -- static slots replaced the old
 * scan-for-an-empty-slot helper */
static void pic_task_entry_store(pfile_t *pf, value_t prval, unsigned slot)
{
  value_t       task_list;
  label_t       lbl;
  pic_code_t    code;
  variable_sz_t ii;
  variable_sz_t psz;

  task_list = pic_task_list_val(pf);
  lbl       = pfile_proc_label_get(value_proc_get(prval));
  psz       = pic_pointer_size_get(pf);
  for (ii = 0; ii < psz; ii++) {
    code = pic_instr_append_f_d(pf, PIC_OPCODE_MOVLW, prval, ii,
        PIC_OPDST_W);
    pic_code_brdst_set(code, lbl);
    pic_code_value_set(code, VALUE_NONE);
    (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, task_list,
        (variable_sz_t) (slot * psz) + ii);
  }
}

/* _task_list[slot] = 0 (remove from scheduling) */
static void pic_task_entry_clear(pfile_t *pf, unsigned slot)
{
  value_t       task_list;
  variable_sz_t ii;
  variable_sz_t psz;

  task_list = pic_task_list_val(pf);
  psz       = pic_pointer_size_get(pf);
  for (ii = 0; ii < psz; ii++) {
    (void) pic_instr_append_f(pf, PIC_OPCODE_CLRF, task_list,
        (variable_sz_t) (slot * psz) + ii);
  }
}

/* _task_paused[slot] = val */
static void pic_task_flag_store(pfile_t *pf, unsigned slot, int val)
{
  value_t paused = pic_task_paused_val(pf);

  (void) pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW,
      (variable_const_t) val);
  (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, paused,
      (variable_sz_t) slot);
}

/* restart-self: re-enter the body from the top */
static void pic_task_jump_entry(pfile_t *pf, value_t prval)
{
  (void) pic_instr_append_n(pf, PIC_OPCODE_GOTO,
      pfile_proc_label_get(value_proc_get(prval)));
}

/* self-kill: the suicide helper zeroes the resume cell and yields away */
static void pic_task_emit_suicide(pfile_t *pf)
{
  label_t lbl;

  lbl = pic_label_find(pf, PIC_LABEL_TASK_SUICIDE, BOOLEAN_TRUE);
  (void) pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl);
  label_release(lbl);
}

static const task_alg_ops_t pic_task_alg_ops = {
  pic_task_value_ensure,
  pic_task_entry_store,
  pic_task_entry_clear,
  pic_task_flag_store,
  pic_task_jump_entry,
  pic_task_yield,
  pic_task_emit_suicide,
  0                         /* affinity_store: single-core */
};

/* the four task-control statements. Semantics mirror task_alg's
 * emitters (the 32-bit kernels route through cmd_t; the classic branch
 * path carries proc/value directly, so the policy is spelled out here
 * against the same ops primitives). */
static void pic_task_control(pfile_t *pf, cmd_branchtype_t brtype,
    value_t prval, value_t self)
{
  unsigned slot;

  slot = task_alg_slot_of(pf, value_proc_get(prval));
  switch (brtype) {
    case CMD_BRANCHTYPE_TASK_SUSPEND:
      pic_task_flag_store(pf, slot, 1);
      if (self && value_is_const(self) && value_const_get(self)) {
        /* park THIS task: flag gates our dispatch from the next yield */
        pic_task_yield(pf);
      }
      break;
    case CMD_BRANCHTYPE_TASK_RESUME:
      pic_task_flag_store(pf, slot, 0);
      break;
    case CMD_BRANCHTYPE_TASK_KILL:
      if (self && value_is_const(self) && value_const_get(self)) {
        pic_task_emit_suicide(pf);
      } else {
        pic_task_entry_clear(pf, slot);
      }
      break;
    case CMD_BRANCHTYPE_TASK_RESTART:
      if (self && value_is_const(self) && value_const_get(self)) {
        pic_task_jump_entry(pf, prval);
      } else {
        pic_task_entry_store(pf, prval, slot);
        pic_task_flag_store(pf, slot, 0);
      }
      break;
    default:
      break;
  }
}

static void pic_task_start(pfile_t *pf, value_t prval)
{
  unsigned slot;

  slot = task_alg_slot_of(pf, value_proc_get(prval));
  pic_task_entry_store(pf, prval, slot);
  pic_task_flag_store(pf, slot, 0);
}

/* Tail return optimization uses CMD_BRANCHTYPE_GOTO with a procedure
 * (goto callee label instead of call). Same parameter setup as call.
 * Do not tail-call `regression_checkpoint`: gpsim matches CALL/RETURN
 * depth to `v__check_step`. */
static boolean_t pic_branch_use_tail_goto(cmd_branchtype_t brtype,
    const pfile_proc_t *proc)
{
  const char *tag;

  if (CMD_BRANCHTYPE_GOTO != brtype || !proc
      || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)
      || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_NOSTACK)
      || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)
      || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INDIRECT)) {
    return BOOLEAN_FALSE;
  }
  tag = pfile_proc_tag_get(proc);
  if (tag && strstr(tag, "regression_checkpoint")) {
    return BOOLEAN_FALSE;
  }
  return BOOLEAN_TRUE;
}

/* Every open-array formal of `proc` keeps its baked chunk map: a call site
 * that cannot resolve this callee (function pointer) or that stages every
 * argument through the indirect parameter block (reentrant) has no way to hand
 * the callee a per-call layout, and a stale map is worse than the baked one. */
static void pic_openarray_formals_block(pfile_proc_t *proc)
{
  size_t ii;

  for (ii = 0; ii < pfile_proc_param_ct_get(proc); ii++) {
    value_t fval;

    fval = pfile_proc_param_get(proc, ii);
    if (fval && (VARIABLE_DEF_TYPE_POINTER == value_type_get(fval))) {
      pic_var_openarray_formal_block(value_variable_get(fval));
    }
  }
}

/* RUNTIME CHUNK MAP STORE (2026-11-02; per-formal map 2026-11-03).
 *
 * An open-array formal's subscripts walk a chunk map.  A callee body is
 * emitted once and serves every call site, so a formal fed two different
 * layouts cannot have either one baked in -- the first call site's map won
 * and the second call addressed the first buffer's memory (a 16F1825 program
 * filling two 150-byte arrays through one `byte in data[]` wrote the second
 * fill through the first call's chunk bases; gpsim: big_a[0]=100, big_b[0]=0).
 * Strings hit the same defect and got a runtime map
 * (docs/fixes/2026/fix_openarray_formal_chunk_map.md); this is the USER-array half
 * (docs/fixes/2026/fix_openarray_user_array_percall.md).
 *
 * A formal that needs per-call addressing owns a map buffer
 * (pic_var_openarray_formal_map_get); every call site of that formal writes
 * ITS actual's layout into it here, immediately before the CALL.  The writes
 * are immediate MOVLW/MOVWF pairs, not staged values, so nothing the caller
 * has already staged in W can be disturbed (the chunk-walk emitter learned
 * that the hard way).
 *
 * Layout: [count][base lo, base hi, span]...
 *
 * Emitted only for a formal that got a map (i.e. one fed two or more
 * different layouts), so a program whose buffers share one layout pays
 * nothing and its generated code is unchanged. */
static void pic_chunk_desc_store(pfile_t *pf, cmd_t call_cmd,
    value_t formal, value_t actual)
{
  variable_t      av;
  variable_t      fv;
  variable_t      mapv;
  value_t         mapval;
  variable_ct_t   ct;
  variable_ct_t   ii;
  variable_sz_t   sz[PIC_CHUNK_MAP_MAX];
  variable_base_t base[PIC_CHUNK_MAP_MAX];
  cmd_branch_pair_t *cpair;

  if (!formal || !actual) {
    return;
  }
  fv = value_variable_get(formal);
  if (!fv) {
    return;
  }
  mapv = pic_var_openarray_formal_map_get(fv);
  if (!mapv || (VARIABLE_NONE == mapv)) {
    /* the callee addresses this formal linearly (or with its baked layout),
     * so there is nothing to hand over -- EXCEPT a CLASSIC-core string
     * view: its payload base cannot ride a map (no runtime-map walk
     * exists), so hand it to the formal's per-formal cell instead (a
     * plain register copy from this site's staged base; nothing the
     * caller staged in W is disturbed) */
    if (pic_var_openarray_formal_strview_fed(fv)) {
      variable_t cell;
      variable_t src;

      cell = pic_var_strview_formal_base_get(fv);
      src  = pic_var_strview_site_get(actual);
      if ((VARIABLE_NONE != cell) && (VARIABLE_NONE != src)) {
        value_t cval;
        value_t sval;

        cval = value_alloc(cell);
        sval = value_alloc(src);
        if (cval && sval) {
          pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, sval, 0, PIC_OPDST_W);
          pic_instr_append_f(pf, PIC_OPCODE_MOVWF, cval, 0);
          pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, sval, 1, PIC_OPDST_W);
          pic_instr_append_f(pf, PIC_OPCODE_MOVWF, cval, 1);
        }
        if (cval) {
          value_release(cval);
        }
        if (sval) {
          value_release(sval);
        }
      }
    }
    return;
  }
  av = value_variable_get(actual);
  if (!av || (VARIABLE_NONE == av)) {
    return;
  }
  /* U3: the pair is attached to THIS call, so the store reads it directly
   * instead of looking it up in a compiler-wide registry by (actual,
   * formal). */
  cpair = cmd_brpair_find(call_cmd, av, fv);
  {
    variable_t    chain_src;
    variable_sz_t chain_sz;

    chain_src = cpair ? cpair->chain_src : VARIABLE_NONE;
    chain_sz  = cpair ? cpair->chain_sz : 0;
    if (cpair
        && (cpair->flags & CMD_BRANCH_PAIR_FLAG_PASSON)
        && (VARIABLE_NONE != chain_src)) {
      /* PASS-ON: hand the source formal's ACTIVE map over byte for byte.
       * Both maps are compiler-owned globals placed after the final
       * placement, so this is a plain register copy (unrolled: the size is a
       * compile-time constant) -- no index, no flags, nothing the caller has
       * staged in W can be disturbed. */
      value_t srcval;
      value_t dstval;
      size_t  bi;

      if ((VARIABLE_BASE_UNKNOWN == variable_base_get(chain_src, 0))
          || (VARIABLE_BASE_UNKNOWN == variable_base_get(mapv, 0))) {
        pfile_log(pf, PFILE_LOG_ERR,
            "the runtime chunk map of open-array formal '%s' has no address",
            variable_name_get(fv) ? variable_name_get(fv) : "?");
        return;
      }
      srcval = value_alloc(chain_src);
      dstval = value_alloc(mapv);
      if (srcval && dstval) {
        for (bi = 0; bi < chain_sz; bi++) {
          pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, srcval, bi, PIC_OPDST_W);
          pic_instr_append_f(pf, PIC_OPCODE_MOVWF, dstval, bi);
        }
      }
      if (srcval) {
        value_release(srcval);
      }
      if (dstval) {
        value_release(dstval);
      }
      return;
    }
  }
  if (!value_is_array(actual)) {
    /* a non-array actual with no chain to copy: nothing to hand over */
    return;
  }
  if (!cpair || (cpair->chunk_ct < 1)
      || (cpair->chunk_ct > PIC_CHUNK_MAP_MAX)) {
    /* the layout was captured after placement
     * (pic_var_chunk_prepare_emit); a miss here means the call site is not
     * one of the recorded pairs -- hand over a linear layout from the
     * actual's own placement so the callee never walks a stale map */
    ct      = 1;
    base[0] = value_base_get(actual);
    if (VARIABLE_BASE_UNKNOWN == base[0]) {
      base[0] = variable_base_get(av, 0);
    }
    sz[0]   = pic_variable_def_storage_need_get(pf, variable_def_get(av), 0);
  } else {
    ct = cpair->chunk_ct;
    for (ii = 0; ii < ct; ii++) {
      sz[ii]   = cpair->chunk_sz[ii];
      base[ii] = cpair->chunk_base[ii];
    }
  }
  if (ct > PIC_CHUNK_MAP_MAX) {
    pfile_log(pf, PFILE_LOG_ERR,
        "the runtime chunk map holds %u chunks but '%s' is split into %u; "
        "reduce the buffer (e.g. _string_heap_size) so it needs fewer RAM "
        "bank pieces",
        (unsigned) PIC_CHUNK_MAP_MAX,
        variable_name_get(av) ? variable_name_get(av) : "?", (unsigned) ct);
    return;
  }
  if (VARIABLE_BASE_UNKNOWN == variable_base_get(mapv, 0)) {
    /* the map is placed by pic_var_chunk_prepare_emit before any body is
     * emitted; a miss here would emit a garbage address */
    pfile_log(pf, PFILE_LOG_ERR,
        "the runtime chunk map of open-array formal '%s' has no address",
        variable_name_get(fv) ? variable_name_get(fv) : "?");
    return;
  }
  mapval = value_alloc(mapv);
  if (!mapval) {
    return;
  }
  /* string-view maps carry a 2-byte BASE WORD after the count: the payload
   * offset staged at run time for a string actual, 0 for a user array fed
   * to the same formal.  The copy is a plain register move (staged before
   * this call by the front end), so nothing already in W is disturbed. */
  if (pic_var_openarray_formal_strview_get(fv)) {
    variable_t base_src;

    base_src = pic_var_strview_site_get(actual);
    if (base_src && (VARIABLE_NONE != base_src)) {
      value_t bval;

      bval = value_alloc(base_src);
      if (bval) {
        pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, bval, 0, PIC_OPDST_W);
        pic_instr_append_f(pf, PIC_OPCODE_MOVWF, mapval, 1);
        pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, bval, 1, PIC_OPDST_W);
        pic_instr_append_f(pf, PIC_OPCODE_MOVWF, mapval, 2);
        value_release(bval);
      }
    } else {
      pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, 0);
      pic_instr_append_f(pf, PIC_OPCODE_MOVWF, mapval, 1);
      pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, 0);
      pic_instr_append_f(pf, PIC_OPCODE_MOVWF, mapval, 2);
    }
  }
  /* a string-view map SPLITS any run longer than 255 bytes: the walk's
   * span compare/subtract is byte-sized by design (bank-node bounded for
   * user arrays), and a contiguous 300-byte heap would otherwise install
   * span=300 -- the walk read its low byte 44 and subtracted it from every
   * index past it (found on the heap-over-bank print witness) */
  if (pic_var_openarray_formal_strview_get(fv)) {
    variable_ct_t pieces;
    variable_ct_t o;

    pieces = 0;
    for (ii = 0; ii < ct; ii++) {
      pieces += (variable_ct_t) ((sz[ii] + 254U) / 255U);
    }
    if (pieces > ct) {
      variable_sz_t   nsz[PIC_CHUNK_MAP_MAX];
      variable_base_t nbase[PIC_CHUNK_MAP_MAX];

      if (pieces > PIC_CHUNK_MAP_MAX) {
        pfile_log(pf, PFILE_LOG_ERR,
            "the runtime chunk map holds %u chunks but '%s' needs %u "
            "after splitting runs longer than one byte can span; reduce "
            "the buffer (e.g. _string_heap_size)",
            (unsigned) PIC_CHUNK_MAP_MAX,
            variable_name_get(av) ? variable_name_get(av) : "?",
            (unsigned) pieces);
        value_release(mapval);
        return;
      }
      o = 0;
      for (ii = 0; ii < ct; ii++) {
        variable_sz_t left = sz[ii];
        variable_base_t at  = base[ii];

        while (left) {
          variable_sz_t take = (left > 255U) ? 255U : left;

          nsz[o]   = take;
          nbase[o] = at;
          o++;
          at   = (variable_base_t) (at + take);
          left = (variable_sz_t) (left - take);
        }
      }
      ct = o;
      for (ii = 0; ii < ct; ii++) {
        sz[ii]   = nsz[ii];
        base[ii] = nbase[ii];
      }
    }
  }
  pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, (unsigned) ct);
  pic_instr_append_f(pf, PIC_OPCODE_MOVWF, mapval, 0);
  for (ii = 0; ii < ct; ii++) {
    size_t ofs;

    ofs = (size_t) (pic_var_openarray_formal_strview_get(fv)
        ? (4 + 3 * ii) : (1 + 3 * ii));
    pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW,
        (unsigned) (base[ii] & 0xFF));
    pic_instr_append_f(pf, PIC_OPCODE_MOVWF, mapval, ofs);
    pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW,
        (unsigned) ((base[ii] >> 8) & 0xFF));
    pic_instr_append_f(pf, PIC_OPCODE_MOVWF, mapval, ofs + 1);
    pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, (unsigned) (sz[ii] & 0xFF));
    pic_instr_append_f(pf, PIC_OPCODE_MOVWF, mapval, ofs + 2);
  }
  value_release(mapval);
}

static boolean_t pic_value_is_dynamic_bit_array_element(value_t val)
{
  value_t baseofs;
  variable_t var;

  baseofs = value_baseofs_get(val);
  var = value_variable_get(val);
  return value_is_bit(val)
    && value_flag_test(val, VALUE_FLAG_ARRAY)
    && ((baseofs && !value_is_const(baseofs))
      || (var && pic_mem_object_is_chunked(var)));
}

static boolean_t pic_formal_is_pointer_to_bit(value_t formal)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        pointee;

  if (!formal || !value_is_pointer(formal)) {
    return BOOLEAN_FALSE;
  }
  def = value_def_get(formal);
  mbr = def ? variable_def_member_get(def) : 0;
  pointee = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  return pointee && variable_def_flag_test(pointee, VARIABLE_DEF_FLAG_BIT);
}


static value_t pic_bit_array_actual_normalize(pfile_t *pf, value_t actual)
{
  variable_sz_t  bit_ct;
  variable_sz_t  byte_ct;
  value_t        tmp;
  char           name[32];

  if (!actual || !value_is_array(actual) || !value_is_bit(actual)) {
    return VALUE_NONE;
  }
  bit_ct = value_sz_get(actual);
  byte_ct = (bit_ct + 7) / 8;
  if (byte_ct < 1) {
    byte_ct = 1;
  }
  /*
   * The buffer must stay intact for the whole callee body: the callee reads
   * its packed bits through the formal pointer, and the shared _pic_temp
   * stack restarts at 0 inside each procedure body (the callee's boolean
   * temporaries overwrote the normalize bytes mid-call). Use a dedicated
   * per-call-site variable. It is created during code emission; the
   * volatile-retry pass in pic_variable_alloc (end of generate pass 1)
   * assigns its base because it is AUTO + volatile + used + assigned with an
   * unknown base, and STICKY keeps it out of the scope-reuse walk. Re-emission
   * passes find the same variable by name (no multi-def).
   * fix_pic18_open_bit_formal_indirect.md
   */
  sprintf(name, "_pic_bitarg_%u", pic_state.bitarg_ct);
  {
    variable_t var;

    var = pfile_proc_variable_find(pfile_proc_root_get(pf), name, 0);
    if (!var) {
      variable_def_t def;

      /*
       * The buffer is a plain byte image with the actual's packed bits
       * re-based at bit 0 (the assign into an INTEGER byte re-spreads them
       * on classic cores). Callee-side, the formal's subscript value may
       * still carry the actual's intra-byte offset (classic reserved
       * bitbucket bit 0) — the indirect read arm drops it so bits[i]
       * resolves at buffer bit i on every core.
       */
      def = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
          VARIABLE_DEF_FLAG_VOLATILE, byte_ct);
      var = VARIABLE_NONE;
      if (def
          && (RESULT_OK == pfile_variable_alloc(pf,
              PFILE_VARIABLE_ALLOC_GLOBAL, name, def, VARIABLE_NONE,
              &var))) {
        variable_flag_set(var, VARIABLE_FLAG_AUTO);
        variable_flag_set(var, VARIABLE_FLAG_STICKY);
        pic_state.bitarg_ct++;
      } else {
        variable_def_free(def);
        pfile_log_syserr(pf, ENOMEM);
        var = VARIABLE_NONE;
      }
    }
    /* a fresh value handle each emission pass: the previous pass's value
     * was released at pic_branch_proc cleanup, but the variable (and its
     * base, once the volatile retry has allocated it) persists */
    tmp = var ? value_alloc(var) : VALUE_NONE;
    variable_release(var);
  }
  if (tmp) {
    value_assign_ct_bump(tmp, CTR_BUMP_INCR);
    value_use_ct_bump(tmp, CTR_BUMP_INCR);
    pic_op(pf, OPERATOR_ASSIGN, tmp, actual, VALUE_NONE);
  }
  return tmp;
}

/*
 * NAME
 *   pic_branch_proc
 *
 * DESCRIPTION
 *   execute a procedure call
 *
 * PARAMETERS
 *   pf          : pfile handle
 *   call_cmd    : the CALL command (its attached open-array pairs)
 *   brtype      : branch type
 *   brcond      : condition
 *   brval       : value for the condition
 *   prval       : callee value
 *   proc_params : callee parameters
 *
 * NOTES
 *   There are three types of procedures
 *     1. normal -- variable block is discretely allocated local variables
 *        1. copy the IN parameters
 *        2. call proc
 *        3. copy the OUT parameters
 *     2. recursive -- all local variables are allocated out of a single block
 *        1. the callee pushes its frame at entry (pic_proc_enter)
 *        2. copy the IN parameters
 *        3. call proc
 *        4. copy the OUT parameter
 *        5. the callee pops its frame on return (pic_proc_leave);
 *           there is no pre-/post-fn call
 *     3. indirect -- parameters are allocated in a single block,
 *                    remaining locals are allocated discretetly
 *        1. copy the IN parameters to the pic_temp block
 *        2. call the indirect fn
 *           1. copy the pic_temp block to the parameter block
 *           2. execute the function
 *              1. copy the function's address into _pic_pointer (MSB in W)
 *              2. call _pic_indirect
 *                 1. load PCLATH
 *                 2. load PCL
 *           3. copy the parameter block to the pic_temp block
 *        3. copy the OUT parameters from the pic_temp block
 *
 * the first 1-byte OUT parameter (including the return value)
 * will be returned in W; the first 1-byte IN parameter
 * will be passed in W *except* for indirect functions
 */
static void pic_branch_proc(pfile_t *pf, cmd_t call_cmd,
    cmd_branchtype_t brtype,
    cmd_branchcond_t brcond, value_t brval, value_t prval, value_t *proc_params)
{
  label_t brskip;


  switch (brtype) {
    case CMD_BRANCHTYPE_TASK_SUSPEND:
    case CMD_BRANCHTYPE_TASK_RESUME:
    case CMD_BRANCHTYPE_TASK_KILL:
    case CMD_BRANCHTYPE_TASK_RESTART:
      pic_task_control(pf, brtype, prval, brval);
      return;
    default:
      break;
  }
  /* I don't know that this will ever be possible, but it's probably
   * worth coding up just in case */
  assert(CMD_BRANCHCOND_NONE == brcond);
  if (CMD_BRANCHCOND_NONE == brcond) {
    brskip = LABEL_NONE;
  } else {
    pic_opcode_t op;

    brskip = pfile_label_alloc(pf, 0);
    if (value_is_single_bit(brval)
        && !value_is_indirect(brval)
        && !pic_value_is_dynamic_bit_array_element(brval)) {
      op = PIC_OPCODE_NOP;
      switch (brcond) {
        case CMD_BRANCHCOND_TRUE:  op = PIC_OPCODE_BTFSC; break;
        case CMD_BRANCHCOND_FALSE: op = PIC_OPCODE_BTFSS; break;
        case CMD_BRANCHCOND_NONE:  break;
      }
      (void) pic_instr_append_f(pf, op, brval, 0);
    } else {
      op = PIC_OPCODE_NOP;
      switch (brcond) {
        case CMD_BRANCHCOND_TRUE:  op = PIC_OPCODE_BTFSS; break;
        case CMD_BRANCHCOND_FALSE: op = PIC_OPCODE_BTFSC; break;
        case CMD_BRANCHCOND_NONE:  break;
      }
      pic_op(pf, OPERATOR_LOGICAL, VALUE_NONE, brval, VALUE_NONE);
      /* pic_instr_append_w_kn(pf, PIC_OPCODE_ANDLW, 1); */
      (void) pic_instr_append_reg_flag(pf, op, "_status", "_z");
    }
    (void) pic_instr_append_n(pf, PIC_OPCODE_GOTO, brskip);
  }
  if ((VARIABLE_DEF_TYPE_FUNCTION == value_type_get(prval))
      || (VARIABLE_DEF_TYPE_POINTER == value_type_get(prval))) {
    pfile_proc_t *proc;
    variable_def_t branch_def;
    boolean_t indirect_pointer_call;

    indirect_pointer_call = BOOLEAN_FALSE;
    branch_def = value_def_get(prval);
    proc = value_proc_get(prval);
    if (VARIABLE_DEF_TYPE_POINTER == value_type_get(prval)) {
      variable_def_member_t ptr_mbr;
      variable_def_t        target_def;

      ptr_mbr = variable_def_member_get(branch_def);
      target_def = ptr_mbr ? variable_def_member_def_get(ptr_mbr) : VARIABLE_DEF_NONE;
      if (target_def
          && (VARIABLE_DEF_TYPE_FUNCTION == variable_def_type_get(target_def))) {
        branch_def = target_def;
        proc = PFILE_PROC_NONE;
        indirect_pointer_call = BOOLEAN_TRUE;
      }
    }
    if (!proc
      || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)
      || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INDIRECT)) {
      /* an re-entrant, indirect, or call to a function that is called
       * indirectly elsewhere. all parameters go into the global parameter
       * block. */
      variable_def_member_t mbr_head;
      variable_def_member_t mbr_ptr;
      value_t              *tvals;
      size_t                ct;
      size_t                return_in_w;

      mbr_head = variable_def_member_get(branch_def);
      for (ct = 0, mbr_ptr = mbr_head;
           mbr_ptr;
           ct++, mbr_ptr = variable_def_member_link_get(mbr_ptr))
        ; /* null body */
      tvals = MALLOC(sizeof(*tvals) * ct);
      if (!tvals) {
        pfile_log_syserr(pf, ENOMEM);
      } else {
        size_t  ii;
        label_t lbl;
        value_t lsb;
        value_t val2;

        /* setup all of the parameters into the temporary area
           proc_params[0] = where to put the return value */
        for (ii = 0, mbr_ptr = mbr_head,
              return_in_w = PIC_PROC_W_PARAM_NONE;
             ii < ct;
             ii++, mbr_ptr = variable_def_member_link_get(mbr_ptr)) {
          variable_def_t def_ptr;

          def_ptr = variable_def_member_def_get(mbr_ptr);
          if (!pic_is_12bit(pf)
              && !pfile_proc_flag_test(proc, PFILE_PROC_FLAG_NOSTACK)
              && !pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)
              && (PIC_PROC_W_PARAM_NONE == return_in_w)
              && variable_def_flag_test(def_ptr, VARIABLE_DEF_FLAG_OUT)
              && (variable_def_sz_get(def_ptr) == 1)
              && !variable_def_flag_test(def_ptr, VARIABLE_DEF_FLAG_BIT)) {
            return_in_w = ii;
          }
          if (variable_def_flag_test(def_ptr, VARIABLE_DEF_FLAG_IN)) {
            /* if this is a re-entrant procedure and the parameter is not
             * AUTO, go ahead and make the assignment */
            value_t pval;

            pval = pfile_proc_param_get(proc, ii);
            if (!pval || value_is_auto(pval)) {
              tvals[ii] = pic_var_temp_get_def(pf, def_ptr);
              pic_op(pf, OPERATOR_ASSIGN, tvals[ii], proc_params[ii],
                VALUE_NONE);
            } else if (!value_is_const(pval) && !value_is_lookup(pval)) {
              pic_op(pf, OPERATOR_ASSIGN, pval, proc_params[ii],
                  VALUE_NONE);
              tvals[ii] = VALUE_NONE;
            } else {
              tvals[ii] = VALUE_NONE;
            }
          } else {
            tvals[ii] = VALUE_NONE;
          }
        }
        /* execute the function */
        if (!proc) {
          /* an indirect call
           * 12/14 bit : _pic_pointer[0] = PCL
           *             W               = PCLATH
           * 16    bit : _pic_pointer[0] = PCL
           *                         [1] = PCLATH
           *             W               = PCLATHU
           */
          variable_sz_t ofs;

          lsb = pic_var_pointer_get(pf);
          val2 = value_clone(prval);
          if (!indirect_pointer_call) {
            value_indirect_clear(val2);
          }
          if ((VALUE_NONE != value_baseofs_get(val2))
              && !value_is_const(value_baseofs_get(val2))) {
            /* runtime-indexed slot element as the call target: the
             * raw MOVF loop reads INDF without ever staging FSR (the
             * pre-existing fps[k](x) defect -- const indices worked
             * via folded direct addressing). Stage the element
             * address per byte through the ordinary indirect setup,
             * then read INDF. */
            value_t indv;
            value_t fsrv;

            indv = pic_indirect_get(pf, PFILE_LOG_ERR, 0);
            fsrv = pic_fsr_get(pf);
            /* stage the ELEMENT's OWN ADDRESS (array base + the
             * runtime byte offset) and read the slot bytes via INDF:
             * pic_indirect_setup has through-access semantics (it
             * would dereference the slot twice for array-of-pointers
             * elements) */
            pic_classic_fsr_load_base_dynamic_index(pf,
                value_variable_get(val2), value_base_get(val2),
                value_baseofs_get(val2), pic_pointer_size_get(pf));
            for (ofs = 0; ofs < pic_pointer_size_get(pf); ofs++) {
              if (ofs) {
                (void) pic_instr_append_f_d(pf, PIC_OPCODE_INCF, fsrv, 0,
                  PIC_OPDST_F);
                if (pic_is_16bit(pf) || pic_is_14bit_hybrid(pf)) {
                  /* INCF _fsr0l alone cannot cross a 256-byte boundary:
                   * carry into _fsr0h when the low byte wraps to 0 */
                  (void) pic_instr_append_reg_flag(pf,
                    PIC_OPCODE_BTFSC, "_status", "_z");
                  (void) pic_instr_append_reg(pf, PIC_OPCODE_INCF,
                    "_fsr0h");
                }
              }
              (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, indv, 0,
                PIC_OPDST_W);
              if (ofs + 1 < pic_pointer_size_get(pf)) {
                (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, lsb, ofs);
              }
            }
            value_release(fsrv);
            value_release(indv);
          } else {
            for (ofs = 0; ofs < pic_pointer_size_get(pf); ofs++) {
              (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, val2, ofs,
                PIC_OPDST_W);
              if (ofs + 1 < pic_pointer_size_get(pf)) {
                (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, lsb, ofs);
              }
            }
          }
          /* `_pic_indirect` takes W = the PC HIGH byte: PCLATH on the
           * 14-bit cores (pointer byte 1) and PCLATU on the 16-bit core
           * (byte 2).  The 14H 3-byte form leaves byte 2 (UPPER|ROM) in W
           * after the staging loop, which made PCLATH 0x80 and jumped the
           * call to the wrong page; reload the address high byte. */
          if (!pic_is_16bit(pf) && (pic_pointer_size_get(pf) > 2)) {
            (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, val2, 1,
                PIC_OPDST_W);
          }
          /* Function-pointer calls only: save the PC high byte so the
           * unbound-slot guard can inspect every byte, then restore W.  A
           * call to a procedure merely flagged INDIRECT has a fixed label,
           * so guarding it would only add code. */
          if (indirect_pointer_call) {
            (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, lsb,
                pic_pointer_size_get(pf) - 1);
            pic_pointer_value_emit_null_guard(pf, lsb);
            (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, lsb,
                pic_pointer_size_get(pf) - 1, PIC_OPDST_W);
          }
          value_release(val2);
          lbl = pic_label_find(pf, PIC_LABEL_INDIRECT, BOOLEAN_TRUE);
        } else {
          lbl = pfile_proc_label_get(proc);
          label_lock(lbl);
          lsb = VALUE_NONE;
        }
        (void) pic_instr_append_n(pf, PIC_OPCODE_CALL, lbl);
        label_release(lbl);
        if (VALUE_NONE != lsb) {
          pic_var_pointer_release(pf, lsb);
        }
        /* pickup any return values */
        if ((PIC_PROC_W_PARAM_NONE != return_in_w) 
          && proc_params[return_in_w]) {
          if (value_is_indirect(proc_params[return_in_w])) {
            value_t rtmp;

            rtmp = pic_var_sign_get(pf);
            pic_op(pf, OPERATOR_ASSIGN, rtmp, VALUE_NONE, VALUE_NONE);
            pic_op(pf, OPERATOR_ASSIGN, proc_params[return_in_w], rtmp,
                VALUE_NONE);
            pic_var_sign_release(pf, rtmp);
          } else {
            pic_op(pf, OPERATOR_ASSIGN, proc_params[return_in_w], VALUE_NONE,
                VALUE_NONE);
          }
        }
        for (ii = 0, mbr_ptr = mbr_head;
             ii < ct;
             ii++, mbr_ptr = variable_def_member_link_get(mbr_ptr)) {
          variable_def_t def_ptr;
          value_t        pval;

          def_ptr = variable_def_member_def_get(mbr_ptr);
          if ((return_in_w == ii)
              || !variable_def_flag_test(def_ptr, VARIABLE_DEF_FLAG_OUT)) {
            continue;
          }
          pval = proc ? pfile_proc_param_get(proc, ii) : VALUE_NONE;
          if (proc_params[ii]
              && pval
              && value_dflag_test(pval, VARIABLE_DEF_FLAG_OUT)
              && !value_is_const(proc_params[ii])
              && !variable_is_const(value_variable_get(proc_params[ii]))) {
            pic_op(pf, OPERATOR_ASSIGN, proc_params[ii], pval, VALUE_NONE);
          }
        }
        for (ii = ct; ii; ii--) {
          if (tvals[ii-1]) {
            pic_var_temp_release(pf, tvals[ii-1]);
          }
        }
      }
    } else {

      /* a direct call */
      value_t val;
      value_t *normalized_params;
      size_t  ii;
      size_t  param_in_w;
      size_t  return_in_w;

      normalized_params = CALLOC(pfile_proc_param_ct_get(proc),
          sizeof(*normalized_params));
      if (!normalized_params) {
        pfile_log_syserr(pf, ENOMEM);
      }
      param_in_w = pic_proc_w_param_get(pf, proc, VARIABLE_DEF_FLAG_IN);
      for (ii = 0; ii < pfile_proc_param_ct_get(proc); ii++) {
        /* if the proc parameter has gone const, it will be reflected in the
         * attached variable, *not* the value itself */
        val = pfile_proc_param_get(proc, ii);
        if (value_dflag_test(val, VARIABLE_DEF_FLAG_IN)
            || value_dflag_test(val, VARIABLE_DEF_FLAG_OPENARRAY)) {
          if (!value_is_const(val)
            && !variable_is_const(value_variable_get(val))) {
            if (ii != param_in_w) {
              value_t actual;

              actual = proc_params[ii];
              if (normalized_params
                  && pic_formal_is_pointer_to_bit(val)
                  && actual && value_is_array(actual) && value_is_bit(actual)) {
                normalized_params[ii] =
                  pic_bit_array_actual_normalize(pf, actual);
                if (normalized_params[ii]) {
                  actual = normalized_params[ii];
                }
              }
              pic_op(pf, normalized_params && (actual == normalized_params[ii])
                  ? OPERATOR_POINTER_ASSIGN : OPERATOR_ASSIGN,
                  val, actual, VALUE_NONE);
              pic_chunk_desc_store(pf, call_cmd, val, actual);
            }
          }
        }
      }
      if (PIC_PROC_W_PARAM_NONE != param_in_w) {
        /* nb: the assign/use ct bits are done in the loop above */
        pic_value_move_to_w(pf, proc_params[param_in_w]);
      }
      if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)) {
        pic_task_start(pf, prval);
      } else if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_NOSTACK)) {
        label_t lbl_ret;
        value_t rval;

        lbl_ret = pfile_label_alloc(pf, 0);
        rval    = value_alloc(pfile_proc_ret_ptr_get(proc));

        /* copy the return address */
        for (ii = value_sz_get(rval); ii; ii--) {
          pic_code_t code;

          code = pic_instr_append(pf, PIC_OPCODE_MOVLW);
          pic_code_brdst_set(code, lbl_ret);
          pic_code_ofs_set(code, ii - 1);
          (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, rval, ii - 1);
        }
        value_release(rval);

        /* jump to the procedure.  The PC width is a CORE property (3 bytes
         * on PIC18, 2 on 14/14H), NOT the pointer size: with the F4 3-byte
         * pointer form on 14H the return pointer is 3 bytes while the PC is
         * still 2, and scaling this loop with the pointer wrote _pclatu on a
         * 14H part ("'_pclatu' not found", caught by the ROM arm). */
        for (ii = pic_is_16bit(pf) ? 3 : 2; ii; ii--) {
          value_t     pcl;
          pic_code_t  code;
          const char *pcl_name;

          code = pic_instr_append(pf, PIC_OPCODE_MOVLW);
          pic_code_brdst_set(code, pfile_proc_label_get(proc));
          pic_code_ofs_set(code, ii - 1);
          pcl_name = "{error}";
          switch (ii - 1) {
            case 2: pcl_name = "_pclatu"; break;
            case 1: pcl_name = "_pclath"; break;
            case 0: pcl_name = "_pcl";    break;
          }
          pcl = pfile_value_find(pf, PFILE_LOG_ERR, pcl_name);
          (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, pcl, 0);
          value_release(pcl);
        }

        /* note the return address */
        (void) pic_instr_append_label(pf, lbl_ret);
        label_release(lbl_ret);
      } else {
        if (pic_branch_use_tail_goto(brtype, proc)) {
          (void) pic_instr_append_n(pf, PIC_OPCODE_GOTO, 
            pfile_proc_label_get(proc));
        } else {
          (void) pic_instr_append_n(pf, PIC_OPCODE_CALL, 
            pfile_proc_label_get(proc));
        }
      }

      if (!pic_branch_use_tail_goto(brtype, proc)) {
        return_in_w = pic_proc_w_param_get(pf, proc, VARIABLE_DEF_FLAG_OUT);
        if (PIC_PROC_W_PARAM_NONE != return_in_w) {
          /* nb: the assign/use ct bits are done in the loop above */
          if (value_is_indirect(proc_params[return_in_w])) {
            value_t rtmp;

            if (proc_params[return_in_w]) {
              rtmp = pic_var_sign_get(pf);
              pic_op(pf, OPERATOR_ASSIGN, rtmp, VALUE_NONE, VALUE_NONE);
              pic_op(pf, OPERATOR_ASSIGN, proc_params[return_in_w], rtmp,
                  VALUE_NONE);
              pic_var_sign_release(pf, rtmp);
            }
          } else if (value_is_function(proc_params[return_in_w])) {
            pfile_proc_t *rproc;

            rproc = value_proc_get(proc_params[return_in_w]);
            (void) pic_instr_append_n(pf, PIC_OPCODE_CALL, 
              pfile_proc_label_get(rproc));
          } else {
            if (proc_params[return_in_w]
                && !value_is_const(proc_params[return_in_w])) {
              pic_op(pf, OPERATOR_ASSIGN, proc_params[return_in_w], VALUE_NONE,
                  VALUE_NONE);
            }
          }
        }
        for (ii = 0; ii < pfile_proc_param_ct_get(proc); ii++) {
          val = pfile_proc_param_get(proc, ii);

          if (value_dflag_test(val, VARIABLE_DEF_FLAG_OUT)
              && !value_dflag_test(val, VARIABLE_DEF_FLAG_OPENARRAY)) {
            if (proc_params[ii]
                && !value_is_const(proc_params[ii])
                && !variable_is_const(value_variable_get(proc_params[ii]))) {
              if (ii != return_in_w) {
                pic_op(pf, OPERATOR_ASSIGN, proc_params[ii], val, VALUE_NONE);
              }
            }
          }
        }
      }
      if (normalized_params) {
        for (ii = 0; ii < pfile_proc_param_ct_get(proc); ii++) {
          if (normalized_params[ii]) {
            /* dedicated per-site variables (no shared-pool accounting);
             * just drop the reference */
            value_release(normalized_params[ii]);
          }
        }
        FREE(normalized_params);
      }
    }
  }
  if (brskip) {
    (void) pic_instr_append_label(pf, brskip);
    label_release(brskip);
  }
}

static void pic_task_yield(pfile_t *pf)
{
  label_t       ret;
  value_t       task_ptr;
  pic_code_t    code;
  label_t       suspend;
  variable_sz_t ii;

  suspend = pic_label_find(pf, PIC_LABEL_TASK_YIELD, BOOLEAN_TRUE);
  ret      = pfile_label_alloc(pf, 0);
  task_ptr = pic_var_task_ptr_get(pf);
  for (ii = 0; ii < pic_pointer_size_get(pf); ii++) {
    code = pic_instr_append(pf, PIC_OPCODE_MOVLW);
    pic_code_ofs_set(code, ii);
    pic_code_brdst_set(code, ret);
    if (ii + 1 < pic_pointer_size_get(pf)) {
      (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, task_ptr, ii);
    }
  }
  (void) pic_instr_append_n(pf, PIC_OPCODE_GOTO, suspend);
  (void) pic_instr_append_label(pf, ret);

  label_release(suspend);
  label_release(ret);
  pic_var_task_ptr_release(pf, task_ptr);
}

/*
 * NAME
 *   pic_branch
 *
 * DESCRIPTION
 *   handle command type CMD_TYPE_BRANCH
 *
 * PARAMETERS
 *   pf          : pfile handle
 *   call_cmd    : the CALL command (its attached open-array pairs)
 *   brtype      : branch type
 *   brcond      : condition
 *   dst         : destination label
 *   val         : condition value
 *   proc        : callee value
 *   proc_params : callee parameters
 */
static void pic_branch(pfile_t *pf, cmd_t call_cmd,
    cmd_branchtype_t brtype,
    cmd_branchcond_t brcond, label_t dst, value_t val,
    value_t proc, value_t *proc_params)
{
  if (proc) {
    pic_branch_proc(pf, call_cmd, brtype, brcond, val, proc, proc_params);
  } else {
    pic_opcode_t op;

    if (CMD_BRANCHCOND_NONE != brcond) {
      /* val might be NULL if Z is already set elsewhere */
      if (val) {
        /* pic_instr_append_w_kn(pf, PIC_OPCODE_ANDLW, 1); */
        if (value_is_single_bit(val)
            && !value_is_indirect(val)
            && !pic_value_is_dynamic_bit_array_element(val)) {
          op = PIC_OPCODE_NOP;
          switch (brcond) {
            case CMD_BRANCHCOND_TRUE:  op = PIC_OPCODE_BTFSC; break;
            case CMD_BRANCHCOND_FALSE: op = PIC_OPCODE_BTFSS; break;
            case CMD_BRANCHCOND_NONE:  break;
          }
          (void) pic_instr_append_f(pf, op, val, 0);
        } else {
          op = PIC_OPCODE_NOP;
          switch (brcond) {
            case CMD_BRANCHCOND_TRUE:  op = PIC_OPCODE_BTFSS; break;
            case CMD_BRANCHCOND_FALSE: op = PIC_OPCODE_BTFSC; break;
            case CMD_BRANCHCOND_NONE:  break;
          }
          pic_op(pf, OPERATOR_LOGICAL, 0, val, 0);
          (void) pic_instr_append_reg_flag(pf, op, "_status", "_z");
        }
      } else {
        op = PIC_OPCODE_NOP;
        switch (brcond) {
          case CMD_BRANCHCOND_TRUE:  op = PIC_OPCODE_BTFSS; break;
          case CMD_BRANCHCOND_FALSE: op = PIC_OPCODE_BTFSC; break;
          case CMD_BRANCHCOND_NONE:  break;
        }
        (void) pic_instr_append_reg_flag(pf, op, "_status", "_z");
      }
    }
    op = PIC_OPCODE_NONE;
    switch (brtype) {
      case CMD_BRANCHTYPE_TASK_START:
      case CMD_BRANCHTYPE_TASK_END:
      case CMD_BRANCHTYPE_NONE:         break;
      case CMD_BRANCHTYPE_TASK_YIELD: pic_task_yield(pf);     break;
      case CMD_BRANCHTYPE_TASK_SUSPEND:
      case CMD_BRANCHTYPE_TASK_RESUME:
      case CMD_BRANCHTYPE_TASK_KILL:
      case CMD_BRANCHTYPE_TASK_RESTART:
        break;   /* handled in pic_branch_proc (proc is set) */
      case CMD_BRANCHTYPE_GOTO:         op = PIC_OPCODE_GOTO;   break;
      case CMD_BRANCHTYPE_CALL:         op = PIC_OPCODE_CALL;   break;
      case CMD_BRANCHTYPE_RETURN:       op = PIC_OPCODE_RETURN; break;
    }
    if (PIC_OPCODE_RETURN == op) {
      (void) pic_instr_append(pf, op);
    } else if (PIC_OPCODE_NONE != op) {
      (void) pic_instr_append_n(pf, op, dst);
    }
  }
  if ((CMD_BRANCHTYPE_CALL == brtype)
      || (proc && (CMD_BRANCHTYPE_GOTO == brtype))) {
    /* we might have called someone (or tail-goto to a callee) */
    pic_last_values_reset();
  }
}

/* this is yet another special condition in the form:
   _temp = expression
   if (_temp) then goto dst; end if
   in this case, depending on the expression, things can be simplified.
   unfortunately this *could* result in more temporary variable space being
   allocated than necessary but I'm not quite sure how to solve that yet;

   the only operations that are allowed are:
     relationals
     equality
     logical
     notl
     cmpb
   If this changed, pic_cmd_optimize() must also be changed!

   only one of tval or flag may exist!
*/
static void pic_branch_cond_append(pfile_t *pf, pic_opcode_t pop,
    label_t brdst, pic_opcode_t brop, value_t tval, const char *flag)
{
  if (tval) {
    (void) pic_instr_append_f(pf, brop, tval, 0);
  } else {
    (void) pic_instr_append_reg_flag(pf, brop, "_status", flag);
  }
  if (PIC_OPCODE_RETURN == pop) {
    (void) pic_instr_append(pf, pop);
  } else {
    (void) pic_instr_append_n(pf, pop, brdst);
  }
}

static pic_opcode_t pic_branch_cond_brop_invert(pic_opcode_t op)
{
  return (PIC_OPCODE_BTFSS == op) ? PIC_OPCODE_BTFSC : PIC_OPCODE_BTFSS;
}

static void pic_branch_cond(pfile_t *pf, cmd_t cmd)
{
  operator_t   op;
  pic_opcode_t pop;
  label_t      lbl;
  value_t      dst;
  value_t      val1;
  value_t      val2;

  op   = cmd_optype_get(cmd);
  dst  = cmd_opdst_get(cmd);
  val1 = cmd_opval1_get(cmd);
  val2 = cmd_opval2_get(cmd);

  cmd = cmd_link_get(cmd);
  pop = PIC_OPCODE_NOP;
  switch (cmd_brtype_get(cmd)) {
    case CMD_BRANCHTYPE_TASK_START:
    case CMD_BRANCHTYPE_TASK_YIELD:
    case CMD_BRANCHTYPE_TASK_END:
    case CMD_BRANCHTYPE_TASK_SUSPEND:
    case CMD_BRANCHTYPE_TASK_RESUME:
    case CMD_BRANCHTYPE_TASK_KILL:
    case CMD_BRANCHTYPE_TASK_RESTART:
    case CMD_BRANCHTYPE_NONE:   assert(0); break;
    case CMD_BRANCHTYPE_GOTO:   pop = PIC_OPCODE_GOTO; break;
    case CMD_BRANCHTYPE_CALL:   pop = PIC_OPCODE_CALL; break;
    case CMD_BRANCHTYPE_RETURN: pop = PIC_OPCODE_RETURN; break;
  }

  lbl = cmd_brdst_get(cmd);
  if (operator_is_relation(op)) {
    label_t skip;

    op = pic_relational(pf, op, dst, val1, val2);

    if (CMD_BRANCHCOND_FALSE == cmd_brcond_get(cmd)) {
      /* invert the operator */
      switch (op) {
        case OPERATOR_LT: op = OPERATOR_GE; break;
        case OPERATOR_LE: op = OPERATOR_GT; break;
        case OPERATOR_EQ: op = OPERATOR_NE; break;
        case OPERATOR_NE: op = OPERATOR_EQ; break;
        case OPERATOR_GE: op = OPERATOR_LT; break;
        case OPERATOR_GT: op = OPERATOR_LE; break;
        default: assert(0); break;
      }
    }

    skip = ((OPERATOR_LT == op)
        || (OPERATOR_LE == op)
        || (OPERATOR_GE == op)
        || (OPERATOR_GT == op))
      ? pfile_label_alloc(pf, 0)
      : LABEL_NONE;
    switch (op) {
      /*
       * nb : carry is *inverted* because subtract is done via
       *      2's complement add
       */
      case OPERATOR_LT: /* c and !z */
        pic_branch_cond_append(pf, PIC_OPCODE_GOTO, skip, PIC_OPCODE_BTFSC,
          VALUE_NONE, "_z");
        pic_branch_cond_append(pf, pop, lbl, PIC_OPCODE_BTFSC, VALUE_NONE,
          "_c");
        break;
      case OPERATOR_LE: /* c or z */
        pic_branch_cond_append(pf, PIC_OPCODE_GOTO, lbl, PIC_OPCODE_BTFSC,
          VALUE_NONE, "_z");
        pic_branch_cond_append(pf, pop, lbl, PIC_OPCODE_BTFSC, VALUE_NONE,
          "_c");
        break;
      case OPERATOR_EQ: /* z */
        pic_branch_cond_append(pf, pop, lbl, PIC_OPCODE_BTFSC, VALUE_NONE,
          "_z");
        break;
      case OPERATOR_NE: /* !z */
        pic_branch_cond_append(pf, pop, lbl, PIC_OPCODE_BTFSS, VALUE_NONE,
          "_z");
        break;
      case OPERATOR_GE: /* !c or z */
        pic_branch_cond_append(pf, PIC_OPCODE_GOTO, lbl, PIC_OPCODE_BTFSC,
          VALUE_NONE, "_z");
        pic_branch_cond_append(pf, pop, lbl, PIC_OPCODE_BTFSS, VALUE_NONE,
          "_c");
        break;
      case OPERATOR_GT: /* !c and !z */
        /* the complex case :( */
        pic_branch_cond_append(pf, PIC_OPCODE_GOTO, skip, PIC_OPCODE_BTFSC,
          VALUE_NONE, "_z");
        pic_branch_cond_append(pf, pop, lbl, PIC_OPCODE_BTFSS, VALUE_NONE,
          "_c");
        break;
      default:
        assert(0);
    }
    if (skip) {
      (void) pic_instr_append_label(pf, skip);
      label_release(skip);
    }
  } else {
    /*
     * op is one of:
     *    OPERATOR_LOGICAL
     *    OPERATOR_NOTL
     *    OPERATOR_CMPB
     * these are all very much the same
     */
    value_t      tmp;
    const char  *flag;
    pic_opcode_t brop;

    brop = PIC_OPCODE_NOP;
    flag = 0;
    if (!dst
        && value_is_single_bit(val1)
        && ((OPERATOR_NOTL == op) || (OPERATOR_CMPB == op))
        && (value_is_indirect(val1)
          || pic_value_is_dynamic_bit_array_element(val1))) {
      pic_op(pf, OPERATOR_LOGICAL, VALUE_NONE, val1, VALUE_NONE);
      flag = "_z";
      brop = (CMD_BRANCHCOND_FALSE == cmd_brcond_get(cmd))
        ? PIC_OPCODE_BTFSS : PIC_OPCODE_BTFSC;
      pic_branch_cond_append(pf, pop, lbl, brop, VALUE_NONE, flag);
      return;
    } else if (dst) {
      tmp = dst;
      pic_op(pf, op, dst, val1, VALUE_NONE);
      if (OPERATOR_NOTL == op) {
        op = OPERATOR_LOGICAL;
      }
    } else if ((value_is_single_bit(val1)
          && !value_is_indirect(val1)
          && !pic_value_is_dynamic_bit_array_element(val1))
        || (!value_is_lookup(val1)
          && !value_is_indirect(val1)
          && (1 == value_sz_get(val1)))) {
      tmp = val1;
    } else {
      if (OPERATOR_CMPB == op) {
        tmp = pic_var_temp_get(pf, VARIABLE_FLAG_NONE,
            value_byte_sz_get(val1));
      } else {
        tmp = VALUE_NONE;
      }
      pic_op(pf, (OPERATOR_NOTL == op) ? OPERATOR_LOGICAL : op,
          tmp, val1, VALUE_NONE);
    }
    if (value_is_single_bit(tmp)) {
      /* notl is the same as cmpb; logical is the reverse */
      brop = (OPERATOR_LOGICAL == op)
        ? PIC_OPCODE_BTFSC : PIC_OPCODE_BTFSS;
    } else if (1 == value_sz_get(tmp)) {
      flag = "_z";
      if ((OPERATOR_LOGICAL == op) || (OPERATOR_NOTL == op)) {
        /* z is set if tmp is FALSE, clear if TRUE */
        (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, tmp, 0, PIC_OPDST_W);
        brop = (OPERATOR_LOGICAL == op)
          ? PIC_OPCODE_BTFSS : PIC_OPCODE_BTFSC;
      } else if (OPERATOR_CMPB == op) {
        (void) pic_instr_append_f_d(pf, PIC_OPCODE_COMF, tmp, 0, PIC_OPDST_W);
        brop = PIC_OPCODE_BTFSS;
      } else {
        assert(0);
      }
    } else {
      if (OPERATOR_CMPB == op) {
        pic_op(pf, OPERATOR_LOGICAL, VALUE_NONE, tmp, VALUE_NONE);
        op = OPERATOR_LOGICAL;
      }
      brop = (OPERATOR_LOGICAL == op)
        ? PIC_OPCODE_BTFSS
        : PIC_OPCODE_BTFSC;
      flag = "_z";
    }
    if (CMD_BRANCHCOND_FALSE == cmd_brcond_get(cmd)) {
      brop = pic_branch_cond_brop_invert(brop);
    }
    pic_branch_cond_append(pf, pop, lbl, brop, (flag) ? VALUE_NONE : tmp,
        flag);
    if ((tmp != dst) && (tmp != val1)) {
      pic_var_temp_release(pf, tmp);
    }
  }
}


/*
 * NAME
 *   pic_isr_cleanup
 *
 * DESCRIPTION
 *   handle command type CMD_TYPE_ISR_CLEANUP
 */
void pic_isr_cleanup(pfile_t *pf)
{
  label_t lbl;

  lbl = pfile_isr_entry_get(pf);
  if (lbl) {
    pic_var_isr_t isr_vars;

    label_release(lbl);

    (void) pic_var_isr_get(pf, BOOLEAN_TRUE, &isr_vars);
    if (!pfile_flag_test(pf, PFILE_FLAG_MISC_INTERRUPT_FAST)) {
      pic_var_isr_exit(pf);
    }
    pic_instr_default_flag_set(pf, PIC_CODE_FLAG_NO_OPTIMIZE);
    if (pic_is_14bit_hybrid(pf)) {
      (void) pic_instr_append(pf, PIC_OPCODE_RETFIE);
    } else if (pic_is_16bit(pf)) {
      (void) pic_instr_append_w_kn(pf, PIC_OPCODE_RETFIE, 1);
    } else {
      (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, isr_vars.pclath, 0, 
        PIC_OPDST_W);
      (void) pic_instr_append_reg(pf, PIC_OPCODE_MOVWF, "_pclath");
      (void) pic_instr_append_f_d(pf, PIC_OPCODE_SWAPF, isr_vars.status, 0, 
        PIC_OPDST_W);
      (void) pic_instr_append_reg(pf, PIC_OPCODE_MOVWF, "_status");
      (void) pic_instr_append_f_d(pf, PIC_OPCODE_SWAPF, isr_vars.w, 0, 
        PIC_OPDST_F);
      (void) pic_instr_append_f_d(pf, PIC_OPCODE_SWAPF, isr_vars.w, 0, 
        PIC_OPDST_W);
      (void) pic_instr_append(pf, PIC_OPCODE_RETFIE);
    }
    pic_instr_default_flag_clr(pf, PIC_CODE_FLAG_NO_OPTIMIZE);
    pic_var_isr_release(pf, &isr_vars);
  }
}

/*
 * NAME
 *   pic_end
 *
 * DESCRIPTION
 *   handle commands of type CMD_TYPE_END
 *
 * NOTES
 *   this simply loops to a sleep instruction
 */
void pic_end(pfile_t *pf)
{
  if (!pfile_flag_test(pf, PFILE_FLAG_DEBUG_EMULATOR)) {
    label_t lbl;

    lbl = pfile_label_alloc(pf, 0);
    if (lbl) {
      (void) pic_instr_append_label(pf, lbl);
      (void) pic_instr_append(pf, PIC_OPCODE_SLEEP);
      (void) pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl);
      label_release(lbl);
    }
  }
}

/*
 * NAME
 *   pic_brtest_out
 *
 * DESCRIPTION
 *   output a bittest for a branch
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   val1     : value to test
 *   val2     : bit number
 *   cond     : TRUE selects btfsc, FALSE btfss
 *
 * NOTES
 *   unlike the general bit-test path, this emits either btfsc or btfss,
 *   selected by cond
 */
void pic_brtest_out(pfile_t *pf, value_t val1, value_t val2,
    cmd_branchcond_t cond)
{
  variable_const_t n;
  pic_opcode_t     pop;

  pop = (CMD_BRANCHCOND_TRUE == cond) ? PIC_OPCODE_BTFSC : PIC_OPCODE_BTFSS;

  n = value_const_get(val2);
  if (n >= 8U * value_sz_get(val1)) {
    if (pfile_flag_test(pf, PFILE_FLAG_WARN_RANGE)
        && pfile_flag_test(pf, PFILE_FLAG_WARN_BACKEND)) {
      pfile_log(pf, PFILE_LOG_WARN, PFILE_MSG_CONSTANT_RANGE);
    }
    /* pic_instr_append(pf, PIC_OPCODE_CLRW); */
    (void) pic_instr_append_reg_flag(pf, PIC_OPCODE_BSF, "_status", "_z");
    (void) pic_instr_append_reg_flag(pf, pop, "_status", "_z");
  } else {
    if ((n / 8) || !value_name_get(val1)) {
      (void) pic_instr_append_f_bn(pf, pop, val1, (size_t) n / 8, n & 7);
    } else {
      (void) pic_instr_append_f_b(pf, pop, val1, (size_t) n / 8, val2);
    }
  }
}

static boolean_t pic_proc_reentrant_guard_needed(pfile_t *pf,
    pfile_proc_t *proc);
static void pic_reentrancy_scan_reset(void);

static value_t pic_proc_rval_get(pfile_t *pf, pfile_proc_t *proc)
{
  value_t rval;

  rval = VALUE_NONE;
  if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)) {
    const char *proc_name;
    size_t      sz;
    char       *rname;

    proc_name = label_name_get(pfile_proc_label_get(proc));
    sz        = 1 + strlen(proc_name);
    rname = MALLOC(2 + sz);
    if (!rname) {
      pfile_log_syserr(pf, ENOMEM);
    } else {
      rname[0] = '_';
      rname[1] = 'r';
      memcpy(rname + 2, proc_name, sz);
      rval = pic_value_find_or_alloc(pf, rname, VARIABLE_DEF_TYPE_INTEGER, 1);
      variable_flag_set(value_variable_get(rval), VARIABLE_FLAG_AUTO);
      FREE(rname);
    }
  }
  return rval;
}


/* pic_proc_enter processing:
 * for re-entrant functions:
 *    increment _r{procname}
 *    if _r{procname} > 1
 *       push all local variables onto the stack
 * for re-entrant or indirect functions
 *    copy parameters from the system parameter block into
 *    the local paramter area
 */
void pic_proc_enter(pfile_t *pf, pfile_proc_t *proc)
{
  size_t  param_in_w;
  size_t  return_in_w;

  param_in_w  = pic_proc_w_param_get(pf, proc, VARIABLE_DEF_FLAG_IN);
  return_in_w = pic_proc_w_param_get(pf, proc, VARIABLE_DEF_FLAG_OUT);

  if (0 != return_in_w) {
    /* create the temporary variable for the return value */
    value_t        tmp;
    variable_def_t def;
    value_t        val;

    val = pfile_proc_param_get(proc, 0);
    if (!value_variable_get(val)) {
      assert(!value_variable_get(val));

      def = value_def_get(val);
      tmp = pic_var_temp_get_def(pf, value_def_get(val));
      value_variable_set(val, value_variable_get(tmp));
      pic_var_temp_release(pf, tmp);
      value_def_set(val, def);
    }
  }

  (void) pic_instr_append_label(pf, pfile_proc_label_get(proc));
  /* Runtime entry BSR is whatever the CALLER last selected -- the sequential
   * emit cache describes only emission-adjacent code and must not vouch for
   * it here (a caller that loads the final W param from a bank-1 variable
   * enters with BSR=1; the first banked param save then stores into the
   * wrong bank -- the j50 stale-print defect). Reset so the prologue's first
   * banked op emits its own MOVLB. */
  pic_instr_emit_bsr_cache_reset();

  if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)
    || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INDIRECT)) {
    value_t   *tvals;
    size_t     ct;

    /* re-entrant and indirect functions pass all parameters into
     * the global parameter area */
    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)
        && pic_proc_reentrant_guard_needed(pf, proc)) {
      value_t         rval;
      label_t         lbl_skip;
      label_t         lbl_exec;
      value_t         frame;

      rval = pic_proc_rval_get(pf, proc);
      frame = value_alloc(pfile_proc_frame_get(proc));
      /* if no one else is in this proc, skip the push */
      (void) pic_instr_append_f_d(pf, PIC_OPCODE_INCF, rval, 0, PIC_OPDST_F);
      (void) pic_instr_append_f_d(pf, PIC_OPCODE_DECFSZ, rval, 0, PIC_OPDST_W);
      lbl_exec = pfile_label_alloc(pf, 0);
      lbl_skip = pfile_label_alloc(pf, 0);
      (void) pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_exec);
      (void) pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_skip);
      (void) pic_instr_append_label(pf, lbl_exec);
      label_release(lbl_exec);
      /* push the local variables onto the stack */
      /* this should probably be based on size -- anything greater than 8
       * should probably use the stkpush call
       */
#if 0
      pic_memcpy_params_get(pf, memcpy_params);
      base = value_base_get(frame);
      pic_instr_append_w_k(pf, PIC_OPCODE_MOVLW, frame);
      pic_instr_append_f(pf, PIC_OPCODE_MOVWF, memcpy_params[0], 0);
      if (base >> 8) {
        pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, base >> 8);
        pic_instr_append_f(pf, PIC_OPCODE_MOVWF, memcpy_params[0], 1);
      } else {
        pic_instr_append_f(pf, PIC_OPCODE_CLRF, memcpy_params[0], 1);
      }
      pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW,
          pfile_proc_frame_sz_get(proc));
      lbl_stkpush = pic_label_find(pf, PIC_LABEL_STKPUSH, BOOLEAN_TRUE);
      pic_instr_append_n(pf, PIC_OPCODE_CALL, lbl_stkpush);
      label_release(lbl_stkpush);
      pic_memcpy_params_release(pf, memcpy_params);
#else
      if (frame) {
        size_t  ii;
        value_t stkptr;
        value_t fsr;
        value_t ind;

        stkptr = pic_var_stkptr_get(pf);
        fsr    = pic_fsr_get(pf);
        ind    = pic_indirect_get(pf, PFILE_LOG_ERR, 0);
        /*
         * pic_fsr_setup could be used in both cases, but requires
         * extra code on 12/14 bit controllers, so I'm doing it differently
         * here
         */
        if (pic_is_16bit(pf) || pic_is_14bit_hybrid(pf)) {
          pic_fsr_setup(pf, stkptr);
        } else {
          pic_stvar_fsr_mark(pf);
          (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, stkptr, 0, 
            PIC_OPDST_W);
          (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, fsr, 0);
          (void) pic_instr_append(pf, 
            (pic_stk_base < 256) ? PIC_OPCODE_IRP_CLR : PIC_OPCODE_IRP_SET);
        }
        if (1 == pfile_proc_frame_sz_get(proc)) {
          (void) pic_instr_append_f_d(pf, PIC_OPCODE_DECF, stkptr, 0, 
            PIC_OPDST_F);
        } else {
          /* stkptr -= frame_sz.  Subtracting in place does not depend on
             W still holding stkptr, which the fsr setup above only
             guarantees on the 8-bit path. */
          (void) pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, 
            pfile_proc_frame_sz_get(proc));
          (void) pic_instr_append_f_d(pf, PIC_OPCODE_SUBWF, stkptr, 0, 
            PIC_OPDST_F);
        }
        for (ii = 0; ii < pfile_proc_frame_sz_get(proc); ii++) {
          (void) pic_instr_append_f_d(pf, PIC_OPCODE_DECF, fsr, 0, PIC_OPDST_F);
          (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, frame, ii, 
            PIC_OPDST_W);
          (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, ind, 0);
        }
        value_release(ind);
        value_release(fsr);
        pic_var_stkptr_release(pf, stkptr);
      }
#endif
      (void) pic_instr_append_label(pf, lbl_skip);
      label_release(lbl_skip);
      value_release(frame);
      value_release(rval);
    }
    /* copy the values from temporary to local */
    ct = pfile_proc_param_ct_get(proc);
    tvals = MALLOC(sizeof(*tvals) * ct);
    if (!tvals) {
      pfile_log_syserr(pf, ENOMEM);
    } else {
      size_t ii;

      for (ii = 0; ii < ct; ii++) {
        value_t val;

        val = pfile_proc_param_get(proc, ii);
        if (!value_is_const(val)
          && value_dflag_test(val, VARIABLE_DEF_FLAG_IN)) {
          tvals[ii] = pic_var_temp_get_def(pf, value_def_get(val));
          pic_op(pf, OPERATOR_ASSIGN, val, tvals[ii], VALUE_NONE);
        } else {
          tvals[ii] = VALUE_NONE;
        }
      }
      if (PIC_PROC_W_PARAM_NONE != param_in_w) {
        pic_value_move_to_w(pf, tvals[param_in_w]);
      }
      for (ii = ct; ii; ii--) {
        if (tvals[ii-1]) {
          pic_var_temp_release(pf, tvals[ii-1]);
        }
      }
      FREE(tvals);
    }
  }
  if (PIC_PROC_W_PARAM_NONE != param_in_w) {
    value_t val;

    val = pfile_proc_param_get(proc, param_in_w);
    if (value_is_auto(val) || value_is_volatile(val)) {
      pic_op(pf, OPERATOR_ASSIGN, val, VALUE_NONE, VALUE_NONE);
    } else {
      /*
       * if the parameter shares space with an auto or volatile variable
       * go ahead & make the assignment
       */
      variable_t var;

      var = value_variable_get(val);
      if (var) {
        /* do the assignment */
        value_t tmp;

        tmp = value_alloc(var);
        pic_op(pf, OPERATOR_ASSIGN, tmp, VALUE_NONE, VALUE_NONE);
        value_release(tmp);
      }
    }
  }
}

/* pic_proc_leave processing:
 * for re-entrant or indirect functions
 *    copy OUT parameters from the local parameter block into
 *    the system paramter block
 * for re-entrant functions:
 *    decrement _r{procname}
 *    if _r{procname} > 0
 *       pop all local variables from the stack
 */
void pic_proc_leave(pfile_t *pf, pfile_proc_t *proc)
{
  if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)) {
    label_t lbl;

    lbl = pic_label_find(pf, PIC_LABEL_TASK_SUICIDE, BOOLEAN_TRUE);
    (void) pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl);
    label_release(lbl);
  } else {
    size_t return_in_w;

    return_in_w = pic_proc_w_param_get(pf, proc, VARIABLE_DEF_FLAG_OUT);

    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INDIRECT)
      || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)) {
      /* copy OUT parameters to the system parameter block */
      value_t *tval;
      size_t   ct;

      ct = pfile_proc_param_ct_get(proc);
      /* calloc: every element is assigned in the loop below, but the array
       * must be a defined VALUE_NONE even if that loop is ever refactored
       * (gcc -fanalyzer flagged the malloc version on the release loop) */
      tval = CALLOC(ct, sizeof(*tval));
      if (!tval) {
        pfile_log_syserr(pf, ENOMEM);
      } else {
        size_t ii;

        for (ii = 0; ii < ct; ii++) {
          value_t val;

          val = pfile_proc_param_get(proc, ii);
          if (value_dflag_test(val, VARIABLE_DEF_FLAG_OUT)
            && (ii != return_in_w)
            && ((0 == ii)
              || (value_is_volatile(val)
                || value_is_auto(val)))) {
            tval[ii] = pic_var_temp_get_def(pf, value_def_get(val));
            if (0 != ii) {
              pic_op(pf, OPERATOR_ASSIGN, tval[ii], val, VALUE_NONE);
            }
          } else {
            tval[ii] = VALUE_NONE;
          }
        }
        for (ii = ct; ii; ii--) {
          if (tval[ii-1]) {
            pic_var_temp_release(pf, tval[ii-1]);
          }
        }
        FREE(tval);
      }
    }
    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)
        && pic_proc_reentrant_guard_needed(pf, proc)) {
      value_t         rval;
      value_t         frame;
      label_t         lbl_exec;
      label_t         lbl_skip;

      rval = pic_proc_rval_get(pf, proc);
      lbl_skip = pfile_label_alloc(pf, 0);
      lbl_exec   = pfile_label_alloc(pf, 0);
      (void) pic_instr_append_f_d(pf, PIC_OPCODE_DECFSZ, rval, 0, PIC_OPDST_F);
      (void) pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_exec);
      (void) pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_skip);
      (void) pic_instr_append_label(pf, lbl_exec);
      label_release(lbl_exec);
      /* do stuff */
      frame = value_alloc(pfile_proc_frame_get(proc));
#if 0
      pic_memcpy_params_get(pf, memcpy_params);
      pic_instr_append_w_k(pf, PIC_OPCODE_MOVLW, val);
      pic_instr_append_f(pf, PIC_OPCODE_MOVWF, memcpy_params[1], 0);
      vbase_hi = variable_base_get(var, 0) >> 8;
      if (vbase_hi) {
        pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, vbase_hi);
        pic_instr_append_f(pf, PIC_OPCODE_MOVWF, memcpy_params[1], 1);
      } else {
        pic_instr_append_f(pf, PIC_OPCODE_CLRF, memcpy_params[1], 1);
      }
      lbl_stkpop = pic_label_find(pf, PIC_LABEL_STKPOP, BOOLEAN_TRUE);
      pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW,
          pfile_proc_frame_sz_get(proc));
      pic_instr_append_n(pf, PIC_OPCODE_CALL, lbl_stkpop);
      label_release(lbl_stkpop);
      pic_memcpy_params_release(pf, memcpy_params);
#else
      if (frame) {
        size_t  ii;
        value_t stkptr;
        value_t fsr;
        value_t ind;

        stkptr = pic_var_stkptr_get(pf);
        fsr    = pic_fsr_get(pf);
        ind    = pic_indirect_get(pf, PFILE_LOG_ERR, 0);
        if (pic_is_16bit(pf) || pic_is_14bit_hybrid(pf)) {
          pic_fsr_setup(pf, stkptr);
        } else {
          pic_stvar_fsr_mark(pf);
          (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, stkptr, 0, 
            PIC_OPDST_W);
          (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, fsr, 0);
          (void) pic_instr_append(pf, 
            (pic_stk_base < 256) ? PIC_OPCODE_IRP_CLR : PIC_OPCODE_IRP_SET);
        }
        for (ii = pfile_proc_frame_sz_get(proc); ii; ii--) {
          (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, ind, 0, PIC_OPDST_W);
          (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, frame, ii - 1);
          if (ii > 1) {
            (void) pic_instr_append_f_d(pf, PIC_OPCODE_INCF, fsr, 0, 
              PIC_OPDST_F);
          }
        }
        (void) pic_instr_append_f_d(pf, PIC_OPCODE_INCF, fsr, 0, PIC_OPDST_W);
        (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, stkptr, 0);
        value_release(ind);
        value_release(fsr);
        pic_var_stkptr_release(pf, stkptr);
      }
#endif
      (void) pic_instr_append_label(pf, lbl_skip);
      label_release(lbl_skip);
      value_release(frame);
      value_release(rval);
    }
    if ((PIC_PROC_W_PARAM_NONE != return_in_w)
      && (0 != return_in_w)) {
      value_t retval;

      retval = pfile_proc_param_get(proc, return_in_w);
      if (value_is_const(retval)) {
        (void) pic_instr_append_w_k(pf, PIC_OPCODE_MOVLW,
            pfile_proc_param_get(proc, return_in_w));
      } else if (retval) {
        (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF,
            pfile_proc_param_get(proc, return_in_w), 0, PIC_OPDST_W);
      }
    }
    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_NOSTACK)) {
      value_t rval;
      size_t  ii;

      /* this would have been allocated on enter */
      rval = value_alloc(pfile_proc_ret_ptr_get(proc));
      /* PC width, not pointer size -- see the jump above */
      for (ii = pic_is_16bit(pf) ? 3 : 2; ii; ii--) {
        value_t     pcl;
        const char *pcl_name;

        (void) pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, rval, ii - 1, 
          PIC_OPDST_W);
        pcl_name = "{error}";
        switch (ii - 1) {
          case 2: pcl_name = "_pclatu"; break;
          case 1: pcl_name = "_pclath"; break;
          case 0: pcl_name = "_pcl";    break;
        }
        pcl = pfile_value_find(pf, PFILE_LOG_ERR, pcl_name);
        (void) pic_instr_append_f(pf, PIC_OPCODE_MOVWF, pcl, 0);
        value_release(pcl);
      }
      value_release(rval);
    } else {
      (void) pic_instr_append(pf, PIC_OPCODE_RETURN);
    }
  }
}

static void pic_cmd_to_asm(pfile_t *pf, cmd_t cmd)
{
  pic_code_t   code;
  pic_opcode_t op;
  label_t      lbl;
  value_t      val;
  value_t      n;
  unsigned     page_size;

  op        = (pic_opcode_t) cmd_asm_op_get(cmd);
  lbl       = cmd_asm_lbl_get(cmd);
  val       = cmd_asm_val_get(cmd);
  n         = cmd_asm_n_get(cmd);
  page_size = pic_target_page_size_get(pf);

  switch (op) {
    case PIC_OPCODE_DATALO_CLR:
    case PIC_OPCODE_DATALO_SET:
      op = pic_value_datalo_get(pf, val);
      break;
    case PIC_OPCODE_DATAHI_CLR:
    case PIC_OPCODE_DATAHI_SET:
      op = pic_value_datahi_get(pf, val);
      break;
    case PIC_OPCODE_BRANCHLO_CLR:
    case PIC_OPCODE_BRANCHLO_SET:
      op = (label_pc_get(lbl) & page_size)
        ? PIC_OPCODE_BRANCHLO_SET
        : PIC_OPCODE_BRANCHLO_CLR;
      break;
    case PIC_OPCODE_BRANCHHI_CLR:
    case PIC_OPCODE_BRANCHHI_SET:
      op = (label_pc_get(lbl) & (2 * page_size))
        ? PIC_OPCODE_BRANCHHI_SET
        : PIC_OPCODE_BRANCHHI_CLR;
      break;
    case PIC_OPCODE_MOVLB:
      if (!value_is_const(val)) {
        n = pfile_constant_get(pf, 
                variable_base_get(value_variable_get(val), 0)
                / pic_target_bank_size_get(pf),
                0);
        val = VALUE_NONE;
      }
      break;
    default:
      break;
  }
  if (cmd_asm_flag_test(cmd, PIC_CODE_FLAG_NO_OPTIMIZE)) {
    pic_instr_default_flag_set(pf, PIC_CODE_FLAG_NO_OPTIMIZE);
  }
  code = pic_instr_alloc(pf, LABEL_NONE, op);
  pic_code_cmd_set(code, cmd);
  pic_code_flag_set_all(code, cmd_asm_flag_get_all(cmd));
  pic_code_brdst_set(code, lbl);
  pic_code_dst_set(code, (pic_opdst_t) cmd_asm_opdst_get(cmd));
  pic_code_literal_set(code, n);
  pic_code_value_set(code, val);
  pic_code_ofs_set(code, cmd_asm_valofs_get(cmd));
  if (cmd_asm_flag_test(cmd, PIC_CODE_FLAG_NO_OPTIMIZE)) {
    pic_instr_default_flag_clr(pf, PIC_CODE_FLAG_NO_OPTIMIZE);
  }
  pic_instr_bank_op_linear_try_record(pf, code);
}


/*
 * NAME
 *   pic_cmd_out
 *
 * DESCRIPTION
 *   convert a cmd_t to one or more PIC instructions
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   cmd_ptr  : command to convert
 */
void pic_cmd_out(pfile_t *pf, cmd_t *cmd_ptr)
{
  cmd_t      cmd_nxt;
  cmd_t      cmd;
  value_t    val;
  pic_code_t code_first;
  pfile_pos_t pos;


  code_first = pic_code_list_tail_get(pf);
  cmd = *cmd_ptr;
  pic_state.in_isr_flag = cmd_flag_test(cmd, CMD_FLAG_INTERRUPT);

  pos.line = cmd_line_get(cmd);
  pos.src  = cmd_source_get(cmd);
  pfile_statement_start_set(pf, &pos);
  /* E2: the access recorder needs the command identity for its site id,
   * expression ordinal and line annotation (A7/A15). */
  pic_access_cmd_set(pf, cmd);
  /* this is probably a hack, but it's also an easy way to get the
   * optimization type into the pic generation code without having
   * to modify every single function! */
  if (cmd_flag_test(cmd, CMD_FLAG_SPEED)) {
    pfile_flag_set(pf, PFILE_FLAG_CMD_SPEED);
  } else {
    pfile_flag_clr(pf, PFILE_FLAG_CMD_SPEED);
  }

  if ((CMD_TYPE_PROC_ENTER != cmd_type_get(cmd)) && cmd_label_get(cmd)) {
    (void) pic_instr_append_label(pf, cmd_label_get(cmd));
  }
  cmd_nxt = cmd_link_get(cmd);
  val = cmd_opval2_get(cmd);
  if (!val) {
    val = cmd_opval1_get(cmd);
  }
  if (value_is_const(val)
      && (((OPERATOR_ANDB == cmd_optype_get(cmd))
          && !(value_const_get(val) & (value_const_get(val) - 1))))
      && (CMD_TYPE_BRANCH == cmd_type_get(cmd_nxt))
      && (0 == memcmp(value_name_get(cmd_opdst_get(cmd)), "_t", 2))
      && (value_is_same(cmd_opdst_get(cmd), cmd_brval_get(cmd_nxt)))) {
    /* this is a special case:
     *   bittst [tmp], [x], [constant bit]
     *   branch [true|false] [tmp] [dst]
     *   ..or..
     *   andb [tmp], [x], [constant bit]
     *   branch [true|false] [tmp] [dst]
     *
     * since andb x,0x80  --> bittst x,7
     */
    variable_const_t n;
    variable_const_t bit;

    n = value_const_get(val);
    for (bit = 0;
         0 != (n >>= 1);
         bit++)
      ; /* null body */
    val = pfile_constant_get(pf, bit, VARIABLE_DEF_NONE);
    if (val) {
      pic_last_values_reset();
      pic_brtest_out(pf, cmd_opval1_get(cmd), val,
          cmd_brcond_get(cmd_nxt));
      pic_branch(pf, cmd_nxt, cmd_brtype_get(cmd_nxt), CMD_BRANCHCOND_NONE,
          cmd_brdst_get(cmd_nxt), 0, 0, 0);
      value_release(val);
    }
    *cmd_ptr = cmd_nxt;
    cmd = cmd_nxt;
  } else if ((CMD_TYPE_OPERATOR == cmd_type_get(cmd))
    && (operator_is_relation(cmd_optype_get(cmd))
      || (OPERATOR_LOGICAL == cmd_optype_get(cmd))
      || (OPERATOR_NOTL == cmd_optype_get(cmd))
      || (OPERATOR_CMPB == cmd_optype_get(cmd)))
    && (CMD_TYPE_BRANCH == cmd_type_get(cmd_link_get(cmd)))
    && value_is_same(cmd_opdst_get(cmd), cmd_brval_get(cmd_link_get(cmd)))
    && (CMD_BRANCHCOND_NONE != cmd_brcond_get(cmd_link_get(cmd)))) {
    pic_last_values_reset();
    pic_branch_cond(pf, cmd);
    *cmd_ptr = cmd_nxt;
    cmd = cmd_nxt;
  } else {
    switch (cmd_type_get(cmd)) {
      case CMD_TYPE_ASM:
        pic_cmd_to_asm(pf, cmd);
        break;
      case CMD_TYPE_OPERATOR:
        /* pic_cmd_optimize() strips the temp destination from
         * test/branch pairs (`tmp = expr' + `branch tmp'), expecting
         * the combined branch-cond path above to consume both. Later
         * passes (cmd_opt_branch et al.) may still delete the branch
         * (e.g. an IF whose body optimizes away), stranding the
         * destination-less test here. Its result has no consumer, so
         * emit nothing. */
        if (!cmd_opdst_get(cmd)
            && (operator_is_relation(cmd_optype_get(cmd))
              || (OPERATOR_ASSIGN == cmd_optype_get(cmd))
              || (OPERATOR_LOGICAL == cmd_optype_get(cmd))
              || (OPERATOR_NOTL == cmd_optype_get(cmd))
              || (OPERATOR_CMPB == cmd_optype_get(cmd)))) {
          pic_last_values_reset();
          break;
        }
        pic_op(pf, cmd_optype_get(cmd), cmd_opdst_get(cmd),
            cmd_opval1_get(cmd), cmd_opval2_get(cmd));
        break;
      case CMD_TYPE_BRANCH:
        pic_last_values_reset();
        pic_branch(pf, cmd, cmd_brtype_get(cmd), cmd_brcond_get(cmd),
            cmd_brdst_get(cmd), cmd_brval_get(cmd), cmd_brproc_get(cmd),
            cmd_brproc_params_get(cmd));
        break;
      case CMD_TYPE_NOP:
        (void) pic_instr_append(pf, PIC_OPCODE_NOP);
        break;
      case CMD_TYPE_SLEEP:
        (void) pic_instr_append(pf, PIC_OPCODE_SLEEP);
        break;
      case CMD_TYPE_END:
        pic_end(pf);
        break;
      case CMD_TYPE_ISR_CLEANUP:
        pic_last_values_reset();
        pic_isr_cleanup(pf);
        break;
      case CMD_TYPE_PROC_ENTER:
        pic_last_values_reset();
        pic_proc_enter(pf, cmd_proc_get(cmd));
        break;
      case CMD_TYPE_PROC_LEAVE:
        pic_last_values_reset();
        pic_proc_leave(pf, cmd_proc_get(cmd));
        break;
	  case CMD_TYPE_BLOCK_END:
		pic_last_values_reset(); 
		break;
	  case CMD_TYPE_BLOCK_START:
	  case CMD_TYPE_STATEMENT_END:
      case CMD_TYPE_LABEL:
      case CMD_TYPE_COMMENT:
      case CMD_TYPE_LOG:
        break;
      case CMD_TYPE_USEC_DELAY:
        pic_delay_create(pf, cmd_usec_delay_get(cmd));
        break;
      case CMD_TYPE_ASSERT:
        /* put in a dummy opcode */
        (void) pic_instr_append(pf, PIC_OPCODE_NOP);
        break;
    }
  }
  for (code_first = (code_first)
         ? pic_code_next_get(code_first) : pic_code_list_head_get(pf);
      code_first;
      code_first = pic_code_next_get(code_first)) {
    pic_code_cmd_set(code_first, cmd);
  }
}



/*
 * NAME
 *   pic_code_label_find
 *
 * DESCRIPTION
 *   find a label in the code
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   lbl      : label to find
 *
 * RETURN
 *   the code node, or PIC_CODE_NONE
 */
pic_code_t pic_code_label_find(pfile_t *pf, const label_t lbl)
{
  pic_code_t code;

  code = label_code_get(lbl);
  if (PIC_CODE_NONE == code) {
    /*
     * this is a direct user jump, try to find the location 
     * note: I cannot simply cache the result in the label
     * as it might move during various optimizations
     */
    for (code = pic_code_list_head_get(pf);
         code && (pic_code_pc_get(code) < label_pc_get(lbl));
         code = pic_code_next_get(code))
      ; /* empty body */
    if (pic_code_pc_get(code) != label_pc_get(lbl)) {
      code = PIC_CODE_NONE;
    }
  }
  return code;
}

static int pic_tag_dump(pfile_t *pf, pfile_write_t where,
  const char *pre, const char *name, unsigned tag_n,
  COD_symbol_type_t type, unsigned value, boolean_t COD_add)
{
  const char *fmt;
  int         sz;

  fmt = tag_n ? "%s__%s_%u" : "%s%s";
  sz = pfile_write(pf, where, fmt, pre, name, tag_n);
  if (COD_add && (-1 != sz)) {
    COD_directory_t *dir;
    char            *lbl;

    if (0 == sz) {
      /*
       *  `where' isn't open, so make an appropriate guess
       *  14 = 3 underscores + 10 digits for n, which would be
       *  truly odd
       */
      sz = strlen(pre) + strlen(name) + 14;
    }
    dir = pfile_COD_dir_get(pf);
    lbl = MALLOC(1 + sz);
    if (lbl) {
      sprintf(lbl, fmt, pre, name, tag_n);
      COD_symbol_entry_add(dir, (uchar *) lbl, type, (ushort) value);
      FREE(lbl);
    }
  }
  return sz;
}

static int pic_variable_tag_dump(pfile_t *pf, pfile_write_t where,
  variable_t var, boolean_t COD_add)
{
  return pic_tag_dump(pf, where, "v_", variable_name_get(var),
    variable_tag_n_get(var),
    variable_is_const(var)
    ? COD_SYMBOL_TYPE_CONSTANT : COD_SYMBOL_TYPE_ADDRESS,
    (unsigned) (variable_is_const(var)
      ? variable_const_get(var, variable_def_get(var), 0)
      : variable_base_get(var, 0)), COD_add);
}

static int pic_label_tag_dump(pfile_t *pf, pfile_write_t where,
  label_t lbl, boolean_t COD_add)
{
  return pic_tag_dump(pf, where, "l_", label_name_get(lbl),
    label_tag_n_get(lbl),
    COD_SYMBOL_TYPE_ADDRESS, label_pc_get(lbl), COD_add);
}

static void pic_bitstate_dump(pfile_t *pf, pfile_write_t where,
    pic_bitstate_t st, char set, char clr)
{
  char ch;

  ch = '!';
  switch (st) {
    case PIC_BITSTATE_UNKNOWN:       ch = '-'; break;
    case PIC_BITSTATE_SET:           ch = set; break;
    case PIC_BITSTATE_CLR:           ch = clr; break;
    case PIC_BITSTATE_INDETERMINATE: ch = '?'; break;
  }
  pfile_write(pf, where, "%c", ch);
}

static void pic_variable_name_write(pfile_t *pf, pfile_write_t where,
    variable_t var)
{
  const char *fmt;

  fmt = (variable_tag_n_get(var)) ? "%s%u" : "%s";
  pfile_write(pf, where, fmt, variable_name_get(var),
      variable_tag_n_get(var));
}

static void pic_obj_write_byte(pfile_t *pf, pic_pc_t pc, unsigned char data)
{
  pfile_write_hex(pf, pc, data & 0xff);
  if (pc < 0x10000UL) {
    COD_code_entry_add(pfile_COD_dir_get(pf), (ushort) pc, data);
  }
}

static void pic_obj_write(pfile_t *pf, const pic_code_t code,
    uchar smod, unsigned pc, pic_code_to_pcode_t *pcode)
{
  size_t ii;

  cmd_t cmd;
  uchar  file_no;
  ushort line_no;

  cmd = pic_code_cmd_get(code);
  file_no = pfile_source_file_no_get(cmd_source_get(cmd));
  line_no = cmd_line_get(cmd);

  if ((uchar) -1 == file_no) {
    file_no = 0;
  }
  COD_line_symbol_entry_add(pfile_COD_dir_get(pf),
      file_no,
      smod,
      line_no,
      (pic_is_16bit(pf)) ? pc : pc / 2);
  if (pcode) {
    for (ii = 0; ii < pcode->ct; ii++) {
      pic_obj_write_byte(pf, 2 * ii + pc,
          pcode->code[ii] & 0xff);
      pic_obj_write_byte(pf, 2 * ii + pc + 1,
          (pcode->code[ii] >> 8) & 0xff);
    }
  }
}

static boolean_t pic_opcode_is_literal(pic_opcode_t op)
{
  boolean_t rc;

  rc = BOOLEAN_FALSE;
  switch (op)
  {
    case PIC_OPCODE_ADDLW:
    case PIC_OPCODE_ANDLW:
    case PIC_OPCODE_IORLW:
    case PIC_OPCODE_MOVLW:
    case PIC_OPCODE_MULLW:
    case PIC_OPCODE_RETLW:
    case PIC_OPCODE_SUBLW:
    case PIC_OPCODE_XORLW:
      rc = BOOLEAN_TRUE;
      break;
    case PIC_OPCODE_ORG:
    case PIC_OPCODE_END:
    case PIC_OPCODE_NONE:
    case PIC_OPCODE_TRIS:
    case PIC_OPCODE_ADDWF:
    case PIC_OPCODE_ADDWFc:
    case PIC_OPCODE_ANDWF:
    case PIC_OPCODE_COMF:
    case PIC_OPCODE_DECF:
    case PIC_OPCODE_DCFSNZ:
    case PIC_OPCODE_DECFSZ:
    case PIC_OPCODE_INCF:
    case PIC_OPCODE_INCFSZ:
    case PIC_OPCODE_INFSNZ:
    case PIC_OPCODE_IORWF:
    case PIC_OPCODE_MOVF:
    case PIC_OPCODE_RLF:
    case PIC_OPCODE_RLCF:
    case PIC_OPCODE_RLNCF:
    case PIC_OPCODE_RRF:
    case PIC_OPCODE_RRCF:
    case PIC_OPCODE_RRNCF:
    case PIC_OPCODE_SUBFWB:
    case PIC_OPCODE_SUBWF:
    case PIC_OPCODE_SUBWFB:
    case PIC_OPCODE_SWAPF:
    case PIC_OPCODE_XORWF:
    case PIC_OPCODE_CLRF:
    case PIC_OPCODE_CPFSEQ:
    case PIC_OPCODE_CPFSGT:
    case PIC_OPCODE_CPFSLT:
    case PIC_OPCODE_MOVWF:
    case PIC_OPCODE_MULWF:
    case PIC_OPCODE_NEGF:
    case PIC_OPCODE_SETF:
    case PIC_OPCODE_TSTFSZ:
    case PIC_OPCODE_BCF:
    case PIC_OPCODE_BSF:
    case PIC_OPCODE_BTFSC:
    case PIC_OPCODE_BTFSS:
    case PIC_OPCODE_BTG:
    case PIC_OPCODE_BC:
    case PIC_OPCODE_BN:
    case PIC_OPCODE_BNC:
    case PIC_OPCODE_BNN:
    case PIC_OPCODE_BNOV:
    case PIC_OPCODE_BNZ:
    case PIC_OPCODE_BOV:
    case PIC_OPCODE_BZ:
    case PIC_OPCODE_BRA:
    case PIC_OPCODE_RCALL:
    case PIC_OPCODE_CALL:
    case PIC_OPCODE_GOTO:
    case PIC_OPCODE_CLRW:
    case PIC_OPCODE_CLRWDT:
    case PIC_OPCODE_DAW:
    case PIC_OPCODE_NOP:
    case PIC_OPCODE_OPTION:
    case PIC_OPCODE_POP:
    case PIC_OPCODE_PUSH:
    case PIC_OPCODE_RESET:
    case PIC_OPCODE_RETURN:
    case PIC_OPCODE_RETFIE:
    case PIC_OPCODE_SLEEP:
    case PIC_OPCODE_LFSR:
    case PIC_OPCODE_MOVFF:
    case PIC_OPCODE_MOVLB:
    case PIC_OPCODE_MOVLP:
    case PIC_OPCODE_MOVLP_NOP:
    case PIC_OPCODE_TBLRD:
    case PIC_OPCODE_TBLWT:
    case PIC_OPCODE_DATALO_SET:
    case PIC_OPCODE_DATALO_CLR:
    case PIC_OPCODE_DATAHI_SET:
    case PIC_OPCODE_DATAHI_CLR:
    case PIC_OPCODE_IRP_SET:
    case PIC_OPCODE_IRP_CLR:
    case PIC_OPCODE_BRANCHLO_SET:
    case PIC_OPCODE_BRANCHLO_CLR:
    case PIC_OPCODE_BRANCHLO_NOP:
    case PIC_OPCODE_BRANCHHI_SET:
    case PIC_OPCODE_BRANCHHI_CLR:
    case PIC_OPCODE_BRANCHHI_NOP:
    case PIC_OPCODE_DB:
      break;
  }
  return rc;
}

static size_t pic_add_access_or_banked(pfile_t *pf, pic_code_t code)
{
  size_t sz;

  sz = 0;
  if (pic_is_16bit(pf)
    && pic_code_value_get(code)
    && !pic_opcode_is_literal(pic_code_op_get(code))
    && (PIC_OPCODE_LFSR != pic_code_op_get(code))) {
    sz = pfile_write(pf, pfile_write_asm, ",%s",
      value_is_shared(pic_code_value_get(code))
      ? "v__access"
      : "v__banked");
  }
  return sz;
}

void pic_code_dump(pfile_t *pf, const pic_code_t code)
{
  const char         *comma;
  int                 sz;
  label_t             lbl;
  boolean_t           need_cr;
  pic_code_to_pcode_t pcode;
  boolean_t           in_comment;

  in_comment = BOOLEAN_FALSE;
  if (PIC_OPCODE_DB == pic_code_op_get(code)) {
    const uchar *data;
    size_t       data_sz;
    size_t       ii;
    cmd_t        cmd;
    pic_pc_t     pc;

    cmd     = pic_code_cmd_get(code);
    data_sz = cmd_asm_data_sz_get(cmd);
    data    = cmd_asm_data_get(cmd);
    if (!data_sz) {
      data_sz = pic_code_data_sz_get(code);
      data    = pic_code_data_get(code);
    }

    pic_obj_write(pf, code, 
      SMOD_FLAG_SOURCE_LINE | SMOD_FLAG_DEFINITION,
      pic_code_pc_get(code), 0);
    if (pic_is_16bit(pf)) {
      for (ii = 0, pc = pic_code_pc_get(code);
           ii < data_sz;
           ii ++, pc++) {
        pic_obj_write_byte(pf, pc, data[ii]);
      }
      /* we always must write an even number of bytes! */
      if (ii & 0x0001) {
        pic_obj_write_byte(pf, pc, 0);
        pc++;
      }
    } else {
      for (ii = 0, pc = 2 * pic_code_pc_get(code);
           ii < data_sz;
           ii += 2, pc += 2) {
        pic_obj_write_byte(pf, pc, (ii + 1 < data_sz) ? data[ii + 1] : 0);
        pic_obj_write_byte(pf, pc + 1, data[ii]);
      }
    }
    pcode.ct = 0;
  } else {
    if (pic_code_to_pcode(pf, code, &pcode)) {
      pic_obj_write(pf, code, SMOD_FLAG_SOURCE_LINE,
        (pic_is_16bit(pf) ? 1 : 2) * pic_code_pc_get(code), &pcode);
    }
  }


  lbl = pic_code_label_get(code);
  if (label_usage_get(lbl)) {
    sz = pic_label_tag_dump(pf, pfile_write_asm, lbl, BOOLEAN_TRUE);
    pic_last_values_reset();
    need_cr = BOOLEAN_TRUE;
  } else {
    sz = 0;
    need_cr = BOOLEAN_FALSE;
  }
  if ((PIC_OPCODE_NONE != pic_code_op_get(code))
    && (pfile_flag_test(pf, PFILE_FLAG_DEBUG_COMPILER)
      || ((PIC_OPCODE_BRANCHLO_NOP != pic_code_op_get(code))
        && (PIC_OPCODE_BRANCHHI_NOP != pic_code_op_get(code))))) {
    need_cr = BOOLEAN_TRUE;
    sz += pfile_write(pf, pfile_write_asm,
        "%*s%-" STRINGIZE(PIC_OPCODE_COLUMN_SZ) "s ",
        (sz < (PIC_LABEL_COLUMN_SZ - 1))
        ? (PIC_LABEL_COLUMN_SZ - 1)- sz : 1, " ",
        pic_opcode_str(pic_code_op_get(code)));
    if (PIC_OPCODE_DB == pic_code_op_get(code)) {
      const uchar *data;
      size_t       data_sz;
      cmd_t        cmd;
      size_t       ii;

      cmd     = pic_code_cmd_get(code);
      data_sz = cmd_asm_data_sz_get(cmd);
      data    = cmd_asm_data_get(cmd);
      if (!data_sz) {
        data_sz = pic_code_data_sz_get(code);
        data    = pic_code_data_get(code);
      }
      for (ii = 0; ii < data_sz; ii++) {
        if (ii && !(ii & 0x07)) {
          pfile_write(pf, pfile_write_asm,
            "\n%*s%-" STRINGIZE(PIC_OPCODE_COLUMN_SZ) "s ",
            (PIC_LABEL_COLUMN_SZ - 1), " ",
            pic_opcode_str(pic_code_op_get(code)));
        }
        pfile_write(pf, pfile_write_asm, "%s0x%02x",
          (ii & 0x07) ? "," : "", data[ii]);
      }
      if (ii & 0x0001) {
        pfile_write(pf, pfile_write_asm, ",0x00");
      }
    } else {
      value_t val;
      value_t bofs;
      size_t  ofs;

      comma = "";
      val = pic_code_value_get(code);
      ofs = pic_code_ofs_get(code);
      bofs = val ? value_baseofs_get(val) : VALUE_NONE;
      if (bofs && value_is_const(bofs)) {
        ofs += (size_t) value_const_get(bofs);
      }

      if (val && (PIC_OPCODE_LFSR != pic_code_op_get(code))) {
        variable_t master;
        variable_t var;
        variable_t show;
        boolean_t  is_indirect;

        if (value_is_indirect(val)) {
          /* this is an array, so use the _ind register */
          val = pic_indirect_get(pf, PFILE_LOG_ERR, 0);
          is_indirect = BOOLEAN_TRUE;
          assert(val);
        } else {
          value_lock(val);
          is_indirect = BOOLEAN_FALSE;
        }
        var    = value_variable_get(val);
        master = variable_master_get(var);

        if (variable_dflag_test(var, VARIABLE_DEF_FLAG_BIT) && master) {
          show = master;
          ofs += variable_bit_offset_get(var) / 8;
          ofs += variable_base_real_get(var, 0);
        } else {
          show = var;
        }
        /* Match pic_code_value_operand_for_pcode: use the raw numeric path only
         * for const with no backing variable; pool consts need tag dump. */
        if ((!value_is_const(val) || var)
            && (variable_name_get(show) || variable_tag_n_get(show))) {
          if (pic_code_flag_test(code, PIC_CODE_FLAG_LABEL_HIGH)) {
            sz += pfile_write(pf, pfile_write_asm, "HIGH ");
          } else if (pic_code_flag_test(code, PIC_CODE_FLAG_LABEL_UPPER)) {
            sz += pfile_write(pf, pfile_write_asm, "UPPER ");
          }
          sz += pic_variable_tag_dump(pf, pfile_write_asm, show, BOOLEAN_FALSE);
        } else {
          sz += pfile_write(pf, pfile_write_asm, "%u",
              (unsigned) value_const_get(val));
        }
        if (ofs && !is_indirect) {
          /* make sure we're not accessing data out of range! */
          /* assert(ofs < variable_sz_get(var)); */
          sz += pfile_write(pf, pfile_write_asm, "+%u", ofs);
        }
        if (value_dflag_test(val, VARIABLE_DEF_FLAG_BIT)) {
          if ((PIC_OPCODE_DATALO_SET != pic_code_op_get(code))
            && (PIC_OPCODE_DATALO_CLR != pic_code_op_get(code))
            && (PIC_OPCODE_DATAHI_SET != pic_code_op_get(code))
            && (PIC_OPCODE_DATAHI_CLR != pic_code_op_get(code))) {
            sz += pfile_write(pf, pfile_write_asm, ", %u",
                value_bit_offset_get(val) & 0x07);
          }
          sz += pic_add_access_or_banked(pf, code);
          sz += pfile_write(pf, pfile_write_asm, " ; ");
          pic_variable_name_write(pf, pfile_write_asm, var);
          in_comment = BOOLEAN_TRUE;
        }
        if (PIC_OPDST_NONE != pic_code_dst_get(code)) {
          sz += pfile_write(pf, pfile_write_asm, ",%c",
              (PIC_OPDST_W == pic_code_dst_get(code)) ? 'w' : 'f');
        }
        comma = ", ";
        value_release(val);
      }
      if (PIC_OPCODE_LFSR == pic_code_op_get(code)) {
        sz += pfile_write(pf, pfile_write_asm, "%u,",
          pic_code_fsr_n_get(code));
        sz += pic_variable_tag_dump(pf, pfile_write_asm, 
          value_variable_get(val), BOOLEAN_FALSE);
        if (ofs) {
          sz += pfile_write(pf, pfile_write_asm, "+%u", ofs);
        }
      }
      if (!in_comment && pic_code_literal_get(code)) {
        value_t lit;

        lit = pic_code_literal_get(code);
        if ((PIC_OPCODE_TBLRD == pic_code_op_get(code))
          || (PIC_OPCODE_TBLWT == pic_code_op_get(code))) {
          const char *tr;

          tr = "";
          switch ((pic_tblptr_change_t) value_const_get(lit)) {
            case PIC_TBLPTR_CHANGE_NONE:     tr = "*"; break;
            case PIC_TBLPTR_CHANGE_POST_INC: tr = "*+"; break;
            case PIC_TBLPTR_CHANGE_POST_DEC: tr = "*-"; break;
            case PIC_TBLPTR_CHANGE_PRE_INC:  tr = "+*"; break;
          }
          sz += pfile_write(pf, pfile_write_asm, "%s", tr);
        } else {
          if (value_name_get(lit)
              && !variable_is_array(value_variable_get(lit))) {
            sz += pfile_write(pf, pfile_write_asm, "%s", comma);
            sz += pic_variable_tag_dump(pf, pfile_write_asm,
              value_variable_get(lit), BOOLEAN_FALSE);
          } else if (PIC_OPCODE_ORG == pic_code_op_get(code)) {
            variable_const_t n;

            n = value_const_get(lit);
            sz += pfile_write(pf, pfile_write_asm, "%s%lu", comma,
                (unsigned long) n);
#if 1
          } else if ((PIC_OPCODE_ORG != pic_code_op_get(code))
              && (PIC_OPCODE_LFSR != pic_code_op_get(code))) {
            sz += pfile_write(pf, pfile_write_asm, "%s%lu", comma,
                (unsigned long) (value_const_get(lit) & 0xff));
          } else {
            sz += pfile_write(pf, pfile_write_asm, "%s%lu", comma,
                (unsigned long) value_const_get(lit));
#endif
          }
        }
      }
      if (!in_comment && pic_code_brdst_get(code)) {
        const char *modifier;

        modifier = "";
        switch (pic_code_ofs_get(code)) {
          case 0:                      break;
          case 1: modifier = "HIGH ";  break;
          case 2: modifier = "UPPER "; break;
        }
        sz += pfile_write(pf, pfile_write_asm, "%s", modifier);
        sz += pic_label_tag_dump(pf, pfile_write_asm,
          pic_code_brdst_get(code), BOOLEAN_FALSE);
      }
    }
    if (!in_comment) {
      sz += pic_add_access_or_banked(pf, code);
    }
    if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_COMPILER)) {
      size_t                 ii;
      if (sz < 60) {
        pfile_write(pf, pfile_write_asm, "%*s", 60 - sz, "");
      }
      /*pfile_write(pf, pfile_write_asm, " %p", code);*/
      pfile_write(pf, pfile_write_asm, "; %2u %c%c ",
          pic_code_depth_get(code),
          pic_code_flag_test(code, PIC_CODE_FLAG_NO_OPTIMIZE)
            ? '-' : 'O',
          pic_code_flag_test(code, PIC_CODE_FLAG_VISITED)
            ? 'V' : '-');
      if (pic_is_16bit(pf) || pic_is_14bit_hybrid(pf)) {
        uchar bsr;

        bsr = pic_code_bsr_get(code);
        if (PIC_BSR_UNKNOWN == bsr) {
          pfile_write(pf, pfile_write_asm, "bsr(UN)");
        } else if (PIC_BSR_INDETERMINATE == bsr) {
          pfile_write(pf, pfile_write_asm, "bsr(IN)");
        } else {
          pfile_write(pf, pfile_write_asm, "bsr(%02x)",
              pic_code_bsr_get(code));
        }
        if (pic_is_14bit_hybrid(pf)) {
          pic_pclath_state_t pclath;

          pic_code_pclath_get(code, &pclath);
          if (PIC_PCLATH_UNKNOWN == pclath.before) {
            pfile_write(pf, pfile_write_asm, " pclath(UN)");
          } else if (PIC_PCLATH_INDETERMINATE == pclath.before) {
            pfile_write(pf, pfile_write_asm, " pclath(IN)"); 
          } else {
            pfile_write(pf, pfile_write_asm, " pclath(%02x)", pclath.before);
          }
        }
      } else {
        pic_databits_state_t   dbits;
        pic_branchbits_state_t brbits;

        pic_code_databits_get(code, &dbits);
        pic_code_branchbits_get(code, &brbits);
        pic_bitstate_dump(pf, pfile_write_asm, dbits.before.rp1, 'R', 'r');
        pic_bitstate_dump(pf, pfile_write_asm, dbits.before.rp0, 'S', 's');
        pfile_write(pf, pfile_write_asm, " ");
        pic_bitstate_dump(pf, pfile_write_asm, dbits.action.rp1, 'R', 'r');
        pic_bitstate_dump(pf, pfile_write_asm, dbits.action.rp0, 'S', 's');
        pfile_write(pf, pfile_write_asm, " [");
        pic_bitstate_dump(pf, pfile_write_asm, brbits.before.pclath4, 'H', 'h');
        pic_bitstate_dump(pf, pfile_write_asm, brbits.before.pclath3, 'L', 'l');
        pfile_write(pf, pfile_write_asm, " ");
        pic_bitstate_dump(pf, pfile_write_asm, brbits.action.pclath4, 'H', 'h');
        pic_bitstate_dump(pf, pfile_write_asm, brbits.action.pclath3, 'L', 'l');
        pfile_write(pf, pfile_write_asm, "]");
      }
      pfile_write(pf, pfile_write_asm, " %04x", pic_code_pc_get(code));
      for (ii = 0; ii < pcode.ct; ii++) {
        pfile_write(pf, pfile_write_asm, " %02x%02x",
          (unsigned char) (pcode.code[ii] >> 8),
          (unsigned char) (pcode.code[ii] & 0xff));
      }
      if (pic_code_w_value_get(code)) {
        pfile_write(pf, pfile_write_asm, "\n%60s; W = ", "");
        pic_variable_tag_dump(pf, pfile_write_asm,
          value_variable_get(pic_code_w_value_get(code)), BOOLEAN_FALSE);
      }
    }
  }
  if (need_cr) {
    pfile_write(pf, pfile_write_asm, "\n");
  }
}

static void pic_eeprom_or_id_dump(pfile_t *pf, value_t eeprom_or_id,
  const char *name,
  const char *name_base,
  const char *name_used,
  const char *comment)
{
  value_t sz;
  value_t cur;
  value_t data;

  /* the argument is NOT consumed: pic_cmd_dump owns the three block values
   * and releases them after the dumps (pic_config_dump has always worked
   * that way). This function used to release its argument and then reuse
   * the slot for an internal lookup, so pic_cmd_dump's release was a
   * DOUBLE release -- silently a no-op while freed cache elements failed
   * to resolve, and a refcount underflow once values became region-scoped.
   * The stale-value detector caught it on 21 corpus samples. */
  cur  = eeprom_or_id;
  data = VALUE_NONE;

  sz = pfile_value_find(pf, PFILE_LOG_NONE, name_used);
  if (sz && (value_const_get(sz))) {
    /* dump the eeprom bits */
    unsigned ii;
    value_t  v_base;
    variable_const_t base;

    v_base = pfile_value_find(pf, PFILE_LOG_ERR, name_base);
    base = value_const_get(v_base);
    value_release(v_base);

    pfile_write(pf, pfile_write_asm, "\n; %s data\n\n", comment);
    pfile_write(pf, pfile_write_asm,
      "%*s%-" STRINGIZE(PIC_OPCODE_COLUMN_SZ) "s0x%04x\n",
      PIC_LABEL_COLUMN_SZ - 1, "", "org", value_const_get(cur));
    pfile_write(pf, pfile_write_asm,
      "%*s%-" STRINGIZE(PIC_OPCODE_COLUMN_SZ) "s",
      PIC_LABEL_COLUMN_SZ - 1, "", (pic_is_16bit(pf)) ? "db" : "dw");
    data = pfile_value_find(pf, PFILE_LOG_NONE, name);
    value_dereference(data);
    if (!pic_is_16bit(pf)) {
      base *= 2;
    }
    for (ii = 0; ii < value_const_get(sz); ii++) {
      value_t             c;
      variable_const_t    n;

      c = pfile_constant_get(pf, ii, VARIABLE_DEF_NONE);
      value_baseofs_set(data, c);
      value_release(c);
      n = value_const_get(data);
      pfile_write(pf, pfile_write_lst, "%s%u",
          (ii) ? "," : "", n);
      pic_obj_write_byte(pf, base, n);
      base++;
      if (!pic_is_16bit(pf)) {
        pic_obj_write_byte(pf, base, 0);
        base++;
      }
    }
    if (pic_is_16bit(pf) && (base & 0x0001)) {
      pic_obj_write_byte(pf, base, 0);
    }
    pfile_write(pf, pfile_write_lst, "\n");
  }
  value_release(data);           /* the internal lookup, balanced here */
  value_release(sz);
}

static void pic_eeprom_dump(pfile_t *pf, value_t eeprom)
{
  pic_eeprom_or_id_dump(pf, eeprom, 
    PIC_EEPROM, PIC_EEPROM_BASE, PIC_EEPROM_USED,
    "EEPROM");
}

static void pic_id_dump(pfile_t *pf, value_t id)
{
  pic_eeprom_or_id_dump(pf, id, 
    PIC_ID, PIC_ID_BASE, PIC_ID_USED, "ID");
}

static void pic_config_dump(pfile_t *pf, value_t config)
{
  if (pfile_flag_test(pf, PFILE_FLAG_BOOT_FUSES)) {
    value_t          fuses;

    fuses = pfile_value_find(pf, PFILE_LOG_ERR, "_fuses");
    if (value_is_array(fuses)) {
      variable_ct_t ii;

      for (ii = 0; ii < value_ct_get(fuses); ii++) {
        variable_const_t    n;
        variable_const_t    base;
        value_t             tfuses;
        value_t             tbase;

        tfuses = value_subscript_set(fuses, ii);
        tbase  = value_subscript_set(config, ii);

        n    = value_const_get(tfuses);
        base = value_const_get(tbase);
        if (value_sz_get(tfuses) == 2) {
          pic_obj_write_byte(pf, 2 * base,     n & 0xff);
          pic_obj_write_byte(pf, 2 * base + 1, (n >> 8) & 0xff);
        } else if (value_sz_get(tfuses) == 1) {
          pic_obj_write_byte(pf, base, n & 0xff);
        }
        value_release(tbase);
        value_release(tfuses);
      }
    } else {
      variable_const_t    n;
      variable_const_t    base;

      n    = value_const_get(fuses);
      base = value_const_get(config);

      pic_obj_write_byte(pf, 2 * base,     n & 0xff);
      pic_obj_write_byte(pf, 2 * base + 1, (n >> 8) & 0xff);
    }
    value_release(fuses);
  }
}


/*
 * NAME
 *   pic_cmd_dump
 *
 * PARAMETERS
 *   pf       : pfile handle
 *   cmd      : first command to dump
 *   first    : TRUE to dump the preamble too
 */
void pic_cmd_dump(pfile_t *pf, const cmd_t cmd, boolean_t first)
{
  const pic_backend_t *be = pic_backend_get(pf);

  if (be) {
    be->cmd_dump(pf, cmd, first);
    return;
  }
  /* if first is TRUE, we need to dump the preamble */
  if (first) {
    pic_stack_depth_get(pf);
    for (pic_state.code_out = pic_code_list_head_get(pf);
         pic_state.code_out && (pic_code_cmd_get(pic_state.code_out) != cmd);
         pic_state.code_out = pic_code_next_get(pic_state.code_out)) {
      pic_code_dump(pf, pic_state.code_out);
    }
  }
  while (pic_state.code_out && (pic_code_cmd_get(pic_state.code_out) == cmd)) {
    pic_code_dump(pf, pic_state.code_out);
    pic_state.code_out = pic_code_next_get(pic_state.code_out);
  }
  if (CMD_NONE == cmd) {
    unsigned stack_depth = 0;

    struct block_ {
      value_t val;
      void   (*dump)(pfile_t *pf, value_t val);
    } block[3] = {
      { VALUE_NONE, pic_eeprom_dump },
      { VALUE_NONE, pic_id_dump     },
      { VALUE_NONE, pic_config_dump }
    };

    /* 
     * for purely aesthetic reasons I'm putting these in numeric order
     * sort using a simple 3-element network sort
     */
    block[0].val = pfile_value_find(pf, PFILE_LOG_NONE, PIC_EEPROM_BASE);
    block[1].val = pfile_value_find(pf, PFILE_LOG_NONE, PIC_ID_BASE);
    block[2].val = pfile_value_find(pf, PFILE_LOG_NONE, "_fuse_base");
#define SWAPIT(x,y) \
    if (value_const_get(x.val) > value_const_get(y.val)) { \
      struct block_ tmp;                                 \
      tmp = x;                                     \
      x   = y;                                     \
      y   = tmp;                                   \
    }
    SWAPIT(block[1],block[2]);
    SWAPIT(block[0],block[2]);
    SWAPIT(block[0],block[1]);
#undef SWAPIT
    block[0].dump(pf, block[0].val);
    block[1].dump(pf, block[1].val);
    block[2].dump(pf, block[2].val);
    value_release(block[0].val);
    value_release(block[1].val);
    value_release(block[2].val);
    pfile_write(pf, pfile_write_asm, "%*s\n", PIC_LABEL_COLUMN_SZ + 2, "end");
    if (!pfile_errct_get(pf)) {
      value_t sz;
      value_t stack_sz;

      sz = pfile_value_find(pf, PFILE_LOG_NONE, "_code_size");
      if (!sz) {
        if (pfile_flag_test(pf, PFILE_FLAG_WARN_BACKEND)) {
          pfile_log(pf, PFILE_LOG_WARN, "Maximum code size is not set!");
        }
      } else {
        pic_code_t ptr;

        ptr = pic_code_list_tail_get(pf);
        pic_blist_info_log(pf);
        if (ptr) {
          unsigned code_sz;

          code_sz = (ptr) 
            ? pic_code_pc_get(ptr) 
              + pic_code_sz_get(ptr, pic_target_cpu_get(pf))
            : 0;
          pfile_log(pf, PFILE_LOG_INFO, PIC_MSG_CODE_USED,
              code_sz, (unsigned) value_const_get(sz),
              pic_is_16bit(pf) ? "bytes" : "words");
          if (code_sz >= value_const_get(sz)) {
            pfile_log(pf, PFILE_LOG_ERR, PIC_MSG_CODE_TOO_BIG);
          }
        }

        /* CMD_NONE is invoked with first==FALSE (see pfile_cmd_dump), so the
         * preamble path did not run pic_stack_depth_get here. Do not use
         * max(pic_code_depth_get): after pic_code_free_unused() some nodes can
         * retain inflated depths from paths that were removed (the walker
         * never lowers depth). pic_stack_depth_get() returns the integrated
         * result (main + tasks + ISR) from a fresh walk. */
        stack_depth = pic_stack_depth_get(pf);
        value_release(sz);
      }
      {
        /* pic_blist_max is a cumulative sum of every pic_data_alloc removal;
         * scope-based reuse re-allocates freed bytes, so it overcounts and can
         * report more than 100% of RAM (e.g. 78 of 64 on 16f630 samples).
         * Report bytes actually occupied in the final layout instead:
         * total minus what is still free on the bank free list. Explicit
         * `at` placements (device shadows, USB buffers) are excluded so
         * the figure means "compiler-allocated", matching the jalv25r9
         * convention the compare dashboard diffs against. */
        unsigned free_bytes = pic_data_bank_free_bytes_get() + pic_blist_placed;

        pfile_log(pf, PFILE_LOG_INFO, PIC_MSG_DATA_USED,
          (pic_blist_total > free_bytes) ? (pic_blist_total - free_bytes) : 0,
          pic_blist_total);
      }
      pfile_log(pf, PFILE_LOG_INFO, PIC_MSG_STACK_AVAIL, (ulong) pic_stk_sz);

       stack_sz = pfile_value_find(pf, PFILE_LOG_NONE, "_stack_size");
      if (!stack_sz) {
          if (pfile_flag_test(pf, PFILE_FLAG_WARN_BACKEND)) {
              pfile_log(pf, PFILE_LOG_WARN, "stack size not set");
          }
      }
      else if (stack_depth > value_const_get(stack_sz)) {
          unsigned before_isr;

          pic_stack_depth_diag_get(&before_isr, 0);
          pfile_log(pf,
              pfile_flag_test(pf, PFILE_FLAG_WARN_STACK_OVERFLOW)
              ? PFILE_LOG_WARN
              : PFILE_LOG_ERR,
              "Hardware stack overflow! "
              "(main+tasks depth %u, total with ISR %u, limit %u)",
              before_isr, stack_depth,
              (unsigned) value_const_get(stack_sz));
      }
      else {
          pfile_log(pf, PFILE_LOG_INFO, "Hardware stack depth %u of %u",
              stack_depth, (unsigned)value_const_get(stack_sz));
      }
      value_release(stack_sz);
    }
  }
}

/*
 * Upper bound accepted for a PIC data-area address.  libpic12 targets have
 * at most 4 KB of GPRs; the limit only exists so a corrupt base address
 * cannot turn the map allocation into a multi-gigabyte request.
 */
#define PIC_DATA_MAP_LIMIT 0x10000UL

/*
 * Cycle tests for the compiler's own singly linked chains.
 *
 * The IR lists are built by append, so a cycle means memory corruption --
 * but a walk that simply trusts the chain would spin forever.  Floyd's
 * tortoise and hare answers the question in O(n) time and O(1) space, with
 * no arbitrary iteration cap that could misfire on a legitimately large
 * program (2 000 nested IF blocks is legal input, not an infinite loop).
 */
static boolean_t pic_proc_chain_cyclic(pfile_proc_t *head)
{
  pfile_proc_t *slow;
  pfile_proc_t *fast;

  slow = head;
  fast = head;
  while (fast) {
    fast = pfile_proc_next(fast);
    if (!fast) {
      return BOOLEAN_FALSE;
    }
    fast = pfile_proc_next(fast);
    slow = pfile_proc_next(slow);
    if (fast && (fast == slow)) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

static boolean_t pic_block_chain_cyclic(pfile_block_t *head)
{
  pfile_block_t *slow;
  pfile_block_t *fast;

  slow = head;
  fast = head;
  while (fast) {
    fast = pfile_block_next(fast);
    if (!fast) {
      return BOOLEAN_FALSE;
    }
    fast = pfile_block_next(fast);
    slow = pfile_block_next(slow);
    if (fast && (fast == slow)) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

static boolean_t pic_variable_chain_cyclic(variable_t head)
{
  variable_t slow;
  variable_t fast;

  slow = head;
  fast = head;
  while (fast) {
    fast = variable_link_get(fast);
    if (!fast) {
      return BOOLEAN_FALSE;
    }
    fast = variable_link_get(fast);
    slow = variable_link_get(slow);
    if (fast && (fast == slow)) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* create a map of all used data areas! the map will show 'v'
 * for volatile, '*' for used and '-' for unused */
static void pic_data_area_map_create(pfile_t *pf)
{
  char           *map;
  pfile_proc_t   *proc;
  pfile_block_t  *blk;
  variable_t      var;
  variable_base_t base;
  variable_base_t lowest;
  variable_base_t highest;  /* EXCLUSIVE end of the used span */
  size_t          map_sz;
  size_t          ii;
  boolean_t       used;

  /* A cycle is a compiler bug, not user input: report it as an internal
   * error and abandon the map rather than truncating it silently (which
   * used to drop BSS clears for everything past the cap). */
  if (pic_proc_chain_cyclic(pfile_proc_root_get(pf))) {
    pfile_log(pf, PFILE_LOG_ERR,
        "internal error: cycle in the procedure list; "
        "data area map not generated");
    return;
  }

  /* Pass 1: the used span.
   *
   * This used the sentinel `0 == highest` to mean "not set yet", which
   * misfired whenever the first variable sat at address 0, and stored a
   * base rather than a base+size, so a variable spanning a 32-byte row
   * could be written past the end of the fixed 1024-byte map.  Both are
   * gone: the span is computed here, then sized from `highest`. */
  lowest  = 0;
  highest = 0;
  used    = BOOLEAN_FALSE;
  for (proc = pfile_proc_root_get(pf); proc; proc = pfile_proc_next(proc)) {
    if (pic_block_chain_cyclic(pfile_proc_block_root_get(proc))) {
      pfile_log(pf, PFILE_LOG_ERR,
          "internal error: cycle in the block list; "
          "data area map not generated");
      return;
    }
    for (blk = pfile_proc_block_root_get(proc);
         blk;
         blk = pfile_block_next(blk)) {
      if (pic_variable_chain_cyclic(pfile_block_variable_get_first(blk))) {
        pfile_log(pf, PFILE_LOG_ERR,
            "internal error: cycle in the variable list; "
            "data area map not generated");
        return;
      }
      for (var = pfile_block_variable_get_first(blk);
           var;
           var = variable_link_get(var)) {
        variable_base_t end;
        variable_sz_t   sz;

        base = variable_base_get(var, 0);
        if (variable_master_get(var) || (VARIABLE_BASE_UNKNOWN == base)) {
          continue;
        }
        sz = variable_sz_get(var);
        if (0 == sz) {
          continue;
        }
        end = base + (variable_base_t) sz;
        if (!used) {
          lowest  = base;
          highest = end;
          used    = BOOLEAN_TRUE;
        } else {
          if (base < lowest) {
            lowest = base;
          }
          if (end > highest) {
            highest = end;
          }
        }
      }
    }
  }
  if (!used) {
    return; /* nothing placed: no map to draw and no BSS to clear */
  }
  if ((ulong) highest > PIC_DATA_MAP_LIMIT) {
    pfile_log(pf, PFILE_LOG_ERR,
        "internal error: data area map request of %lu bytes exceeds the "
        "%lu byte limit", (ulong) highest, PIC_DATA_MAP_LIMIT);
    return;
  }
  /* +32: the debug dump below reads whole 32-byte rows */
  map_sz = (((size_t) highest + 31U) / 32U) * 32U + 32U;
  map = CALLOC(map_sz, 1);
  if (!map) {
    pfile_log_syserr(pf, ENOMEM);
    return;
  }

  /* Pass 2: fill. */
  for (proc = pfile_proc_root_get(pf); proc; proc = pfile_proc_next(proc)) {
    for (blk = pfile_proc_block_root_get(proc);
         blk;
         blk = pfile_block_next(blk)) {
      for (var = pfile_block_variable_get_first(blk);
           var;
           var = variable_link_get(var)) {
        size_t sz;

        base = variable_base_get(var, 0);
        if (variable_master_get(var) || (VARIABLE_BASE_UNKNOWN == base)) {
          continue;
        }
        sz = variable_sz_get(var);
        for (ii = 0; ii < sz; ii++, base++) {
          if (variable_is_volatile(var)) {
            map[base] = 'v';
          } else if (!variable_is_auto(var)) {
            map[base] = 'u';
          } else if (0 == map[base]) {
            map[base] = '*';
          }
        }
      }
    }
  }

  lowest  = (lowest / 32U) * 32U;
  highest = ((highest + 31U) / 32U) * 32U;
  if (pfile_flag_test(pf, PFILE_FLAG_DEBUG_COMPILER)) {
    for (ii = lowest; ii < highest; ii+= 32) {
      char   buf[64];
      int    col;
      size_t jj;

      col = sprintf(buf, "%04lx: ", (ulong) ii);
      for (jj = 0; jj < 32; jj++) {
        if (!(jj & 0x03)) {
          buf[col++] = ' ';
        }
        buf[col++] = map[ii+jj] ? map[ii+jj] : '-';
      }
      buf[col] = 0;
      pfile_log(pf, PFILE_LOG_DEBUG, "%s", buf);
    }
  }
  if (pfile_flag_test(pf, PFILE_FLAG_MISC_CLEAR_BSS)) {
    label_t   lbl_memset;
    value_t   pic_loop;
    size_t    base_addr;

    lbl_memset = pic_label_find(pf, PIC_LABEL_MEMSET, BOOLEAN_TRUE);
    pic_loop   = pic_var_loop_get(pf);

    /* Walk the runs of `*` (used, non-volatile, non-auto) LEFT TO RIGHT and
     * consume each run, so every byte is cleared exactly once.
     *
     * The previous shape measured the run length from every byte, but never
     * advanced past what it had emitted.  When a run was split (anything
     * over 256 bytes) the inner loop created `_pic_bss_<pos>` for the tail,
     * and the outer loop then reached `pos` again and created it a second
     * time: "previously defined", followed by a use-after-release abort.
     * Reproduced at HEAD on a 2.4 kB program under --clear (`_pic_bss_3`),
     * so it was not gated on size or on the old 1024-byte clamp. */
    base_addr = lowest;
    while (base_addr < highest) {
      size_t len;
      size_t pos;

      if ('*' != map[base_addr]) {
        base_addr++;
        continue;
      }
      for (len = 0;
           (base_addr + len < highest) && ('*' == map[base_addr + len]);
           len++)
        ;
      pos = base_addr;
      while (len) {
        size_t clr;

        clr = (len >= 256) ? 256 : len;
        if (clr <= 7) {
          value_t        val;
          variable_def_t def;
          char           bss_name[32];

          def = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
              VARIABLE_DEF_FLAG_VOLATILE, clr);
          sprintf(bss_name, "_pic_bss_%lx", (ulong) pos);
          pfile_value_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL,
              bss_name, def, &val);
          variable_base_set(value_variable_get(val), pos, 0);
          value_assign_ct_bump(val, CTR_BUMP_INCR);
          for (ii = 0; ii < clr; ii++) {
            pic_instr_append_f(pf, PIC_OPCODE_CLRF, val, ii);
          }
          value_release(val);
        } else {
          pic_stvar_fsr_mark(pf);
          if (pic_is_16bit(pf) || pic_is_14bit_hybrid(pf)) {
            pic_fsr0_load_addr(pf, pos);
          } else {
            pic_instr_append_reg_flag(pf,
                (pos & 0x0100) ? PIC_OPCODE_BSF : PIC_OPCODE_BCF,
                "_status", "_irp");
            pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, pos & 0xff);
            pic_instr_append_reg(pf, PIC_OPCODE_MOVWF, "_fsr");
          }
          pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, clr);
          pic_instr_append_f(pf, PIC_OPCODE_MOVWF, pic_loop, 0);
          /* pic_instr_append(pf, PIC_OPCODE_CLRW); */
          pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, 0);
          pic_instr_append_n(pf, PIC_OPCODE_CALL, lbl_memset);
        }
        pos += clr;
        len -= clr;
      }
      base_addr = pos; /* consume the run just emitted */
    }
    pic_var_loop_release(pf, pic_loop);
    label_release(lbl_memset);
  }
  FREE(map);
}


static void pic_preuser_init(pfile_t *pf, label_t lbl_user)
{
  pfile_proc_t *proc;
  value_t       stkptr;
  value_t       task_list;
  value_t       task_active;
  pic_code_t    code_start;
  label_t       lbl;
  value_t       rval;
  unsigned      task_ct;


  code_start = pic_code_list_tail_get(pf);

  lbl = pic_label_find(pf, PIC_LABEL_PREUSER, BOOLEAN_FALSE);
  if (lbl) {
    pic_instr_append_label(pf, lbl);
    label_release(lbl);
  }

  /* any recursive functions need their recursive count cleared */
  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {

    rval = pic_proc_rval_get(pf, proc);
    if (pfile_proc_frame_sz_get(proc) && rval) {
      pic_instr_append_f(pf, PIC_OPCODE_CLRF, rval, 0);
    }
    value_release(rval);
  }
  /* if the software stack is used, the stack pointer must be set */
  stkptr = pfile_value_find(pf, PFILE_LOG_NONE, "_pic_stkptr");
  if (stkptr) {
    pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, pic_stk_base & 0xff);
    pic_instr_append_f(pf, PIC_OPCODE_MOVWF, stkptr, 0);
    pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, pic_stk_base >> 8);
    pic_instr_append_f(pf, PIC_OPCODE_MOVWF, stkptr, 1);
    value_release(stkptr);
  } else {
  }
  /* if the task list is used, the task array
   * & active pointers must be cleared
   * if PFILE_FLAG_MISC_CLEAR_BSS is set, the clearing will be done
   * elsewhere
   */
  if (!pfile_flag_test(pf, PFILE_FLAG_MISC_CLEAR_BSS)) {
    task_list = pfile_value_find(pf, PFILE_LOG_NONE, "_task_list");
    if (task_list) {

      task_ct = 2 * pfile_task_slot_ct_get(pf);
      while (task_ct--) {
        pic_instr_append_f(pf, PIC_OPCODE_CLRF, task_list, task_ct);
      }
      value_release(task_list);
    } else {
    }

    {
      value_t paused = pfile_value_find(pf, PFILE_LOG_NONE, "_task_paused");

      if (paused) {
        unsigned pct = pfile_task_slot_ct_get(pf);

        while (pct--) {
          pic_instr_append_f(pf, PIC_OPCODE_CLRF, paused,
            (variable_sz_t) pct);
        }
        value_release(paused);
      }
    }

    task_active = pfile_value_find(pf, PFILE_LOG_NONE, "_task_active");
    if (task_active) {
      pic_instr_append_f(pf, PIC_OPCODE_CLRF, task_active, 0);
      value_release(task_active);
    } else {
    }
  }
  pic_data_area_map_create(pf);
  /* F2d: the fat-pointer object tables are READ-ONLY constants, so they are
   * written after the clear-BSS pass (which would otherwise erase them) and
   * before the entry -- the dispatch assumes they are valid from the start. */
  pic_fat_desc_fill_emit(pf);
  /* if PFILE_FLAG_CLEAR_BSS is set we're going to assume it produced
   * some code, otherwise the program is too trivial */
  if ((pic_code_list_tail_get(pf) != code_start)
      || pfile_flag_test(pf, PFILE_FLAG_MISC_CLEAR_BSS)) {
    /* code was generated, so create the label */
    label_release(pic_label_find(pf, PIC_LABEL_PREUSER, BOOLEAN_TRUE));
    pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_user);
  }
}

static variable_t pic_lookup_label_variable(variable_t var);

label_t pic_lookup_label_find(pfile_t *pf, variable_t var, unsigned flags)
{
  size_t        sz;
  label_t       lbl;
  char         *name;
  const char   *vnm;

  var = pic_lookup_label_variable(var);
  vnm = variable_name_get(var);
  if (!vnm) {
    return LABEL_NONE;
  }
  sz = 20 + strlen(vnm); /* '_lookup_' + name + '_' + 10-digit tag + NUL */
  name = MALLOC(sz);
  lbl = LABEL_NONE;
  if (name) {
    const char *fmt;

    fmt = variable_tag_n_get(var)
      ? "_%s_%s_%u"
      : "_%s_%s";
    sprintf(name, fmt,
        (flags & PIC_LOOKUP_LABEL_FIND_FLAG_DATA) ? "data" : "lookup",
      vnm, variable_tag_n_get(var));

    lbl = pic_label_find(pf, name, (flags & PIC_LOOKUP_LABEL_FIND_FLAG_ALLOC));
    FREE(name);
  }
  return lbl;
}

/*
 * create all of the lookup tables. this is done simply:
 * 1. create an array with all of the lookup tables & sizes
 * 2. sort by size
 * 3. create the tables, largest to smallest adjusting the PC
 *    as necessary when crossing a 256 byte boundary
 */

typedef struct pic_lookup_inf_ {
  variable_t var;
  size_t     sz;
} pic_lookup_inf_t;

static int lookup_inf_cmp(const void *A, const void *B)
{
  const pic_lookup_inf_t *a = A;
  const pic_lookup_inf_t *b = B;

  return (a->sz < b->sz) - (a->sz > b->sz);
}

/* A byref scalar view (`at` alias) of a const literal is a lookup variable
 * with no data of its own: its ROM bytes live in its flash-const master.
 * Return the variable that owns the bytes, or `var` when it already does. */
static variable_t pic_lookup_data_var(variable_t var)
{
  variable_t m;

  if (variable_data_get(var)) {
    return var;
  }
  for (m = variable_master_get(var); m; m = variable_master_get(m)) {
    if (variable_data_get(m)) {
      return m;
    }
  }
  return var;
}

/* A lookup variable with no ROM of its own is a byref `_byrefargN` view of
 * a const actual: its bytes live in the flash-const master.  Share the
 * master's table (and label) when the view starts at offset 0, so repeated
 * calls to the same const emit ONE table.  A nonzero or unknown base keeps
 * the view's own label: its bytes are not the master's first byte. */
static variable_t pic_lookup_label_variable(variable_t var)
{
  variable_t dvar;

  if (variable_data_get(var)) {
    return var;
  }
  if (0 != variable_base_get(var, 0)) {
    return var;
  }
  dvar = pic_lookup_data_var(var);
  if ((dvar != var)
      && (variable_sz_get(dvar) == variable_sz_get(var))
      && variable_name_get(dvar)) {
    return dvar;
  }
  return var;
}

typedef struct pic_lookup_emit_list_ {
  variable_t *var;
  size_t      alloc;
  size_t      used;
} pic_lookup_emit_list_t;

static boolean_t pic_lookup_emit_list_has(const pic_lookup_emit_list_t *lst,
    variable_t var)
{
  size_t ii;

  for (ii = 0; ii < lst->used; ii++) {
    if (lst->var[ii] == var) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

static void pic_lookup_emit_list_add(pfile_t *pf, pic_lookup_emit_list_t *lst,
    variable_t var)
{
  if (lst->used == lst->alloc) {
    size_t  alloc;
    void   *tmp;

    alloc = lst->alloc ? 2 * lst->alloc : 16;
    tmp = REALLOC(lst->var, alloc * sizeof(*lst->var));
    if (!tmp) {
      pfile_log_syserr(pf, ENOMEM);
      return;
    }
    lst->var   = tmp;
    lst->alloc = alloc;
  }
  lst->var[lst->used++] = var;
}

/* this is used by the 16 bit architectures */
static void pic_lookup_init_16bit(pfile_t *pf)
{
  pfile_proc_t  *proc;
  label_t         lbl_lookup;
  pic_lookup_emit_list_t emitted;

  emitted.var   = 0;
  emitted.alloc = 0;
  emitted.used  = 0;
  lbl_lookup = LABEL_NONE;
  /* this needs to be marked VISITED to make sure no one tries to delete it */
  pic_instr_default_flag_set(pf, PIC_CODE_FLAG_VISITED);
  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    pfile_block_t *blk;

    for (blk = pfile_proc_block_root_get(proc);
         blk;
         blk = pfile_block_next(blk)) {
      variable_t var;

      for (var = pfile_block_variable_list_head(blk);
           var;
           var = variable_link_get(var)) {
        if (variable_is_lookup(var)) {
          variable_t dvar;

          dvar = pic_lookup_label_variable(var);
          if (!pic_lookup_emit_list_has(&emitted, dvar)) {
            const void *vdata;

            pic_lookup_emit_list_add(pf, &emitted, dvar);
            vdata = variable_data_get(dvar);
            if (vdata) {
              size_t     sz;
              void      *data;

              sz = variable_sz_get(dvar);
              data = MALLOC(sz);
              if (!data) {
                pfile_log_syserr(pf, errno);
              } else {
                label_t    lbl;
                pic_code_t code;
                if (!lbl_lookup) {
                  /* this is a sentinel to let the pre-amble code know it needs
                     to GOTO over this! */
                  lbl_lookup = pic_label_find(pf, PIC_LABEL_LOOKUP, BOOLEAN_TRUE);
                  label_release(lbl_lookup);
                }
                memcpy(data, vdata, sz);
                lbl = pic_lookup_label_find(pf, dvar,
                  PIC_LOOKUP_LABEL_FIND_FLAG_ALLOC
                  | PIC_LOOKUP_LABEL_FIND_FLAG_DATA);
                pic_instr_append_label(pf, lbl);
                label_release(lbl);
                code = pic_instr_append(pf, PIC_OPCODE_DB);
                pic_code_data_set(code, sz, data);
              }
            }
          }
        }
      }
    }
  }
  FREE(emitted.var);
  pic_instr_default_flag_clr(pf, PIC_CODE_FLAG_VISITED);
}

/* this is used by 12 & 14 bit architectures */
static void pic_lookup_init_14bit(pfile_t *pf)
{
  pfile_proc_t *proc;
  struct {
    size_t            alloc;
    size_t            used;
    pic_lookup_inf_t *data;
  } lookup_inf = {0, 0, 0};

  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    pfile_block_t *blk;

    for (blk = pfile_proc_block_root_get(proc);
         blk;
         blk = pfile_block_next(blk)) {
      variable_t var;

      for (var = pfile_block_variable_list_head(blk);
           var;
           var = variable_link_get(var)) {
        if (variable_is_lookup(var)) {
          variable_t dvar;
          size_t     ii;
          boolean_t  seen;

          dvar = pic_lookup_label_variable(var);
          seen = BOOLEAN_FALSE;
          for (ii = 0; ii < lookup_inf.used; ii++) {
            if (lookup_inf.data[ii].var == dvar) {
              seen = BOOLEAN_TRUE;
              break;
            }
          }
          if (!seen) {
            /* create the lookup table */
            if (lookup_inf.used == lookup_inf.alloc) {
              void  *tmp;
              size_t tmp_sz;
              size_t tmp_ct;

              tmp_ct = (lookup_inf.alloc) ? 2 * lookup_inf.alloc : 16;
              tmp_sz = tmp_ct * sizeof(*lookup_inf.data);
              tmp = REALLOC(lookup_inf.data, tmp_sz);
              if (!tmp) {
                pfile_log_syserr(pf, ENOMEM);
              } else {
                lookup_inf.alloc = tmp_ct;
                lookup_inf.data  = tmp;
              }
            }
            if (lookup_inf.used < lookup_inf.alloc) {
              lookup_inf.data[lookup_inf.used].var = dvar;
              lookup_inf.data[lookup_inf.used].sz  = variable_sz_get(dvar);
              lookup_inf.used++;
            }
          }
        }
      }
    }
  }
  if (lookup_inf.used) {
    size_t pc;

    label_release(pic_label_find(pf, PIC_LABEL_LOOKUP, BOOLEAN_TRUE));

    /* this needs to be marked VISITED to make sure no one tries to delete
     * it. this can be wasteful in some situations, but we go through
     * hoops to make sure nothing crosses the 256 byte boundaries, so
     * moving things around would be bad */
    pic_instr_default_flag_set(pf, PIC_CODE_FLAG_VISITED);
    qsort(lookup_inf.data, lookup_inf.used, sizeof(*lookup_inf.data),
      lookup_inf_cmp);

    pic_branchbits_pc_set(pf, PIC_BRANCHBITS_PC_SET_FLAG_NONE);
    pc = pic_code_list_pc_next_get(pf);

    while (lookup_inf.used) {
      size_t    ii;
      boolean_t used;

      for (ii = 0, used = BOOLEAN_FALSE; ii < lookup_inf.used; ) {
        label_t        lbl;
        variable_def_t def;
        boolean_t      writeit;

        def = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
          VARIABLE_DEF_FLAG_NONE, 1);

        lbl = pic_lookup_label_find(pf, lookup_inf.data[ii].var,
            PIC_LOOKUP_LABEL_FIND_FLAG_ALLOC);
        /* RJ: This if statement is not needed since this check is 
               already done before the call of this procedure. */
        if (pic_is_16bit(pf)) {
          writeit = BOOLEAN_TRUE;
          pic_instr_append_label(pf, lbl);
        } else {
          writeit = BOOLEAN_FALSE;
          if (lookup_inf.data[ii].sz > 255) {
            /* the offset is passed in W:tmp */
            value_t tmp;

            tmp = pic_var_loop_get(pf);
            pc += (pic_is_14bit_hybrid(pf)) ? 7 : 8;
            pic_instr_append_label(pf, lbl);
            if (pc >> 8) {
              pc++;
              pic_instr_append_w_kn(pf, PIC_OPCODE_ADDLW, pc >> 8);
            }
            pic_instr_append_reg(pf, PIC_OPCODE_MOVWF, "_pclath");
            pic_instr_append_daop(pf, tmp, PIC_OPCODE_MOVF, BOOLEAN_TRUE, 0);
            pic_instr_append_f_d(pf, PIC_OPCODE_MOVF, tmp, 0, PIC_OPDST_W);
            pic_instr_append_w_kn(pf, PIC_OPCODE_ADDLW, pc & 0xff);
            pic_instr_append_reg_flag(pf, PIC_OPCODE_BTFSC, "_status", "_c");
            pic_instr_append_reg_d(pf, PIC_OPCODE_INCF, "_pclath", PIC_OPDST_F);
            pic_instr_append_reg(pf, PIC_OPCODE_MOVWF, "_pcl");
            writeit = BOOLEAN_TRUE;
            pic_var_loop_release(pf, tmp);
          } else {
            size_t pc_hi;

            pc_hi = pc + lookup_inf.data[ii].sz;
            if ((pc / 256) == (pc_hi / 256)) {
              /* put in the table */
              pic_instr_append_label(pf, lbl);
              pic_instr_append_reg_d(pf, PIC_OPCODE_ADDWF, "_pcl",
                PIC_OPDST_F);
              writeit = BOOLEAN_TRUE;
              pc++;
            }
          }
        }
        if (writeit) {
          /* remove this from the list by bumping all other elements down */
          size_t jj;
          label_t lbl_data;

          lbl_data = pic_lookup_label_find(pf, lookup_inf.data[ii].var,
              PIC_LOOKUP_LABEL_FIND_FLAG_DATA);
          if (LABEL_NONE != lbl_data) {
            pic_instr_append_label(pf, lbl_data);
            label_release(lbl_data);
          } 

          for (jj = 0; jj < lookup_inf.data[ii].sz; jj++) {
            pic_instr_append_w_kn(pf, PIC_OPCODE_RETLW,
              variable_const_get(pic_lookup_data_var(lookup_inf.data[ii].var),
                def, jj));
          }
          pc += lookup_inf.data[ii].sz;
          for (jj = ii + 1; jj < lookup_inf.used; jj++) {
            lookup_inf.data[jj - 1] = lookup_inf.data[jj];
          }
          lookup_inf.used--;
          used = BOOLEAN_TRUE;
        } else {
          ii++;
        }
        label_release(lbl);
      }
      if (!used) {
        /* we need to waste some space here. put in a new origin */
        pic_pc_t pc_new;

        pc_new = 256 * ((pc + 255) / 256);
        pic_instr_append_w_kn(pf, PIC_OPCODE_ORG, pc_new);
        pfile_log(pf, PFILE_LOG_DEBUG,
            "Wasting %lu bytes for lookup table alignment",
            (ulong) (pc_new - pc));
        pc = pc_new;
      }
    }
    FREE(lookup_inf.data);
    pic_instr_default_flag_clr(pf, PIC_CODE_FLAG_VISITED);
  }
}

static void pic_lookup_init(pfile_t *pf)
{
  if (pic_is_16bit(pf)) {
    pic_lookup_init_16bit(pf);
  } else {
    pic_lookup_init_14bit(pf);
  }
}

/*
 * GitHub jalv2compiler #34: for 12/14-bit lookup tables emitted as
 *   [label _lookup_*][addwf _pcl,f][label _data_*][retlw ...]
 * the PCL add is only needed when something branches to _lookup_* (indexed
 * read / pass-2 label address).  Pointer-style const tables use _data_* only;
 * if label_usage on _lookup_* is zero after pcode, drop the two pic_code
 * nodes so ROM layout matches what is actually referenced.
 */
static void pic_lookup_unreferenced_pcl_stub_remove(pfile_t *pf)
{
  pic_code_t code;
  boolean_t   changed;

  if (pic_is_16bit(pf)) {
    return;
  }
  do {
    changed = BOOLEAN_FALSE;
    for (code = pic_code_list_head_get(pf); code; code = pic_code_next_get(code)) {
      pic_code_t      prev;
      label_t         lbl;
      const char     *nm;

      if (PIC_OPCODE_ADDWF != pic_code_op_get(code)) {
        continue;
      }
      if (PIC_OPDST_F != pic_code_dst_get(code)) {
        continue;
      }
      if (!pic_code_modifies_pcl(pf, code)) {
        continue;
      }
      /* Lookup init runs under pic_instr_default_flag_set(NO_OPTIMIZE); do not
       * skip removal for that flag here — we only match the compiler's own
       * _lookup_ + addwf pcl stub (issue #34). */
      prev = pic_code_prev_get(code);
      if (!prev || PIC_OPCODE_NONE != pic_code_op_get(prev)) {
        continue;
      }
      /* Same as addwf: emitted during preamble NO_OPTIMIZE default. */
      lbl = pic_code_label_get(prev);
      if (LABEL_NONE == lbl) {
        continue;
      }
      nm = label_name_get(lbl);
      if (!nm || strncmp(nm, "_lookup_", 8) != 0) {
        continue;
      }
      if (0 != label_usage_get(lbl)) {
        continue;
      }
      /* Remove addwf first so list_remove never runs with a NULL prev link. */
      pic_code_list_remove(pf, code);
      pic_code_free(code);
      pic_code_list_remove(pf, prev);
      pic_code_free(prev);
      changed = BOOLEAN_TRUE;
      break;
    }
  } while (changed);
}


/*
 * NAME
 *   pic_code_preamble
 *
 * DESCRIPTION
 *   create the isr preamble code
 *
 * NOTES
 *   from the PIC reference:
 *      movwf w_temp     ; w --> w_temp
 *      swapf status, w  ; status --> w (nybble swapped but not flags
 *                                      effected)
 *      clrf  status     ; 0 --> status (irp/rp1/rp0 = clr)
 *      movwf status_tmp ; w --> status_temp
 *      movf  pclath, w  ; pclath --> w
 *      movwf pclath_tmp ; w --> pclath_temp
 *      clrf  pclath     ; 0 --> pclath
 *      ...
 *      {isr}
 *      ...
 *      movf  pclath_tmp,w ; pclath_tmp --> w
 *      movwf pclath       ; w --> pclath
 *      swapf status_tmp,w ; status_tmp --> w
 *      movwf status       ; w --> status
 *      swapf w_temp,f     ; w_temp->h <--> w_temp->l --> w_temp
 *      swapf w_temp,w     ; w_temp->h <--> w_temp->l --> w
 *      retfie
 *
 *  a lookup table that fits inside one 256-byte page is emitted as a
 *    computed jump into the table; one that does not (sz > 255, or it would
 *    cross a page) goes through the PCLATH path instead.
 *  the reset vector's BRANCHHI/BRANCHLO clears are emitted only when the
 *    image needs them (BOOT_LONG_START, or n_code_sz >= 4096 / 2048).
 */
void pic_code_preamble(pfile_t *pf)
{
  label_t lbl_user;
  label_t lbl_pic_reset;   /* the reset vector */
  label_t lbl_pic_isr;     /* the ISR vector */
  label_t lbl_pic_preuser; /* the preuser vector */
  label_t lbl_pic_lookup;  /* dummy label present if there are any
                              lookup tables */
  label_t lbl_entry;       /* actual entry point, either lbl_user,
                              lbl_preuser, or none */
  label_t lbl_pic_pre_isr;
  label_t lbl_loader;
  label_t lbl_isr;
  unsigned pc;
  value_t code_sz;
  variable_const_t n_code_sz;
  pic_var_isr_t isr_vars;
  unsigned page_size;


  lbl_pic_pre_isr = pic_label_find(pf, PIC_LABEL_PRE_ISR, BOOLEAN_TRUE);
  lbl_pic_reset   = pic_label_find(pf, PIC_LABEL_RESET, BOOLEAN_TRUE);
  lbl_pic_isr     = pic_label_find(pf, PIC_LABEL_ISR, BOOLEAN_TRUE);
  lbl_pic_preuser = pic_label_find(pf, PIC_LABEL_PREUSER,
    pfile_flag_test(pf, PFILE_FLAG_MISC_CLEAR_BSS));
  lbl_pic_lookup  = pic_label_find(pf, PIC_LABEL_LOOKUP, BOOLEAN_FALSE);

  lbl_user = pfile_user_entry_get(pf);

  if (!lbl_user) {
    pfile_log(pf, PFILE_LOG_CRIT, PIC_MSG_NO_USER_ENTRY);
  } else {

    code_sz    = pfile_value_find(pf, PFILE_LOG_ERR, "_code_size");
    n_code_sz  = value_const_get(code_sz);
    lbl_isr    = pfile_isr_entry_get(pf);
    lbl_loader = LABEL_NONE;

    pic_instr_default_flag_set(pf, PIC_CODE_FLAG_NO_OPTIMIZE);
    /* register the shared chunk-walk helpers BEFORE the reset-vector
     * decision: their bodies sit at the top of the image, so the entry must
     * be a page-jump when any exists (and the bodies must be known before
     * the procedures below discover the call sites) */
    pic_chunk_walk_helpers_register(pf);
    lbl_entry = (lbl_pic_preuser)
      ? lbl_pic_preuser
      : lbl_user;
    if (pfile_flag_test(pf, PFILE_FLAG_BOOT_RICK)) {
      pc = 3;
      if (pic_is_16bit(pf)) {
        pfile_log(pf, PFILE_LOG_ERR, "-rickpic not available on 16 bit cores");
      }
      pic_instr_append_w_kn(pf, PIC_OPCODE_ORG, pc);
      pic_instr_append_label(pf, lbl_pic_reset);
      if (lbl_pic_lookup) {
        /* we need to skip the lookup table, so jump to a dummy
         * location that will jump to the real address
         */
        lbl_loader = pfile_label_alloc(pf, 0);
        pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_loader);
      } else {
        pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_entry);
      }
    } else if (pfile_flag_test(pf, PFILE_FLAG_BOOT_BLOADER)) {
      if (pic_is_16bit(pf)) {
        pfile_log(pf, PFILE_LOG_ERR, "-bloader not available on 16 bit cores");
      }
      pic_instr_append_w_kn(pf, PIC_OPCODE_ORG, 0);
      pic_instr_append_label(pf, lbl_pic_reset);
      lbl_loader = pfile_label_alloc(pf, 0);
      pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_loader);
      pc = 4;
      pic_instr_append_w_kn(pf, PIC_OPCODE_ORG, pc);
    } else if (pfile_flag_test(pf, PFILE_FLAG_BOOT_LOADER18)) {
      if (!pic_is_16bit(pf)) {
        pfile_log(pf, PFILE_LOG_ERR, 
          "-loader18 is only available on 16 bit cores");
      }
      pc = pfile_loader_offset_get(pf);
      pic_instr_append_w_kn(pf, PIC_OPCODE_ORG, pc);
      pic_instr_append_label(pf, lbl_pic_reset);
      if (lbl_pic_lookup) {
        /* we need to skip the lookup table, so jump to a dummy
         * location that will jump to the real address
         */
        lbl_loader = pfile_label_alloc(pf, 0);
        pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_loader);
      } else {
        pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_entry);
      }
    } else {
      pc = 0;
      pic_instr_append_w_kn(pf, PIC_OPCODE_ORG, pc);
      pic_instr_append_label(pf, lbl_pic_reset);
      if ((lbl_isr
        || lbl_pic_lookup
        || pfile_flag_test(pf, PFILE_FLAG_BOOT_LONG_START)
        || pic_intrinsics_exist(pf)
        || pic_chunk_walk_helpers_exist())) {
        if (!pic_is_16bit(pf)) {
          if (pic_is_14bit_hybrid(pf)) {
            pic_code_t code;

            code = pic_instr_append_n(pf, PIC_OPCODE_MOVLP, lbl_entry);
            pic_code_ofs_set(code, 1);
          } else {
            if (pfile_flag_test(pf, PFILE_FLAG_BOOT_LONG_START)
              || (n_code_sz >= 4096)) {
              pic_instr_append_n(pf, PIC_OPCODE_BRANCHHI_CLR, lbl_entry);
            }
            if (pfile_flag_test(pf, PFILE_FLAG_BOOT_LONG_START)
              || (n_code_sz >= 2048)) {
              pic_instr_append_n(pf, PIC_OPCODE_BRANCHLO_CLR, lbl_entry);
            }
          }
        }
        pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_entry);
        if (pfile_flag_test(pf, PFILE_FLAG_BOOT_LONG_START)) {
          pic_instr_append(pf, PIC_OPCODE_NOP);
          if (pic_is_14bit_hybrid(pf) || pic_is_16bit(pf)) {
            pic_instr_append(pf, PIC_OPCODE_NOP);
          }
        }
      }
    }

    if (lbl_isr) {
      /* nb: for the RF PIC loader, the ISR preamble code cannot exceed 2K */

      /* the interrupt vector is:
       *    12 & 14 bit cores : 0x0004
       *    16 bit cores      : 0x0008 & 0x0018!
       * assume no priority interrupts for 16 bit, so we'll use `retfie fast'
       * to restore STATUS/BSR/W. We'll still need to deal with FSR[0-2][HL]
       * though for the first release only FSR0 will be used.
       */
      pic_var_isr_get(pf, BOOLEAN_TRUE, &isr_vars);
      if (pic_is_16bit(pf)) {
        pic_instr_append_w_kn(pf, PIC_OPCODE_ORG, pc + 8);
        pic_instr_append_label(pf, lbl_pic_isr);
        pc += 8;
      } else if (pic_is_14bit_hybrid(pf)) {
        pic_instr_append_w_kn(pf, PIC_OPCODE_ORG, 4);
        pic_instr_append_label(pf, lbl_pic_isr);
      } else {
        pic_instr_append_w_kn(pf, PIC_OPCODE_ORG, 4);
        pic_instr_append_label(pf, lbl_pic_isr);
        /* finally, the ISR preamble */
        pic_instr_append_f(pf, PIC_OPCODE_MOVWF, isr_vars.w, 0);
        pic_instr_append_reg_d(pf, PIC_OPCODE_SWAPF, "_status", PIC_OPDST_W);
        pic_instr_append_reg(pf, PIC_OPCODE_CLRF, "_status");
        pic_instr_append_f(pf, PIC_OPCODE_MOVWF, isr_vars.status, 0);
        pic_instr_append_reg_d(pf, PIC_OPCODE_MOVF, "_pclath", PIC_OPDST_W);
        pic_instr_append_f(pf, PIC_OPCODE_MOVWF, isr_vars.pclath, 0);
        pic_instr_append_reg(pf, PIC_OPCODE_CLRF, "_pclath");
      }
      if (pfile_flag_test(pf, PFILE_FLAG_MISC_INTERRUPT_FAST)) {
        label_release(lbl_pic_pre_isr);
        lbl_pic_pre_isr = lbl_isr;
        lbl_isr = LABEL_NONE;
      }

      if (!pic_is_16bit(pf)) {
        if (pic_is_14bit_hybrid(pf)) {
          pic_code_t code;

          code = pic_instr_append_n(pf, PIC_OPCODE_MOVLP, lbl_pic_pre_isr);
          pic_code_ofs_set(code, 1);
        } else {
          if (n_code_sz > 4096) {
            pic_instr_append_n(pf, PIC_OPCODE_BRANCHHI_SET, lbl_pic_pre_isr);
          }
          if (n_code_sz > 2048) {
            pic_instr_append_n(pf, PIC_OPCODE_BRANCHLO_SET, lbl_pic_pre_isr);
          }
        }
      }
      pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_pic_pre_isr);
      pic_var_isr_release(pf, &isr_vars);
      label_release(lbl_isr);
    } else {
    }
    if (lbl_loader) {

      page_size = pic_target_page_size_get(pf);
      pic_instr_append_label(pf, lbl_loader);
      if (!pic_is_16bit(pf)) {
        if (pic_is_14bit_hybrid(pf)) {
          pic_code_t code;

          code = pic_instr_append_n(pf, PIC_OPCODE_MOVLP, lbl_entry);
          pic_code_ofs_set(code, 1);
        } else {
          if (n_code_sz >= (2 * page_size)) {
            pic_instr_append_n(pf, PIC_OPCODE_BRANCHHI_CLR, lbl_entry);
          }
          if (n_code_sz >= page_size) {
            pic_instr_append_n(pf, PIC_OPCODE_BRANCHLO_CLR, lbl_entry);
          }
        }
      }
      pic_instr_append_n(pf, PIC_OPCODE_GOTO, lbl_entry);
      label_release(lbl_loader);
    } else {
    }
    /* the lookup table *must* follow the ISR entry */
    pic_lookup_init(pf);
    /* from here on we can start optimizing again */
    pic_instr_default_flag_clr(pf, PIC_CODE_FLAG_NO_OPTIMIZE);
    if (pfile_flag_test(pf, PFILE_FLAG_MISC_CLEAR_BSS)) {
      /* assume memset is used */
      label_release(pic_label_find(pf, PIC_LABEL_MEMSET, BOOLEAN_TRUE));
    } else {
    }
    pic_intrinsics_create(pf);
    /* shared chunk-walk helpers (one per chunked variable): emitted after
     * every call site exists, i.e. at the same point as the intrinsics */
    pic_chunk_walk_helpers_create(pf);
    if (!pfile_flag_test(pf, PFILE_FLAG_MISC_INTERRUPT_FAST)) {
      pic_instr_append_label(pf, lbl_pic_pre_isr);
      pic_var_isr_entry(pf);
    } else {
    }
    pic_preuser_init(pf, lbl_user);

    label_release(lbl_user);
    value_release(code_sz);
  }
  label_release(lbl_pic_lookup);
  label_release(lbl_pic_preuser);
  label_release(lbl_pic_reset);
  label_release(lbl_pic_pre_isr);
  label_release(lbl_pic_isr);
}

void pic_code_cleanup(pfile_t *pf)
{
  const pic_backend_t *be = pic_backend_get(pf);

  /* drop the shared chunk-walk helper labels BEFORE pfile_close's label
   * teardown runs its leak check (they are held by this compiler, not by a
   * caller) */
  pic_chunk_walk_state_reset();

  if (be) {
    be->code_cleanup(pf);
    return;
  }
  pic_var_trials_free();
  pic_reentrancy_scan_reset();
  pic_instr_after_reset(pf);
  pic_code_list_reset(pf);
  pic_instr_emit_bsr_cache_reset();
  pic_blist_free(pf);
}

void pic_code_emu(pfile_t *pf)
{
  pic_emu_state_t      state;
  const pic_backend_t *be = pic_backend_get(pf);

  if (be) {
    be->code_emu(pf);
    return;
  }

  state = pic_emu_state_alloc(pf, pic_target_cpu_get(pf));
  pic_emu(pf, state);
  pic_emu_state_free(state);
}

boolean_t pic_code_is_suspend(pfile_t *pf, pic_code_t code)
{
  label_t   lbl;
  boolean_t is_suspend;

  lbl = pfile_label_find(pf, PFILE_LOG_NONE, PIC_LABEL_TASK_YIELD);
  is_suspend = lbl && (lbl == pic_code_brdst_get(code));
  label_release(lbl);
  return is_suspend;
}

static void pic_code_mark_used(pfile_t *pf, pic_code_t code)
{
  pic_code_t next;
  boolean_t  code_is_cond;

  code_is_cond = BOOLEAN_FALSE;
  while (code && !pic_code_flag_test(code, PIC_CODE_FLAG_VISITED)) {
    next = pic_code_next_get(code);
    pic_code_flag_set(code, PIC_CODE_FLAG_VISITED);
    if (PIC_OPCODE_NONE != pic_code_op_get(code)) {
      boolean_t next_is_cond;

      next_is_cond = BOOLEAN_FALSE;
      switch (pic_code_op_get(code)) {
      case PIC_OPCODE_BTFSC:
      case PIC_OPCODE_BTFSS:
      case PIC_OPCODE_INCFSZ:
      case PIC_OPCODE_DECFSZ:
          next_is_cond = BOOLEAN_TRUE;
          break;
      case PIC_OPCODE_RETFIE:
      case PIC_OPCODE_RETLW:
      case PIC_OPCODE_RETURN:
          if (!code_is_cond) {
            /* JALV2_RP_CALL_CLEAR puts the exit clears between a
             * conditional return's skip and the return itself:
             *   btfsc z; datalo_clr; datahi_clr; return
             * The walk continues past a conditional return so the body
             * after an early return stays reachable, so look through the
             * clears for the skip (flag off: unchanged). */
            if (pic_is_14bit(pf)
                && pic_env_on_default("JALV2_RP_CALL_CLEAR", BOOLEAN_TRUE)) {
              pic_code_t prev;

              for (prev = pic_code_prev_get(code);
                   prev;
                   prev = pic_code_prev_get(prev)) {
                pic_opcode_t pop;

                pop = pic_code_op_get(prev);
                if ((PIC_OPCODE_NONE == pop)
                    || (PIC_OPCODE_DATALO_CLR == pop)
                    || (PIC_OPCODE_DATALO_SET == pop)
                    || (PIC_OPCODE_DATAHI_CLR == pop)
                    || (PIC_OPCODE_DATAHI_SET == pop)) {
                  continue;            /* a label node or an exit clear */
                }
                if ((PIC_OPCODE_BTFSC == pop) || (PIC_OPCODE_BTFSS == pop)
                    || (PIC_OPCODE_INCFSZ == pop)
                    || (PIC_OPCODE_DECFSZ == pop)) {
                  code_is_cond = BOOLEAN_TRUE;
                }
                break;
              }
            }
            if (!code_is_cond) {
              next = 0;
            }
          }
          break;
      case PIC_OPCODE_GOTO:
        /* a conditional goto will act like a call */
          if (!code_is_cond && !pic_code_is_suspend(pf, code)) {
              next = pic_code_label_find(pf, pic_code_brdst_get(code));
          }
          else {
            /* a conditional goto will act like a call */
            pic_code_mark_used(pf,
              pic_code_label_find(pf, pic_code_brdst_get(code)));
          }
          break;
        case PIC_OPCODE_CALL:
          pic_code_mark_used(pf,
            pic_code_label_find(pf, pic_code_brdst_get(code)));
          break;
        default:
          break;
      }
      code_is_cond = next_is_cond;
    }
    code = next;
  }
}

static void pic_code_reachable_refresh(pfile_t *pf)
{
  pic_code_t    code;
  label_t       lbl;
  pfile_proc_t *proc;

  for (code = pic_code_list_head_get(pf); code; code = pic_code_next_get(code)) {
    pic_code_flag_clr(code, PIC_CODE_FLAG_VISITED);
  }
  lbl = pfile_label_find(pf, PFILE_LOG_NONE, PIC_LABEL_ISR);
  if (lbl) {
    pic_code_mark_used(pf, pic_code_label_find(pf, lbl));
    label_release(lbl);
  }
  lbl = pfile_label_find(pf, PFILE_LOG_ERR, PIC_LABEL_RESET);
  if (lbl) {
    pic_code_mark_used(pf, pic_code_label_find(pf, lbl));
    label_release(lbl);
  }
  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    pfile_block_t *blk;

    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INDIRECT)
        || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK))
        /*&& !pfile_proc_flag_test(proc, PFILE_PROC_FLAG_DIRECT)) */{
      code = pic_code_label_find(pf, pfile_proc_label_get(proc));
      pic_code_mark_used(pf, code);
    }
    for (blk = pfile_proc_block_root_get(proc);
         blk;
         blk = pfile_block_next(blk)) {
      for (lbl = pfile_block_label_list_head(blk);
           lbl;
           lbl = label_link_get(lbl)) {
        if (label_usage_get(lbl)) {
          code = pic_code_label_find(pf, lbl);
          pic_code_mark_used(pf, code);
        }
      }
    }
  }
}

void pic_code_free_unused(pfile_t *pf)
{
  pic_code_t    code;
  unsigned      ct = 0;

  pic_code_reachable_refresh(pf);

  code = pic_code_list_head_get(pf);
  while (code) {
    pic_code_t next;
    label_t    clbl;

    next = pic_code_next_get(code);
    clbl = pic_code_label_get(code);
    /*
     * Unreachable instructions used to be kept whenever they carried a label
     * (e.g. procedure entry). That stranded entire uncalled procedures whose
     * entry label had reference count 0. Drop them when the label is unused.
     * Reachable code is PIC_CODE_FLAG_VISITED; live entry points have non-zero
     * label usage or are reached from reset/ISR/indirect/task handling above.
     */
    if (!pic_code_flag_test(code, PIC_CODE_FLAG_VISITED)
      && !pic_code_flag_test(code, PIC_CODE_FLAG_NO_OPTIMIZE)
      && (PIC_OPCODE_ORG != pic_code_op_get(code))
      && (PIC_OPCODE_END != pic_code_op_get(code))
      && (!clbl || !label_usage_get(clbl))) {
      pic_code_list_remove(pf, code);
      pic_code_free(code);
      ct++;
    }
    code = next;
  }
  pfile_log(pf, PFILE_LOG_DEBUG, "%u unused codes removed", ct);
}


/*
 * NAME
 *   pic_variable_counters_clear
 *
 * DESCRIPTION
 *   set the assign & use counters on all variables to 0
 *
 * NOTES
 *   I only want to keep the *real* counters -- those used
 *   by the assembly instructions -- so clear all counters
 *   here, produce the code, then set the counter based
 *   on the generated code
 */
static void pic_variable_counters_clear(pfile_t *pf)
{
  pfile_proc_t *proc;

  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    pfile_block_t *blk;

    for (blk = pfile_proc_block_root_get(proc);
         blk;
         blk = pfile_block_next(blk)) {
      variable_t var;

      for (var = pfile_block_variable_list_head(blk);
           var;
           var = variable_link_get(var)) {
        if (!variable_is_const(var)) {
          variable_assign_ct_set(var, 0);
          variable_use_ct_set(var, 0);
        }
      }
    }
  }
}

/*
 * NAME
 *   pic_variable_counters_set
 *
 * DESCRIPTION
 *   set the assign & use counters based on the generated code
 */
void pic_variable_counters_set(pfile_t *pf)
{
  pic_code_t code;
 
  pic_variable_counters_clear(pf); 
  for (code = pic_code_list_head_get(pf);
       code;
       code = pic_code_next_get(code)) {
    value_t      val;
    value_t      ctr_val;
    value_t      literal;
    pic_opdst_t  dst;

    val = pic_code_value_get(code);
    ctr_val = pic_code_memval_get(code);
    if (VALUE_NONE == ctr_val) {
      ctr_val = val;
    }
    dst = pic_code_dst_get(code);
    literal = pic_code_literal_get(code);

    switch (pic_code_op_get(code)) {
      case PIC_OPCODE_END:
      case PIC_OPCODE_NONE:
      case PIC_OPCODE_NOP:
      case PIC_OPCODE_CLRW:
      case PIC_OPCODE_RETFIE:
      case PIC_OPCODE_RETURN:
      case PIC_OPCODE_SLEEP:
      case PIC_OPCODE_CLRWDT:
      case PIC_OPCODE_OPTION:
      case PIC_OPCODE_CALL:
      case PIC_OPCODE_GOTO:
      case PIC_OPCODE_BC:
      case PIC_OPCODE_BN:
      case PIC_OPCODE_BNC:
      case PIC_OPCODE_BNN:
      case PIC_OPCODE_BNOV:
      case PIC_OPCODE_BNZ:
      case PIC_OPCODE_BOV:
      case PIC_OPCODE_BZ:
      case PIC_OPCODE_BRA:
      case PIC_OPCODE_RCALL:
      case PIC_OPCODE_DAW:
      case PIC_OPCODE_PUSH:
      case PIC_OPCODE_POP:
      case PIC_OPCODE_RESET:
      case PIC_OPCODE_DATALO_SET:
      case PIC_OPCODE_DATALO_CLR:
      case PIC_OPCODE_DATAHI_SET:
      case PIC_OPCODE_DATAHI_CLR:
      case PIC_OPCODE_IRP_SET:
      case PIC_OPCODE_IRP_CLR:
      case PIC_OPCODE_BRANCHLO_SET:
      case PIC_OPCODE_BRANCHLO_CLR:
      case PIC_OPCODE_BRANCHLO_NOP:
      case PIC_OPCODE_BRANCHHI_SET:
      case PIC_OPCODE_BRANCHHI_CLR:
      case PIC_OPCODE_BRANCHHI_NOP:
      case PIC_OPCODE_DB:
      case PIC_OPCODE_MULLW:
      case PIC_OPCODE_MOVFF:
      case PIC_OPCODE_MOVLP:
      case PIC_OPCODE_MOVLP_NOP:
      case PIC_OPCODE_TBLRD:
      case PIC_OPCODE_TBLWT:
        break; /* no action */
      case PIC_OPCODE_MOVLB:
        /* MOVLB is literal; pic_instr_append_daop sets pic_code_value for PIC18/14h.
         * Count the full value tree (like other file-ops) so all elements + masters
         * match what pic_variable_alloc_fixup consults. */
        if (val) {
          value_use_ct_bump(val, CTR_BUMP_INCR);
        }
        break;
      case PIC_OPCODE_ADDWF:
      case PIC_OPCODE_ANDWF:
      case PIC_OPCODE_XORWF:
      case PIC_OPCODE_IORWF:
      case PIC_OPCODE_SUBWF:
      case PIC_OPCODE_COMF:
      case PIC_OPCODE_DECF:
      case PIC_OPCODE_DECFSZ:
      case PIC_OPCODE_INCF:
      case PIC_OPCODE_INCFSZ:
      case PIC_OPCODE_RLF:
      case PIC_OPCODE_RLCF:
      case PIC_OPCODE_RRF:
      case PIC_OPCODE_RRCF:
      case PIC_OPCODE_MOVF:
      case PIC_OPCODE_SWAPF:
      case PIC_OPCODE_ADDWFc:
      case PIC_OPCODE_DCFSNZ:
      case PIC_OPCODE_INFSNZ:
      case PIC_OPCODE_RLNCF:
      case PIC_OPCODE_RRNCF:
      case PIC_OPCODE_SUBFWB:
      case PIC_OPCODE_SUBWFB:
      case PIC_OPCODE_NEGF:
      case PIC_OPCODE_TSTFSZ:
        value_use_ct_bump(ctr_val, CTR_BUMP_INCR);
        if (PIC_OPDST_F == dst) {
          value_assign_ct_bump(ctr_val, CTR_BUMP_INCR);
        }
        break;
      case PIC_OPCODE_MOVWF:
      case PIC_OPCODE_CLRF:
      case PIC_OPCODE_BCF:
      case PIC_OPCODE_BSF:
      case PIC_OPCODE_BTG:
      case PIC_OPCODE_SETF:
        value_assign_ct_bump(ctr_val, CTR_BUMP_INCR);
        break;
      case PIC_OPCODE_BTFSC:
      case PIC_OPCODE_BTFSS:
      case PIC_OPCODE_CPFSEQ:
      case PIC_OPCODE_CPFSGT:
      case PIC_OPCODE_CPFSLT:
      case PIC_OPCODE_MULWF:
        value_use_ct_bump(ctr_val, CTR_BUMP_INCR);
        break;
      case PIC_OPCODE_ADDLW:
      case PIC_OPCODE_ANDLW:
      case PIC_OPCODE_IORLW:
      case PIC_OPCODE_MOVLW:
      case PIC_OPCODE_SUBLW:
      case PIC_OPCODE_XORLW:
      case PIC_OPCODE_RETLW:
      case PIC_OPCODE_TRIS:
      case PIC_OPCODE_ORG:
      case PIC_OPCODE_LFSR:
        if (!value_is_const(val)) {
          value_assign_ct_bump(val, CTR_BUMP_INCR);
        }
        value_use_ct_bump(val, CTR_BUMP_INCR);
        value_use_ct_bump(literal, CTR_BUMP_INCR);
        break;
    }
  }
  /* Pointer-bind targets: the bind's base-load emission cannot credit the
   * array (pass-1 bases are still unknown, so the emitted literal carries
   * no array reference), and the through-pointer derefs credit only the
   * INDF chain. Without this credit the array drops out of the fixup set,
   * never places, and the bind materializes 0xFFFF -- every deref then
   * reads/writes garbage while the program LOOKS compiled-clean (found by
   * the openarray pins, 2026-10-26). The registry is exact: populated at
   * emit by every OPERATOR_POINTER_ASSIGN. */
  {
    variable_t tgt;
    size_t     ti;

    for (ti = 0; pic_var_pointer_target_get(ti, &tgt); ti++) {
      if (tgt && (VARIABLE_NONE != tgt)) {
        variable_assign_ct_bump(tgt, CTR_BUMP_INCR);
        variable_use_ct_bump(tgt, CTR_BUMP_INCR);
      }
    }
  }
  /* The file-level (root proc) empty _bitbucket is grown to 1 byte in
   * pfile_proc_variable_fixup; pcode never references it, so assign/use stay
   * 0 here. pic_variable_alloc_fixup would otherwise clear its GPR
   * (variable_is_assigned false). gpsim check-asm-symbols and
   * expect bit_clear v__bitbucket 0 need a real address. */
  {
    pfile_proc_t *proc;

    for (proc = pfile_proc_root_get(pf);
         proc;
         proc = pfile_proc_next(proc)) {
      pfile_block_t *blk;

      for (blk = pfile_proc_block_root_get(proc);
           blk;
           blk = pfile_block_next(blk)) {
        variable_t vptr;

        for (vptr = pfile_block_variable_list_head(blk);
             vptr;
             vptr = variable_link_get(vptr)) {
          const char *nm;

          nm = variable_name_get(vptr);
          if (!nm || 0 != strcmp(nm, PFILE_BITBUCKET_VARNAME)) {
            continue;
          }
          if (variable_is_const(vptr)
              || (VARIABLE_DEF_TYPE_FUNCTION == variable_type_get(vptr))) {
            continue;
          }
          if (variable_sz_get(vptr) < 1U) {
            continue;
          }
          if (!variable_assign_ct_get(vptr) && !variable_use_ct_get(vptr)) {
            variable_assign_ct_bump(vptr, CTR_BUMP_INCR);
          }
        }
      }
    }
  }
}

/* Emit the asm equates for file-placed dynamic string handles. */
static void pic_dynstr_registry_emit(pfile_t *pf)
{
  size_t          ct;
  size_t          i;
  variable_t      v;
  int             sz;
  variable_base_t bas;

  ct = pfile_dynstr_reg_ct_get(pf);
  pfile_write(pf, pfile_write_asm,
      "\n%32s; dynamic string handle registry (Phase A; file address of first "
      "byte)\n",
      "");
  pfile_write(pf, pfile_write_asm,
      "%32s; sorted by variable id; v__string_reg_i is first file byte of "
      "handle; stack-frame handles TBD in compaction\n",
      "");
  if (0 == ct) {
    pfile_write(pf, pfile_write_asm,
        "%32s; (no dynamic string handles in registry)\n", "");
    return;
  }
  sz = pfile_write(pf, pfile_write_asm, "v__string_handle_count");
  pfile_write(pf, pfile_write_asm, "%*sEQU %u\n",
      (sz < PIC_LABEL_COLUMN_SZ - 1) ? (PIC_LABEL_COLUMN_SZ - 1 - sz) : 1, "",
      (unsigned) ct);
  for (i = 0; i < ct; i++) {
    v = pfile_dynstr_reg_get(pf, i);
    if (VARIABLE_NONE == v) {
      continue;
    }
    bas = variable_base_get(v, 0);
    sz  = pfile_write(pf, pfile_write_asm, "v__string_reg_%u", (unsigned) i);
    if (VARIABLE_BASE_UNKNOWN == bas) {
      pfile_write(pf, pfile_write_asm, "%*sEQU 0xFFFF  ; ",
          (sz < PIC_LABEL_COLUMN_SZ - 1) ? (PIC_LABEL_COLUMN_SZ - 1 - sz) : 1,
          "");
    } else {
      pfile_write(pf, pfile_write_asm, "%*sEQU 0x%04x  ; ",
          (sz < PIC_LABEL_COLUMN_SZ - 1) ? (PIC_LABEL_COLUMN_SZ - 1 - sz) : 1,
          "", (unsigned) bas);
    }
    (void) pic_variable_tag_dump(pf, pfile_write_asm, v, BOOLEAN_FALSE);
    pfile_write(pf, pfile_write_asm, "\n");
  }
}

char *pic_chip_name_get(pfile_t *pf)
{
  variable_t chip_var;
  char      *chip_name;

  chip_name = 0;
  chip_var = pfile_variable_find(pf, PFILE_LOG_ERR, "target_chip_name", 0);
  if (!variable_is_array(chip_var)) {
    pfile_log(pf, PFILE_LOG_ERR, "\"target_chip_name\" is invalid");
  } else {
    char          *tmp;
    variable_ct_t  ct;
    variable_def_t def;

    def = variable_def_get(chip_var);

    ct = variable_def_member_ct_get(
           variable_def_member_get(def));

    def = variable_def_member_def_get(variable_def_member_get(def));

    tmp = MALLOC(1 + ct);
    if (!tmp) {
      pfile_log_syserr(pf, ENOMEM);
    } else {
      size_t ii;

      for (ii = 0; ii < ct; ii++) {
        tmp[ii] = (char) variable_const_get(chip_var, def, ii);
      }
      tmp[ii] = 0;
      chip_name = tmp;
    }
  }
  variable_release(chip_var);
  return chip_name;
}

void pic_asm_header_write(pfile_t *pf, const char *chip_name)
{
  value_t          code_sz;
  variable_const_t n_code_sz;
  COD_directory_t *COD_dir;

  COD_dir = pfile_COD_dir_get(pf);
  if (COD_dir) {
    COD_directory_processor_set(COD_dir, (const uchar *) chip_name);
    if (pic_is_16bit(pf)) {
      COD_dir->addr_size = 4;
    }
  }
  pfile_write(pf, pfile_write_asm,
      "%32slist p=%s, r=dec\n"
      "%32serrorlevel -306 ; no page boundary warnings\n"
      "%32serrorlevel -302 ; no bank 0 warnings\n"
      "%32serrorlevel -202 ; no 'argument out of range' warnings\n"
      "\n", "", chip_name ? chip_name : "", "", "", "");

  code_sz   = pfile_value_find(pf, PFILE_LOG_ERR, "_code_size");
  n_code_sz = value_const_get(code_sz);
  value_release(code_sz);

  if (pfile_flag_test(pf, PFILE_FLAG_BOOT_FUSES)) {
    value_t     fuses;
    const char *config;
    const char *fmt_pos;
    const char *fmt_val;

    fuses = pfile_value_find(pf, PFILE_LOG_ERR, "_fuses");
    if (pic_is_16bit(pf)) {
      config  = "__config";
      fmt_pos = " 0x%08x";
      fmt_val = " 0x%02x\n";
    } else {
      config  = "__config";
      fmt_pos = " 0x%04x";
      fmt_val = " 0x%04x\n";
    }
    if (value_is_array(fuses)) {
      value_t       base;
      variable_ct_t ii;

      base = pfile_value_find(pf, PFILE_LOG_ERR, "_fuse_base");
      if (value_ct_get(base) != value_ct_get(fuses)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "_fuses and _fuses_base must contain the same number of entries");
      }
      for (ii = 0; ii < value_ct_get(fuses); ii++) {
        value_t tfuses;
        value_t tbase;

        tfuses = value_subscript_set(fuses, ii);
        tbase  = value_subscript_set(base, ii);
        pfile_write(pf, pfile_write_asm, "%37s", config);
        pfile_write(pf, pfile_write_asm, fmt_pos,
            (unsigned long) value_const_get(tbase));
        pfile_write(pf, pfile_write_asm, ",");
        pfile_write(pf, pfile_write_asm, fmt_val,
            (unsigned long) value_const_get(tfuses));
        value_release(tbase);
        value_release(tfuses);
      }
      value_release(base);
    } else {
      pfile_write(pf, pfile_write_asm, "%37s", config);
      pfile_write(pf, pfile_write_asm, fmt_val,
          (unsigned long) value_const_get(fuses));
    }
    value_release(fuses);
  }
  /* set some useful macros; these are done as absolute address because
   * it's easier than trying to determine what the true variable names
   * will be */
  switch (pic_target_cpu_get(pf)) {
    case PIC_TARGET_CPU_NONE:
      break;
    case PIC_TARGET_CPU_12BIT:
      pic12_asm_header_write(pf, n_code_sz);
      break;
    case PIC_TARGET_CPU_14BIT:
      pic14_asm_header_write(pf, n_code_sz);
      break;
    case PIC_TARGET_CPU_16BIT:
      /* must mark _banked and _access as used! */
      {
        value_t tmp;

        tmp = pfile_value_find(pf, PFILE_LOG_ERR, "_banked");
        value_use_ct_bump(tmp, CTR_BUMP_INCR);
        value_release(tmp);

        tmp = pfile_value_find(pf, PFILE_LOG_ERR, "_access");
        value_use_ct_bump(tmp, CTR_BUMP_INCR);
        value_release(tmp);
      }
      break;
    case PIC_TARGET_CPU_14HBIT:
      pic14h_asm_header_write(pf, n_code_sz);
      break;
    case PIC_TARGET_CPU_SX_12:
      break;
    case PIC_TARGET_CPU_MIPS32:
      /* PIC32 asm header is written by the libpic32 back-end
       * (mips_cmd_dump); this path is never reached for PIC32. */
      break;
    case PIC_TARGET_CPU_ESP32:
      /* ESP32 asm content is written by the libesp32 back-end
       * (esp_cmd_dump); this path is never reached for ESP32. */
      break;
  }
  {
    label_t       lptr;
    pfile_proc_t *proc;

    for (proc = pfile_proc_root_get(pf);
         proc;
         proc = pfile_proc_next(proc)) {
      pfile_block_t *blk;

      for (blk = pfile_proc_block_root_get(proc);
           blk;
           blk = pfile_block_next(blk)) {
        variable_t vptr;

        for (vptr = pfile_block_variable_list_head(blk);
             vptr;
             vptr = variable_link_get(vptr)) {
          variable_const_t vdef;

          if (variable_assign_ct_get(vptr) || variable_use_ct_get(vptr)) {
            const char *pname;

            pname = label_name_get(
                pfile_proc_label_get(
                  pfile_block_owner_get(
                    variable_user_data_get(vptr)
                  )
                )
              );
            if (variable_is_const(vptr)) {
              size_t sz;

              if (variable_use_ct_get(vptr) && !variable_is_array(vptr)) {
                vdef = variable_const_get(vptr, variable_def_get(vptr), 0);
                sz = pic_variable_tag_dump(pf, pfile_write_asm, vptr,
                    BOOLEAN_TRUE);
                sz += pfile_write(pf, pfile_write_asm,
                    "%*sEQU %u",
                    (sz < (PIC_LABEL_COLUMN_SZ - 1))
                    ? (PIC_LABEL_COLUMN_SZ - 1 - sz) : 1, "",
                    (unsigned) vdef);
                if (pname) {
                  pfile_write(pf, pfile_write_asm, "%*s; %s(): %s\n",
                      (sz < 43) ? (43 - sz) : 1, " ",
                      pname,
                      variable_name_get(vptr));
                } else {
                  pfile_write(pf, pfile_write_asm, "\n");
                }
              }
            } else if (VARIABLE_DEF_TYPE_FUNCTION != variable_type_get(vptr)) {
              size_t     sz;
              variable_t master;

              vdef = variable_base_get(vptr, 0);

              sz = pic_variable_tag_dump(pf, pfile_write_asm, vptr,
                  BOOLEAN_TRUE);
              pfile_write(pf, pfile_write_asm,
                  "%*sEQU 0x%04x",
                  (sz < (PIC_LABEL_COLUMN_SZ - 1))
                  ? (PIC_LABEL_COLUMN_SZ - 1 - sz) : 1, "",
                  (unsigned) vdef);
              master = variable_master_get(vptr);
              pfile_write(pf, pfile_write_asm, "  ; ");
              if (pname) {
                pfile_write(pf, pfile_write_asm, "%s:", pname);
              }
              pfile_write(pf, pfile_write_asm, "%s", variable_name_get(vptr));
              if (master) {
                variable_base_t offset;

                offset = variable_base_real_get(vptr, 0);
                pfile_write(pf, pfile_write_asm, "-->");
                pic_variable_name_write(pf, pfile_write_asm, master);
                if (offset) {
                  pfile_write(pf, pfile_write_asm, "+%u", offset);
                }
                if (variable_dflag_test(vptr, VARIABLE_DEF_FLAG_BIT)) {
                  pfile_write(pf, pfile_write_asm,
                      ":%u", variable_bit_offset_get(vptr));
                }
              }
              pfile_write(pf, pfile_write_asm, "\n");
            }
          }
        }
      }
    }
    for (lptr = pfile_label_temp_head_get(pf);
         lptr;
         lptr = label_link_get(lptr)) {
      if (label_flag_test(lptr, LABEL_FLAG_USER)) {
        size_t sz;

        sz = pic_label_tag_dump(pf, pfile_write_asm, lptr, BOOLEAN_TRUE);
        pfile_write(pf, pfile_write_asm,
            "%*sEQU 0x%04x\n",
            (sz < PIC_LABEL_COLUMN_SZ - 1)
          ? (PIC_LABEL_COLUMN_SZ - 1 -sz) : 1, "", label_pc_get(lptr));
      }
    }
    pic_dynstr_registry_emit(pf);
  }
}

#define LIT_INVALID ((unsigned) -1)
static void pic_opt_verify16(pfile_t *pf)
{
  pic_code_t code;
  unsigned   dact;
  unsigned   dact_err;
  unsigned   bank_sz;

  dact     = 0;
  dact_err = 0;
  bank_sz  = pic_target_bank_size_get(pf);
  for (code = pic_code_list_head_get(pf);
       code;
       code = pic_code_next_get(code)) {
    if (pic_code_depth_get(code) != -1U) {
      value_t      val;

      val = pic_code_value_get(code);
      /*
       * movlw -- no warning, this is taking the address of the variable
       * lfsr  -- ignores BSR using all 16 bits of the variable
       */
        if (val 
          && !value_is_shared(val)
          && (PIC_OPCODE_MOVLW != pic_code_op_get(code))
          && (PIC_OPCODE_LFSR != pic_code_op_get(code))
          && (PIC_OPCODE_MOVLB != pic_code_op_get(code))) {
        unsigned long exp;

        if (!pic_code_bsr_verify_data_addr(pf, code, &exp)) {
          /* Not a direct banked file operand (e.g. indirect, movlw
           * immediate, const non-pointer, label HIGH/UPPER fragment). */
          continue;
        }
        if (pic_shared_bank_list_covers_byte(pf, exp & 0x0fffUL)) {
          continue;
        }
        dact++;
        /* 12-bit linear data: same model as pic_instr_append_daop MOVLB literal
         * (full_file / bank_sz) plus low bits of the file operand. pic_code_bsr_get
         * holds that full bank index from the BSR worklist (see picbsrop.c), not
         * only BSR<3:0>; hybrid 14H uses bank_sz 128 and bank indices > 15.
         * PIC18 access bank (0x000–0x05F, 0xF60–0xFFF): hardware ignores BSR for
         * those file addresses; MOVLB may be elided while the worklist still holds
         * a prior bank — do not compare BSR×bank+low to exp there.
         * PIC16F1 / 14H hybrid: low GPR 0x000–0x05F is likewise not bank-selected by
         * BSR in the same way as 0x080+ (see docs/large_array.md / device FRM). */
        {
          uchar         bsr;
          unsigned long exp12;
          unsigned long got;
          boolean_t     skip_bsr_linear;

          bsr   = pic_code_bsr_get(code);
          exp12 = exp & 0x0fffUL;
          skip_bsr_linear = BOOLEAN_FALSE;
          if (pic_is_16bit(pf)) {
            if (exp12 <= 0x05fU || exp12 >= 0xf60U) {
              skip_bsr_linear = BOOLEAN_TRUE;
            }
          } else if (pic_is_14bit_hybrid(pf)) {
            if (exp12 <= 0x05fU) {
              skip_bsr_linear = BOOLEAN_TRUE;
            }
          }
          if ((PIC_BSR_INDETERMINATE != bsr) && (PIC_BSR_UNKNOWN != bsr)) {
            if (skip_bsr_linear) {
              got = exp12;
            } else {
              got = (((unsigned long) (unsigned) bsr * (unsigned long) bank_sz)
                  + (exp & (((unsigned long) bank_sz) - 1UL))) & 0x0fffUL;
            }
            if (got != exp12) {
              if (pic_opcode_is_conditional(pic_code_op_get(code))) {
                /* A skip tests its own operand in the bank in place at the
                 * time it runs.  Its slot holds the instruction it skips, so
                 * the slot cannot also carry the bank select for that
                 * instruction: a mis-banked skip is always a wrong test, never
                 * a benign annotation slip.  Fail the build rather than ship an
                 * image that reads the wrong file byte. */
                pfile_log(pf, PFILE_LOG_ERR,
                  "data error at 0x%08lx (got %lx expected %lx): "
                  "mis-banked skip; a bank select cannot share the skip slot",
                  (unsigned long) pic_code_pc_get(code), got, exp12);
              } else {
                pfile_log(pf, PFILE_LOG_WARN,
                  "data error at 0x%08lx (got %lx expected %lx)",
                  (unsigned long) pic_code_pc_get(code), got, exp12);
              }
              dact_err++;
            }
          }
        }
      }
    }
  }
  pfile_log(pf, PFILE_LOG_INFO, "%u data accesses checked, %u errors",
    dact, dact_err);
}

static void pic_opt_verify14h(pfile_t *pf)
{
  pic_code_t code;
  unsigned   brct;
  unsigned   brct_err;

  brct     = 0;
  brct_err = 0;
  for (code = pic_code_list_head_get(pf);
       code;
       code = pic_code_next_get(code)) {
    /*
     * See the coment above pic_opt_verify.
     */
    if (pic_code_depth_get(code) != -1U) {
      pic_opcode_t op;

      op = pic_code_op_get(code);
      if ((PIC_OPCODE_GOTO == op)
        || (PIC_OPCODE_CALL == op)) {
        label_t            dst;
        pic_pc_t           dst_pc;
        pic_pclath_state_t pclath;
        
        dst    = pic_code_brdst_get(code);
        dst_pc = label_pc_get(dst);
        pic_code_pclath_get(code, &pclath);

        brct++;
        /* PIC_PCLATH_INDETERMINATE means the databits walk could not pin the
         * page (e.g. task-dispatch table jumps on 14E hybrid); comparing it
         * against dst_pc>>8 is a false positive, not a codegen error. */
        if ((PIC_PCLATH_INDETERMINATE != pclath.before)
          && ((dst_pc >> 8) != pclath.before)) {
          pfile_log(pf, PFILE_LOG_WARN, "branch error at 0x%04x:"
            " pclath 0x%04x, should be 0x%04x",
            (unsigned) pic_code_pc_get(code),
            (unsigned) pclath.before,
            (unsigned) dst_pc >> 8);
          brct_err++;
        }
      }
    }
  }
  pfile_log(pf, PFILE_LOG_INFO, "%u branches checked, %u errors",
    brct, brct_err);
}

/* INDF traffic uses FSR and STATUS<IRP>; pic_opt_verify14 only compares
 * STATUS<RP1:RP0> from pic_code_databits_get to a static file byte. Skip rows
 * whose operand is the machine INDF value (_ind / _ind0 / … from pic_indirect_get). */
static boolean_t pic_opt_verify14_operand_is_indf(pfile_t *pf, value_t val)
{
  variable_t  vv;
  size_t      w;
  value_t     indv;

  vv = value_variable_get(val);
  if (!vv) {
    return BOOLEAN_FALSE;
  }
  for (w = 0; w < 4; w++) {
    indv = pic_indirect_get(pf, PFILE_LOG_NONE, w);
    if (indv) {
      if (value_variable_get(indv) == vv) {
        value_release(indv);
        return BOOLEAN_TRUE;
      }
      value_release(indv);
    }
  }
  return BOOLEAN_FALSE;
}

/* pic_isr_cleanup emits restore without fresh daops; ISR body may leave RP in a
 * bank unrelated to these operands (see pic_isr_cleanup MOVF/SWAPF sequence). */
static boolean_t pic_opt_verify14_operand_isr_scratch(pfile_t *pf, variable_t v)
{
  variable_t mw;
  variable_t ms;
  variable_t mp;
  variable_t vv;
  boolean_t  hit;

  if (!v) {
    return BOOLEAN_FALSE;
  }
  vv = variable_master_get(v);
  mw = pfile_variable_find(pf, PFILE_LOG_NONE, "_pic_isr_w", 0);
  ms = pfile_variable_find(pf, PFILE_LOG_NONE, "_pic_isr_status", 0);
  mp = pfile_variable_find(pf, PFILE_LOG_NONE, "_pic_isr_pclath", 0);
  hit = BOOLEAN_FALSE;
  if (mw && (v == mw || vv == mw)) {
    hit = BOOLEAN_TRUE;
  } else if (ms && (v == ms || vv == ms)) {
    hit = BOOLEAN_TRUE;
  } else if (mp && (v == mp || vv == mp)) {
    hit = BOOLEAN_TRUE;
  }
  if (mw) {
    variable_release(mw);
  }
  if (ms) {
    variable_release(ms);
  }
  if (mp) {
    variable_release(mp);
  }
  return hit;
}

/* datalo_set X / movf X,w / movwf Y — RP already matches X before movf; movf does
 * not change RP0/RP1; verify dbits.before on movwf Y can be stale (serial_hw_data put). */
static boolean_t pic_opt_verify14_skip_datalo_movf_movwf(const pic_code_t code)
{
  pic_code_t   movf_c;
  pic_code_t   walk;
  pic_opcode_t dop;
  value_t      daop_val;
  value_t      movf_val;
  variable_t   vd;
  variable_t   vm;
  unsigned     hops;

  if (PIC_OPCODE_MOVWF != pic_code_op_get(code)) {
    return BOOLEAN_FALSE;
  }
  movf_c = pic_code_prev_get(code);
  if (!movf_c || (PIC_OPCODE_MOVF != pic_code_op_get(movf_c))) {
    return BOOLEAN_FALSE;
  }
  movf_val = pic_code_value_get(movf_c);
  if (!movf_val) {
    return BOOLEAN_FALSE;
  }
  vm = value_variable_get(movf_val);
  if (!vm) {
    return BOOLEAN_FALSE;
  }
  walk = movf_c;
  for (hops = 0U; hops < 12U; hops++) {
    walk = pic_code_prev_get(walk);
    if (!walk) {
      return BOOLEAN_FALSE;
    }
    dop = pic_code_op_get(walk);
    if ((PIC_OPCODE_DATALO_CLR == dop) || (PIC_OPCODE_DATALO_SET == dop)
        || (PIC_OPCODE_DATAHI_CLR == dop) || (PIC_OPCODE_DATAHI_SET == dop)) {
      daop_val = pic_code_value_get(walk);
      if (!daop_val) {
        return BOOLEAN_FALSE;
      }
      vd = value_variable_get(daop_val);
      if (!vd || (vd != vm)) {
        if (!vd || !vm
            || (value_base_get(daop_val) != value_base_get(movf_val))) {
          return BOOLEAN_FALSE;
        }
      }
      return (boolean_t) (pic_code_ofs_get(walk) == pic_code_ofs_get(movf_c));
    }
  }
  return BOOLEAN_FALSE;
}

static boolean_t pic_opt_verify14_skip_after_movlw(const pic_code_t code)
{
  pic_code_t p;

  p = pic_code_prev_get(code);
  return (boolean_t) (p && (PIC_OPCODE_MOVLW == pic_code_op_get(p)));
}

static boolean_t pic_opt_verify14_skip_same_rp_expect_as_prev(pfile_t *pf,
  const pic_code_t code, const value_t val,
  unsigned long ff,
  unsigned bank_sz14, pic_opcode_t op_datalo, pic_opcode_t op_datahi)
{
  pic_code_t   prev;
  value_t      pval;
  unsigned long pff;
  pic_opcode_t p_datalo;
  pic_opcode_t p_datahi;

  prev = pic_code_prev_get(code);
  if (!prev) {
    return BOOLEAN_FALSE;
  }
  pval = pic_code_value_get(prev);
  if (!pval || !val || value_is_shared(pval) || value_is_shared(val)
      || value_is_indirect(pval) || value_is_indirect(val)
      || pic_opt_verify14_operand_is_indf(pf, pval)
      || pic_opt_verify14_operand_is_indf(pf, val)
      || (VARIABLE_BASE_UNKNOWN == value_base_get(pval))
      || (VARIABLE_BASE_UNKNOWN == value_base_get(val))) {
    return BOOLEAN_FALSE;
  }
  pff = (unsigned long) value_base_get(pval);
  {
    value_t bofs;

    bofs = value_baseofs_get(pval);
    if (bofs && value_is_const(bofs)) {
      pff += (unsigned long) value_const_get(bofs);
    }
    pff += (unsigned long) (value_bit_offset_get(pval) / 8);
    pff += (unsigned long) pic_code_ofs_get(prev);
  }
  if (pic_shared_bank_list_covers_byte(pf, pff)
      || pic_shared_bank_list_covers_byte(pf, ff)) {
    return BOOLEAN_FALSE;
  }
  p_datalo = pic_value_datalo_get(pf, pval);
  if (PIC_OPCODE_NONE != p_datalo) {
    p_datalo = (pff & (unsigned long) bank_sz14)
        ? PIC_OPCODE_DATALO_SET
        : PIC_OPCODE_DATALO_CLR;
  }
  p_datahi = pic_value_datahi_get(pf, pval);
  if (PIC_OPCODE_NONE != p_datahi) {
    p_datahi = (pff & (unsigned long) (2U * bank_sz14))
        ? PIC_OPCODE_DATAHI_SET
        : PIC_OPCODE_DATAHI_CLR;
  }
  return (boolean_t) ((p_datalo == op_datalo) && (p_datahi == op_datahi));
}

/* Bank is already selected for this operand by a preceding DATALO/DATAHI for the
 * same variable and ofs (possibly with only MOVLW insns in between, e.g. load
 * literal then bank-select then store). pic_opt_verify14 compares dbits.before on
 * the file op to ff-derived RP expectation; after GOP/databits edits `before` can
 * be stale while the paired sequence remains correct. */
static boolean_t pic_opt_verify14_skip_after_bank_daop(
  const pic_code_t code,
  const value_t val)
{
  pic_code_t   p;
  pic_opcode_t pop;
  value_t      pval;
  variable_t   v0;
  variable_t   v1;

  v0 = value_variable_get(val);
  if (!v0) {
    return BOOLEAN_FALSE;
  }
  for (p = pic_code_prev_get(code); p; p = pic_code_prev_get(p)) {
    pop = pic_code_op_get(p);
    if (PIC_OPCODE_MOVLW == pop) {
      continue;
    }
    if ((PIC_OPCODE_DATALO_CLR != pop)
        && (PIC_OPCODE_DATALO_SET != pop)
        && (PIC_OPCODE_DATAHI_CLR != pop)
        && (PIC_OPCODE_DATAHI_SET != pop)) {
      return BOOLEAN_FALSE;
    }
    pval = pic_code_value_get(p);
    if (!pval) {
      return BOOLEAN_FALSE;
    }
    v1 = value_variable_get(pval);
    if (pic_code_ofs_get(code) != pic_code_ofs_get(p)) {
      return BOOLEAN_FALSE;
    }
    if (v1 && (v0 == v1)) {
      return BOOLEAN_TRUE;
    }
    if (v1 && v0
        && (value_base_get(pval) == value_base_get(val))) {
      return BOOLEAN_TRUE;
    }
    return BOOLEAN_FALSE;
  }
  return BOOLEAN_FALSE;
}

/* 
 * Go through the code looking for all call/goto operations
 * and data operations. Make sure the various bits are set
 * correctly such that the destination or variable is reachable
 */
static void pic_opt_verify14(pfile_t *pf)
{
  pic_code_t code;
  unsigned   brct;
  unsigned   brct_err;
  unsigned   dact;
  unsigned   dact_err;

  brct     = 0;
  brct_err = 0;
  dact     = 0;
  dact_err = 0;
  for (code = pic_code_list_head_get(pf);
       code;
       code = pic_code_next_get(code)) {
    /* See the comment above pic_opt_verify. */
    if (pic_code_depth_get(code) != -1U) {
      pic_opcode_t op;

      op = pic_code_op_get(code);

      if ((PIC_OPCODE_GOTO == op)
          || (PIC_OPCODE_CALL == op)) {
        label_t                dst;
        unsigned               lit;
        pic_branchbits_state_t bbits;

        dst = pic_code_brdst_get(code);
        lit = label_pc_get(dst) & (pic_target_page_size_get(pf) - 1);
        pic_code_branchbits_get(code, &bbits);
        if (PIC_BITSTATE_SET == bbits.before.pclath3) {
          lit |= pic_target_page_size_get(pf);
        } else if (PIC_BITSTATE_CLR != bbits.before.pclath3) {
          lit = LIT_INVALID;
        }
        if (PIC_BITSTATE_SET == bbits.before.pclath4) {
          lit |= 2 * pic_target_page_size_get(pf);
        } else if (PIC_BITSTATE_CLR != bbits.before.pclath4) {
          lit = LIT_INVALID;
        }
        brct++;
        if ((LIT_INVALID == lit) || (lit != label_pc_get(dst))) {
          pfile_log(pf, PFILE_LOG_WARN, 
            "branch error at 0x%04x: got 0x%04x expected 0x%04x",
                (unsigned) pic_code_pc_get(code), 
                lit, 
                (unsigned) label_pc_get(dst));
          brct_err++;
        }
      } else if (
           (PIC_OPCODE_DATALO_CLR != op)
        && (PIC_OPCODE_DATALO_SET != op)
        && (PIC_OPCODE_DATAHI_CLR != op)
        && (PIC_OPCODE_DATAHI_SET != op)
        && (PIC_OPCODE_MOVLW != op)) {
        value_t val;

        val = pic_code_value_get(code);
        if (val && !value_is_shared(val)) {
          pic_databits_state_t dbits;
          pic_opcode_t         op_datalo;
          pic_opcode_t         op_datahi;
          boolean_t            err;
          unsigned long        ff;
          unsigned             bank_sz14;

          /* Indirect / FSR-backed ops: RP/IRP state is dynamic; pic_daop.c already
           * pessimizes after CALL. Comparing static ff to dbits.before is noisy. */
          if (value_is_indirect(val) || pic_code_memval_get(code)) {
            continue;
          }
          if (pic_opt_verify14_operand_is_indf(pf, val)) {
            continue;
          }
          if (pic_opt_verify14_operand_isr_scratch(pf, value_variable_get(val))) {
            continue;
          }
          if (VARIABLE_BASE_UNKNOWN == value_base_get(val)) {
            continue;
          }
          {
            value_t bofs;

            ff = (unsigned long) value_base_get(val);
            bofs = value_baseofs_get(val);
            if (bofs && value_is_const(bofs)) {
              ff += (unsigned long) value_const_get(bofs);
            }
            ff += (unsigned long) (value_bit_offset_get(val) / 8);
            ff += (unsigned long) pic_code_ofs_get(code);
            if (pic_shared_bank_list_covers_byte(pf, ff)) {
              continue;
            }
          }

          /* pic_value_datalo/datahi use value_base only; indexed and pseudo-array
           * ops (see docs/large_array.md) carry the byte offset in pic_code_ofs. Expect
           * STATUS<RP1:RP0> from the *effective* linear file byte ff, not the
           * declaration base alone. Keep PIC_OPCODE_NONE when the variable mirrors
           * across RP-insensitive regions (original pic_value_* logic). */
          bank_sz14 = pic_target_bank_size_get(pf);
          op_datalo = pic_value_datalo_get(pf, val);
          if (PIC_OPCODE_NONE != op_datalo) {
            op_datalo = (ff & (unsigned long) bank_sz14)
                ? PIC_OPCODE_DATALO_SET
                : PIC_OPCODE_DATALO_CLR;
          }
          op_datahi = pic_value_datahi_get(pf, val);
          if (PIC_OPCODE_NONE != op_datahi) {
            op_datahi = (ff & (unsigned long) (2U * bank_sz14))
                ? PIC_OPCODE_DATAHI_SET
                : PIC_OPCODE_DATAHI_CLR;
          }
          pic_code_databits_get(code, &dbits);

          err = BOOLEAN_FALSE;
          /*
           * Only flag a *definite* bank-select mismatch. INDETERMINATE/UNKNOWN
           * means the data-bit walk gave up (e.g. after CALL the callee may
           * have changed STATUS<RP>), so requiring exact CLR/SET would produce
           * false positives — notably on l__pic_indirect after call.
           */
          if (PIC_OPCODE_NONE != op_datalo) {
            if (PIC_OPCODE_DATALO_SET == op_datalo) {
              err = PIC_BITSTATE_CLR == dbits.before.rp0;
            } else {
              err = PIC_BITSTATE_SET == dbits.before.rp0;
            }
          }

          if (PIC_OPCODE_NONE != op_datahi) {
            if (PIC_OPCODE_DATAHI_SET == op_datahi) {
              err = err || (PIC_BITSTATE_CLR == dbits.before.rp1);
            } else {
              err = err || (PIC_BITSTATE_SET == dbits.before.rp1);
            }
          }

          dact++;
          if (err && pic_opt_verify14_skip_datalo_movf_movwf(code)) {
            err = BOOLEAN_FALSE;
          }
          if (err && pic_opt_verify14_skip_after_movlw(code)) {
            err = BOOLEAN_FALSE;
          }
          if (err && pic_opt_verify14_skip_same_rp_expect_as_prev(pf, code, val,
              ff, bank_sz14, op_datalo, op_datahi)) {
            err = BOOLEAN_FALSE;
          }
          if (err && pic_opt_verify14_skip_after_bank_daop(code, val)) {
            err = BOOLEAN_FALSE;
          }
          if (err) {
            pfile_log(pf, PFILE_LOG_WARN,
              "data error at 0x%04x",
                  (unsigned) pic_code_pc_get(code));
            dact_err++;
          }
        }
      }
    }
  }
  pfile_log(pf, PFILE_LOG_INFO, "%u branches checked, %u errors",
    brct, brct_err);
  pfile_log(pf, PFILE_LOG_INFO, "%u data accesses checked, %u errors",
    dact, dact_err);
}

/*
 * True when MOVLB after a skip-conditional only re-selects the bank for the
 * same *data file byte* the skip already touched. Uses emit-time
 * pic_code_bank_op_linear_* only (same resolution as pic_code_bsr_verify_data_addr)
 * plus PC adjacency (fall-through successor == skipped-over insn); no
 * verifier-side address recomputation.
 */
static boolean_t pic_opt_verify_skip_movl_same_file_operand(pfile_t *pf,
    const pic_code_t sc, const pic_code_t lb)
{
  unsigned long     addr_sc;
  unsigned long     addr_lb;
  pic_target_cpu_t  cpu;
  pic_pc_t          pc_expect;

  if (!pic_is_16bit(pf) && !pic_is_14bit_hybrid(pf)) {
    return BOOLEAN_FALSE;
  }
  if (!pic_code_bank_op_linear_fetch(sc, &addr_sc)
      || !pic_code_bank_op_linear_fetch(lb, &addr_lb)) {
    return BOOLEAN_FALSE;
  }
  cpu = pic_target_cpu_get(pf);
  pc_expect = pic_code_pc_get(sc) + (pic_pc_t) pic_code_sz_get(sc, cpu);
  if (pic_code_pc_get(lb) != pc_expect) {
    return BOOLEAN_FALSE;
  }
  return (boolean_t) (addr_sc == addr_lb);
}

/*
 * Verify that the skip instructions (btfss, btfsc, etc.) do not skip
 * data or code bit operations. The only time this is currently valid
 * is with IRP, and then the sequence must be:
 *    bcf IRP,...
 *    btfsc ...
 *    bsf IRP,...
 */
static void pic_opt_verify_skip(pfile_t *pf)
{
  pic_code_t code;
  unsigned   skipct;
  unsigned   skipct_err;
  boolean_t  last_was_sc; /* last was skip conditional */
  pic_code_t last_sc_code;

  skipct       = 0;
  skipct_err   = 0;
  last_was_sc  = BOOLEAN_FALSE;
  last_sc_code = PIC_CODE_NONE;
  for (code = pic_code_list_head_get(pf);
       code;
       code = pic_code_next_get(code)) {
    if (pic_code_depth_get(code) != -1U) {
      if (pic_code_is_exec(code)) {
        switch (pic_code_op_get(code)) {
          case PIC_OPCODE_BTFSC:
          case PIC_OPCODE_BTFSS:
          case PIC_OPCODE_DECFSZ:
          case PIC_OPCODE_DCFSNZ:
          case PIC_OPCODE_INCFSZ:
          case PIC_OPCODE_INFSNZ:
            last_was_sc  = BOOLEAN_TRUE;
            last_sc_code = code;
            skipct++;
            break;
          default:
            if (last_was_sc) {
              boolean_t warn;

              warn = BOOLEAN_TRUE;
              if ((PIC_OPCODE_MOVLB == pic_code_op_get(code))
                  && (PIC_CODE_NONE != last_sc_code)
                  && pic_opt_verify_skip_movl_same_file_operand(pf,
                    last_sc_code, code)) {
                warn = BOOLEAN_FALSE;
              }
              if (warn) {
                switch (pic_code_op_get(code)) {
                  case PIC_OPCODE_MOVLB:
                  case PIC_OPCODE_MOVLP:
                  case PIC_OPCODE_DATALO_CLR:
                  case PIC_OPCODE_DATALO_SET:
                  case PIC_OPCODE_DATAHI_CLR:
                  case PIC_OPCODE_DATAHI_SET:
                  case PIC_OPCODE_BRANCHLO_CLR:
                  case PIC_OPCODE_BRANCHLO_SET:
                  case PIC_OPCODE_BRANCHHI_CLR:
                  case PIC_OPCODE_BRANCHHI_SET:
                    pfile_log(pf, PFILE_LOG_WARN,
                      "skip error at 0x%04x",
                        (unsigned) pic_code_pc_get(code));
                    skipct_err++;
                    break;
                  default:
                    break;
                }
              }
              last_was_sc  = BOOLEAN_FALSE;
              last_sc_code = PIC_CODE_NONE;
            }
        }
      }
    }
  }
  pfile_log(pf, PFILE_LOG_INFO, "%u skips checked, %u errors",
    skipct, skipct_err);
  
}

/*
 * Sometimes a bit of code will either go unused, or appear unused.
 * If this bit has the NO_OPTIMIZE flag set, then it will not be removed
 * but also it will not have the appropriate bank/data/bsr bits set.
 * In that case, just skip the check. If this is caused by the compiler
 * determining during PIC code generation that a variable is really
 * constant, no issues as the code really isn't used. Alternately, if
 * it's caused by a user implementing a jump table (which the compiler
 * cannot see) it's the user's responsibility to determine that everything
 * is set up correctly.
 *   Another way to handle this is to separate out NO_OPTIMIZE (user
 * requested) and NO_OPTIMIZE (internal compiler) and allow the later to
 * be removed.
 */
static void pic_opt_verify(pfile_t *pf)
{
  if (0 == pfile_errct_get(pf)) {
    if (pic_is_14bit(pf)) {
      pic_opt_verify14(pf);
    } else if (pic_is_14bit_hybrid(pf)) {
      pic_opt_verify14h(pf);
      pic_opt_verify16(pf);
    } else if (pic_is_16bit(pf)) {
      pic_opt_verify16(pf);
    }
    pic_opt_verify_skip(pf);
  }
}

/* Pass-0 and pass-1 PIC instruction lists can differ (e.g. lookup/const-table
 * handling on a later pass). pic_variable_alloc_fixup reclaims bases when
 * use/assign are both zero; counts from pass 0 alone miss pass-1-only file
 * ops, so fixup can clear a base to VARIABLE_BASE_UNKNOWN and MOVLB then uses
 * 0xffff/256. We run three passes: 0) emit + stash counts, 1) emit + merge with
 * stash + allocate, 2) final emit with real bases. PIC18/14h MOVLB from
 * pic_instr_append_daop is emitted as a literal op but also carries
 * pic_code_value for the data operand so pic_variable_counters_set counts it. */


static void pic_var_use_stash_reset(void)
{
  if (pic_state.var_use_stash) {
    FREE(pic_state.var_use_stash);
  }
  pic_state.var_use_stash     = 0;
  pic_state.var_use_stash_n   = 0;
  pic_state.var_use_stash_alloc = 0;
}

static void pic_var_use_stash_from_pass0(pfile_t *pf)
{
  pfile_proc_t *proc;

  pic_var_use_stash_reset();
  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    pfile_block_t *blk;

    for (blk = pfile_proc_block_root_get(proc);
         blk;
         blk = pfile_block_next(blk)) {
      variable_t v;

      for (v = pfile_block_variable_list_head(blk);
           v;
           v = variable_link_get(v)) {
        void *tmp;
        if (variable_is_const(v)) {
          continue;
        }
        if (pic_state.var_use_stash_n == pic_state.var_use_stash_alloc) {
          size_t nalloc;

          nalloc = (pic_state.var_use_stash_alloc) ? 2U * pic_state.var_use_stash_alloc
              : 1024U;
          tmp = REALLOC(pic_state.var_use_stash,
              nalloc * sizeof(*pic_state.var_use_stash));
          if (!tmp) {
            pfile_log_syserr(pf, ENOMEM);
            return;
          }
          pic_state.var_use_stash       = tmp;
          pic_state.var_use_stash_alloc = nalloc;
        }
        {
          size_t n;

          n   = pic_state.var_use_stash_n;
          pic_state.var_use_stash[n].v = v;
          pic_state.var_use_stash[n].u = variable_use_ct_get(v);
          pic_state.var_use_stash[n].a = variable_assign_ct_get(v);
          pic_state.var_use_stash_n    = n + 1U;
        }
      }
    }
  }
}

static void pic_var_use_stash_merge_pass1(pfile_t *pf)
{
  size_t ii;

  (void) pf;
  for (ii = 0; ii < pic_state.var_use_stash_n; ii++) {
    variable_t v;
    ctr_t      u;
    ctr_t      a;
    ctr_t      u1;
    ctr_t      a1;

    v  = pic_state.var_use_stash[ii].v;
    u  = pic_state.var_use_stash[ii].u;
    a  = pic_state.var_use_stash[ii].a;
    u1 = variable_use_ct_get(v);
    a1 = variable_assign_ct_get(v);
    if (u > u1) {
      u1 = u;
    }
    if (a > a1) {
      a1 = a;
    }
    variable_use_ct_set(v, u1);
    variable_assign_ct_set(v, a1);
  }
  pic_var_use_stash_reset();
}

/* Reentrancy-guard necessity. The guard (frame push/pop around a second
 * activation) protects the procedure's frame: parameters and locals. A
 * frame holding nothing but a _bitbucket that this procedure's generated
 * code never references has nothing to protect. Only the file-level (root
 * proc) bucket is grown to one byte for symbol visibility; per-procedure
 * empty buckets stay size 0 and no longer inflate frame_sz, but a reentrant
 * procedure that packs bits still carries a referenced bucket, so the guard
 * must know whether the bucket is actually live.
 *
 * The bucket's use/assign counters cannot answer this: counters_set
 * deliberately bumps unused buckets so allocation keeps their GPR. So
 * after pass-0 emission (complete code list, before the pass-1 reset)
 * we scan the list once and record, per procedure, whether its bucket
 * variable is actually referenced (value or memval, master chain).
 * Passes 1-2 consult the table; until it exists, stay conservative. */


static void pic_reentrancy_scan_reset(void)
{
  FREE(pic_state.reentrancy_scan);
  pic_state.reentrancy_scan       = 0;
  pic_state.reentrancy_scan_n     = 0;
  pic_state.reentrancy_scan_valid = BOOLEAN_FALSE;
}

static variable_t pic_reentrancy_bucket_find(pfile_proc_t *proc)
{
  pfile_block_t *blk;

  for (blk = pfile_proc_block_root_get(proc);
      blk;
      blk = pfile_block_next(blk)) {
    variable_t vptr;

    for (vptr = pfile_block_variable_list_head(blk);
        vptr;
        vptr = variable_link_get(vptr)) {
      const char *nm;

      nm = variable_name_get(vptr);
      if (nm && !strcmp(nm, PFILE_BITBUCKET_VARNAME)) {
        return vptr;
      }
    }
  }
  return VARIABLE_NONE;
}

static variable_t pic_reentrancy_value_master(value_t val)
{
  variable_t var;

  if (VALUE_NONE == val) {
    return VARIABLE_NONE;
  }
  var = value_variable_get(val);
  while (var && variable_master_get(var)) {
    var = variable_master_get(var);
  }
  return var;
}

static void pic_reentrancy_guard_scan(pfile_t *pf)
{
  pfile_proc_t *proc;
  pic_code_t    code;
  size_t        ii;

  pic_reentrancy_scan_reset();
  for (proc = pfile_proc_root_get(pf);
      proc;
      proc = pfile_proc_next(proc)) {
    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)) {
      variable_t bucket;

      bucket = pic_reentrancy_bucket_find(proc);
      if (bucket) {
        pic_reentrancy_scan_t *tmp;

        tmp = REALLOC(pic_state.reentrancy_scan,
            (pic_state.reentrancy_scan_n + 1) * sizeof(*pic_state.reentrancy_scan));
        if (!tmp) {
          pfile_log_syserr(pf, ENOMEM);
          pic_reentrancy_scan_reset();
          return;
        }
        pic_state.reentrancy_scan = tmp;
        pic_state.reentrancy_scan[pic_state.reentrancy_scan_n].proc   = proc;
        pic_state.reentrancy_scan[pic_state.reentrancy_scan_n].bucket = bucket;
        pic_state.reentrancy_scan[pic_state.reentrancy_scan_n].used   = BOOLEAN_FALSE;
        pic_state.reentrancy_scan_n++;
      }
    }
  }
  for (code = pic_code_list_head_get(pf); code;
      code = pic_code_next_get(code)) {
    cmd_t      cmd;
    value_t    refs[2];
    variable_t mv[2];

    cmd = pic_code_cmd_get(code);
    if (!cmd) {
      continue;
    }
    refs[0] = pic_code_value_get(code);
    refs[1] = pic_code_memval_get(code);
    if (VALUE_NONE == refs[1]) {
      refs[1] = refs[0];
    }
    mv[0] = pic_reentrancy_value_master(refs[0]);
    mv[1] = pic_reentrancy_value_master(refs[1]);
    if ((VARIABLE_NONE == mv[0]) && (VARIABLE_NONE == mv[1])) {
      continue;
    }
    for (ii = 0; ii < pic_state.reentrancy_scan_n; ii++) {
      if (!pic_state.reentrancy_scan[ii].used
          && ((mv[0] == pic_state.reentrancy_scan[ii].bucket)
            || (mv[1] == pic_state.reentrancy_scan[ii].bucket))) {
        pic_state.reentrancy_scan[ii].used = BOOLEAN_TRUE;
      }
    }
  }
  pic_state.reentrancy_scan_valid = BOOLEAN_TRUE;
}

/* TRUE when the reentrancy guard must be emitted for this procedure:
 * the frame contains parameters/locals, or a bucket the code uses */
static boolean_t pic_proc_reentrant_guard_needed(pfile_t *pf,
    pfile_proc_t *proc)
{
  pfile_block_t *blk;
  size_t         ii;

  (void) pf;
  for (blk = pfile_proc_block_root_get(proc);
      blk;
      blk = pfile_block_next(blk)) {
    variable_t vptr;

    for (vptr = pfile_block_variable_list_head(blk);
        vptr;
        vptr = variable_link_get(vptr)) {
      const char *nm;

      if (!variable_is_auto(vptr) || variable_is_volatile(vptr)) {
        continue;
      }
      nm = variable_name_get(vptr);
      if (!nm || strcmp(nm, PFILE_BITBUCKET_VARNAME)) {
        return BOOLEAN_TRUE; /* a real frame member */
      }
      /* the bucket: decided below by the pass-0 scan */
    }
  }
  if (!pic_state.reentrancy_scan_valid) {
    return BOOLEAN_TRUE; /* no scan yet (pass 0): conservative */
  }
  for (ii = 0; ii < pic_state.reentrancy_scan_n; ii++) {
    if (pic_state.reentrancy_scan[ii].proc == proc) {
      return pic_state.reentrancy_scan[ii].used;
    }
  }
  return BOOLEAN_TRUE;
}

/* the post-emission optimization tail (everything that changes code
 * size, excluding stack-depth/verify which only read). Called once on
 * the real final list, and by the PIC18 layout trials so candidate
 * layouts are measured under the same optimizations. */
static void pic_code_tail_optimize(pfile_t *pf)
{
  /* Attach the nested-skip join labels before anything walks or rewrites the
   * list: their targets are the skips' final successors. */
  pic_instr_after_flush_all(pf);
  pic_lookup_unreferenced_pcl_stub_remove(pf);
  /* RJ: For debugging purposes it is sometimes handy to disable these optimizations.
     If you remove pic_code_bsr_optimize() you get data errors, seen when compiling for PIC_14H. */
  pic_w_value_optimize(pf);
  pic_code_branch_optimize(pf); 
  pic_code_return_literal_optimimze(pf);
  pic_code_branch_optimize(pf); 
  pic_code_bsr_optimize(pf);
  pic_code_free_unused(pf);
  /* Dead-code removal shrinks the CFG; re-run BSR opt so merges are not
   * overly pessimistic from paths that no longer exist. */
  pic_code_bsr_optimize(pf);
  pic_code_skip_cond_optimize(pf);
  pic_code_databits_optimize(pf); 
  pic_code_databits_remove(pf); 
  pic_w_value_optimize1(pf);

 

  /* each time something is removed, we must again go through the branchbits
     optimization. otherwise the code could be larger than necessary.
     For example, say the code is 2K + 1 byte. The first
     pic_code_branchbits_optimize() will have to address both PCLATH bits.
     pic_code_branchbits_remove() will notice
     the smaller size and remove all PCLATH<4> instructions. When these
     instructions are removed, the code size could fall below 2K in which
     case there is no reason to have *any* PCLATH instructions */ 
if (pic_is_12bit(pf) || pic_is_14bit(pf)) {
    /* The following function also calls pic_code_skip_cond_optimize(pf) */
    pic_code_branchbits_remove(pf); 
    do {
      pic_code_branchbits_optimize(pf);
    } while (pic_code_branchbits_remove(pf));
  } else if (pic_is_14bit_hybrid(pf)) {
    /* RJ: The following function removes the not needed movlp HIGH instructions. 
            This part of the code has the problem mentioned in compiler issue #12. 
            No solution for that yet but only occurs when the loop is empty. */
    pic_code_movlp_optimize(pf);
    /* RJ: The following code solves issue #12 but introduces a branch warning.
    if (pic_code_skip_cond_optimize(pf)) {
        pic_branchbits_pc_set(pf, PIC_BRANCHBITS_PC_SET_FLAG_NONE);
    }
    */
  } else {
    pic_branchbits_pc_set(pf, PIC_BRANCHBITS_PC_SET_FLAG_NONE);
  }  
  /* nb: no 16bit branch optimizations yet */
  /* Final dead-code shrink and BSR recompute. pic_opt_verify16 compares
   * pic_code_bsr_get with variable file addresses; pic_opt_verify14 reads
   * pic_code_databits_get()->before on the final list. pic_code_databits_optimize
   * (run again below) can remove DATALO/DATAHI and must be followed by another
   * pic_code_bsr_optimize so BSR matches the same list as verify. */
  pic_code_free_unused(pf);
  pic_code_bsr_optimize(pf);
}

/*
 * PIC18 layout trial (D3 increment 2): install a candidate variable
 * layout, re-emit the program exactly like a generate pass would, run
 * the real BSR redundancy elimination, and count surviving MOVLB
 * instructions. The caller installs the winning layout afterwards and
 * pass 2 emits it for real; trials never decide by proxy models.
 */
static unsigned long pic_trial_layout_emit(pfile_t *pf, const cmd_t cmd,
    label_t lbl, int window, unsigned *movlb_ct, int full)
{
  pic_code_t code;
  cmd_t      cmd_ptr;
  pic_code_t c;
  unsigned   total_ct;
  boolean_t  classic_trials;

  classic_trials = pic_classic_layout_trials_enabled(pf);

  pic_var_trial_install(pf, window);
  if (pic_var_refusal_get(0, 0, 0)) {
    /* this candidate cannot place a bank-spanning linear array --
     * it loses the trial without poisoning errct (a non-optional
     * layout reports the refusal after the final install) */
    return (unsigned long) -1;
  }
  pic_state.bitarg_ct = 0;
  pic_instr_after_reset(pf);
  pic_code_list_reset(pf);
  pic_instr_emit_bsr_cache_reset();
  pic_last_values_reset();
  pfile_lblptr_set(pf, lbl);
  pic_code_preamble(pf);
  for (code = pic_code_list_head_get(pf); code;
      code = pic_code_next_get(code)) {
    pic_code_cmd_set(code, cmd);
  }
  for (cmd_ptr = cmd; cmd_ptr; cmd_ptr = cmd_link_get(cmd_ptr)) {
    if (cmd_is_reachable(cmd_ptr)) {
      pic_cmd_out(pf, &cmd_ptr);
    }
  }
  if (pfile_errct_get(pf)) {
    return (unsigned long) -1;
  }
  if (full) {
    /* close call: measure under the real optimization tail plus the
     * post-tail databits/BSR refresh (both can remove instructions) */
    pic_code_tail_optimize(pf);
    pic_code_databits_optimize(pf);
    pic_code_bsr_optimize(pf);
  }
  /* cheap stage: RAW emission counts. Both candidate layouts keep
   * their redundant MOVLBs, so the comparison stays fair, and the
   * expensive BSR worklist is not needed at this stage (it dominates
   * compile time on large programs). Exact verification for close
   * calls uses the full path above. */
  /* selection metric: total emitted instructions (PIC18 words), with
   * the surviving bank-select count as tie-break (MOVLB on 16-bit /
   * 14H, the RP0/RP1 preamble on classic 14-bit) */
  total_ct = 0;
  *movlb_ct = 0;
  for (c = pic_code_list_head_get(pf); c; c = pic_code_next_get(c)) {
    pic_opcode_t op;

    op = pic_code_op_get(c);
    if ((PIC_OPCODE_ORG == op) || (PIC_OPCODE_END == op)
        || (PIC_OPCODE_NONE == op) || (PIC_OPCODE_DB == op)) {
      continue;
    }
    total_ct++;
    if (classic_trials) {
      if ((PIC_OPCODE_DATALO_SET == op) || (PIC_OPCODE_DATALO_CLR == op)
          || (PIC_OPCODE_DATAHI_SET == op) || (PIC_OPCODE_DATAHI_CLR == op)) {
        (*movlb_ct)++;
      }
    } else if (PIC_OPCODE_MOVLB == op) {
      (*movlb_ct)++;
    }
  }
  return total_ct;
}

/*
 * U3 call-shape diagnostic (temporary, 2026-11-11).
 *
 * JALV2_U3_CALL_SHAPES=1 makes the pass-1 open-array record site print one
 * row per CALL parameter on stderr.  It is the generator for the
 * docs/fixes/u3_call_shape_matrix_*.md acceptance artifact: it
 * shows every shape (direct/indirect, array actual, element actual,
 * pointer (pass-on) formal, scalar formal, string-view mark) before the
 * pair registry becomes an IR attachment.
 */
static boolean_t pic_u3_call_shapes_enabled(void)
{
  return pic_env_on("JALV2_U3_CALL_SHAPES");
}

static const char *pic_u3_type_name(variable_def_type_t type)
{
  const char *name;

  name = "OTHER";
  switch (type) {
    case VARIABLE_DEF_TYPE_NONE:    name = "NONE";    break;
    case VARIABLE_DEF_TYPE_BOOLEAN: name = "BOOLEAN"; break;
    case VARIABLE_DEF_TYPE_INTEGER: name = "INTEGER"; break;
    case VARIABLE_DEF_TYPE_FLOAT:   name = "FLOAT";   break;
    case VARIABLE_DEF_TYPE_POINTER: name = "POINTER"; break;
    case VARIABLE_DEF_TYPE_ARRAY:   name = "ARRAY";   break;
    case VARIABLE_DEF_TYPE_FUNCTION:name = "FUNCTION";break;
    default: break;
  }
  return name;
}

static void pic_u3_call_shape_dump(cmd_t call_cmd, size_t call_ix, size_t ix,
    value_t actual, value_t formal, boolean_t direct, const char *action)
{
  pfile_source_t *src;
  const char *src_name;
  const char *callee;
  const char *actual_name;
  const char *formal_name;
  const char *actual_type;
  const char *formal_type;
  flag_t callee_flags;
  pfile_proc_t *tproc;

  src         = cmd_source_get(call_cmd);
  src_name    = src ? pfile_source_name_get(src) : "?";
  callee      = value_name_get(cmd_brproc_get(call_cmd));
  actual_name = actual ? value_name_get(actual) : 0;
  formal_name = formal ? value_name_get(formal) : 0;
  actual_type = actual ? pic_u3_type_name(value_type_get(actual)) : "-";
  formal_type = formal ? pic_u3_type_name(value_type_get(formal)) : "-";
  tproc       = value_proc_get(cmd_brproc_get(call_cmd));
  callee_flags = 0;
  if (tproc) {
    if (pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_REENTRANT)) {
      callee_flags |= 1;
    }
    if (pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_INDIRECT)) {
      callee_flags |= 2;
    }
    if (pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_TASK)) {
      callee_flags |= 4;
    }
    if (pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_FRAME)) {
      callee_flags |= 8;
    }
  }
  fprintf(stderr,
      "U3CALL|%s|%u|%u|%s|%u|%u|%u|%s|%s|%s|%u|%s|%s|%s\n",
      src_name ? src_name : "?",
      (unsigned) cmd_line_get(call_cmd),
      (unsigned) call_ix,
      callee ? callee : "?",
      (unsigned) (direct ? 1 : 0),
      (unsigned) callee_flags,
      (unsigned) ix,
      actual_type,
      actual_name ? actual_name : "-",
      (actual && (VALUE_NONE != value_baseofs_get(actual))) ? "1" : "0",
      (unsigned) (actual ? value_sz_get(actual) : 0),
      formal_type,
      formal_name ? formal_name : "-",
      action);
}

/* U3: attach an open-array pair to the CALL that forms it.  The list is the
 * call-site-owned replacement for the global pair registry; an allocation
 * failure is fatal before any body is emitted (ENG E2). */
static void pic_u3_pair_attach(pfile_t *pf, cmd_t call_cmd,
    variable_t actual, variable_t formal, flag_t flags)
{
  if (!cmd_brpair_add(call_cmd, actual, formal, flags)) {
    pfile_log_syserr(pf, ENOMEM);
  }
}

/*
 * NAME
 *   pic_cmd_generate
 *
 * DESCRIPTION
 *   populate the pic code list (pic_code_list_init / piccolst)
 *
 * PARAMETERS
 *   pf  :
 *   cmd : first command
 */
void pic_cmd_generate(pfile_t *pf, const cmd_t cmd)
{
  label_t       lbl_tmp;
  cmd_t         cmd_ptr;
  pic_code_t    code;
  pfile_proc_t *proc;
  value_t       chipdef;
  int           cmd_count;
  boolean_t     u3_fault_applied;

  /* the pointer-bind consumers walk the IR (the command list) instead of a
   * registry; record the head once per emission pass */
  pic_var_pointer_bind_ir_set(cmd);

  u3_fault_applied = BOOLEAN_FALSE;
  fflush(stdout);


  chipdef = pfile_value_find(pf, PFILE_LOG_NONE, "target_cpu");
  if (VALUE_NONE == chipdef) {
    pfile_log(pf, PFILE_LOG_WARN,
        "target cpu not defined, assuming 14 bit core");
    pic_target_cpu_set(pf, PIC_TARGET_CPU_14BIT);
  } else {
    pic_target_cpu_set(pf, value_const_get(chipdef));
    if ((PIC_TARGET_CPU_12BIT != pic_state.target_cpu)
        && (PIC_TARGET_CPU_14BIT != pic_state.target_cpu)
        && (PIC_TARGET_CPU_16BIT != pic_state.target_cpu)
        && (PIC_TARGET_CPU_14HBIT != pic_state.target_cpu)
        && (PIC_TARGET_CPU_MIPS32 != pic_state.target_cpu)
        && (PIC_TARGET_CPU_ESP32 != pic_state.target_cpu)) {
      pfile_log(pf, PFILE_LOG_ERR, "Unsupported core: %u", pic_state.target_cpu);
    }
    value_release(chipdef);
  }

  /* PIC32 (MIPS32) and ESP32 (Xtensa LX6) back-ends: the entire
   * generation is delegated via the back-end descriptor -- none of the
   * PIC-specific bank/page/instruction-set setup below applies. */
  {
    const pic_backend_t *be = pic_backend_get(pf);

    if (be) {
      be->cmd_generate(pf, cmd);
      return;
    }
  }
  /* E3: the classic recipe table's mask rule, once per process */
  pic_access_recipe_audit(pf);

  chipdef = pfile_value_find(pf, PFILE_LOG_NONE, "target_bank_size");
  if (VALUE_NONE == chipdef) {
    pfile_log(pf, PFILE_LOG_WARN,
        "target bank size not defined, assuming 0x80");
    pic_state.target_bank_size = 0x80;
  } else {
    pic_state.target_bank_size = value_const_get(chipdef);
    value_release(chipdef);
  }
 
  chipdef = pfile_value_find(pf, PFILE_LOG_NONE, "target_instruction_set");
  if (VALUE_NONE == chipdef) {
      pic_target_instruction_set_set(pf, PIC_TARGET_INSTR_SET_NONE);
  } else {
    pic_target_instruction_set_set(pf, value_const_get(chipdef));
    if ((PIC_TARGET_INSTR_SET_P16F1_V1 != pic_state.target_instr_set)
        && (PIC_TARGET_INSTR_SET_PIC18F_V6 != pic_state.target_instr_set)) {
        pfile_log(pf, PFILE_LOG_ERR, "Unsupported instruction set: %u", pic_state.target_instr_set);
    }
    value_release(chipdef);
  }

  chipdef = pfile_value_find(pf, PFILE_LOG_NONE, "target_page_size");
  if ((VALUE_NONE == chipdef) && (PIC_TARGET_CPU_16BIT != pic_state.target_cpu)) {
    pfile_log(pf, PFILE_LOG_WARN,
        "target page size not defined, assuming 0x0800");
    pic_state.target_page_size = 0x0800;
  } else {
    pic_state.target_page_size = value_const_get(chipdef);
    value_release(chipdef);
  }

  lbl_tmp = pfile_lblptr_get(pf);
  /* define the processor (this needs to be changed) */
  pic_instr_after_reset(pf);
  pic_code_list_init(pf);
  pic_instr_emit_bsr_cache_reset();
  pic_var_banked_access_reset();
  pic_var_pointer_target_reset();
  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    pfile_proc_frame_sz_calc(proc);
  }
  for (pic_state.code_gen_pass = 0;
       (pic_state.code_gen_pass < 3) && !pfile_errct_get(pf);
       pic_state.code_gen_pass++) {
    pic_access_generation_bump();
    pfile_log(pf, PFILE_LOG_INFO, PIC_MSG_GENERATING_CODE,
      1 + pic_state.code_gen_pass);

    /* U3: the CALL command is the pair channel between the passes; record
     * the program list once so placement-time propagation and the capture
     * pass can walk it.  Placement runs in pass 1; PIC18/14H re-place in
     * the pass-2 layout trials (after this head is set), but classic 12/14-bit
     * has no trials, so set the head in pass 1 there or the baked
     * single-layout chunk-map propagation never sees a pair. */
    if ((2 == pic_state.code_gen_pass)
        || ((1 == pic_state.code_gen_pass)
            && !pic_is_16bit(pf)
            && !pic_is_14bit_hybrid(pf))) {
      pic_var_openarray_ir_set(cmd);
    }

    /* PIC18 / 14H layout trials: measure both candidate layouts with
     * real emission and keep the smaller one (ties keep the baseline).
     * Runs once, before the final-pass emission; every candidate is a
     * genuine allocation by the real allocator. On by default;
     * JALV2_NO_LAYOUT_TRIALS opts out. */
    if ((2 == pic_state.code_gen_pass)
        && (pic_is_16bit(pf) || pic_is_14bit_hybrid(pf)
          || pic_classic_layout_trials_enabled(pf))
        && !pfile_errct_get(pf) && pic_var_trials_available(pf)
        && !pic_env_on("JALV2_NO_LAYOUT_TRIALS")) {
      unsigned long tot_plain;
      unsigned long tot_win;
      unsigned      ml_plain;
      unsigned      ml_win;
      int           win;
      boolean_t     classic_trials;
      unsigned long f_plain;
      unsigned long f_win;
      boolean_t     base_chunked;
      boolean_t     win_chunked;
      boolean_t     trial_skip;
      unsigned      page_size;

      classic_trials = pic_classic_layout_trials_enabled(pf);
      f_plain = 0;
      f_win   = 0;
      page_size = pic_target_page_size_get(pf);
      base_chunked = pic_var_any_chunked(pf);
      trial_skip = BOOLEAN_FALSE;
      win = 0;
      if (classic_trials) {
        /* Refuse a chunk-changing candidate BEFORE emitting any trial code:
         * a trial emission perturbs the branch optimizer, so a skip made
         * after emission would not reproduce the no-trial baseline.  This
         * pre-check only re-places (no emission), so the win=0 result stays
         * byte-identical to the no-trial baseline. */
        pic_var_trial_install(pf, 1);
        win_chunked = pic_var_any_chunked(pf);
        pic_var_trial_install(pf, 0);
        if (win_chunked != base_chunked) {
          trial_skip = BOOLEAN_TRUE;
        }
      } else {
        win_chunked = BOOLEAN_FALSE;
      }
      if (!trial_skip) {
        tot_plain = pic_trial_layout_emit(pf, cmd, lbl_tmp, 0,
            &ml_plain, 0);
        tot_win   = pic_trial_layout_emit(pf, cmd, lbl_tmp, 1,
            &ml_win, 0);
      } else {
        tot_plain = 0;
        tot_win   = 0;
        ml_plain  = 0;
        ml_win    = 0;
      }
      if (!trial_skip
          && (unsigned long) -1 != tot_win
          && ((tot_win < tot_plain)
            || ((tot_win == tot_plain) && (ml_win < ml_plain)))) {
        if (!classic_trials && (tot_plain > 3072UL)) {
          /* beyond the exact-verification band: the optimization tail
           * dominates compile time on const-table-heavy programs, so
           * four more tail runs would blow the compile-time budget;
           * adopt on the cheap metric with the same >=1% margin the
           * verified path uses */
          if (100U * tot_win < 99U * tot_plain) {
            win = 1;
          }
        } else if (!classic_trials
            && ((10U * (tot_plain - tot_win)) >= tot_plain)) {
          /* landslide (>=10% smaller): trust the cheap metric */
          win = 1;
        } else {
          /* close call (and every classic-core candidate): verify both
           * layouts under the real optimization tail; adopt only when
           * meaningfully smaller (>=1%); near-ties keep the baseline.
           * Classic 14-bit programs are small enough that the tail is
           * cheap, so they never trust the raw-emission shortcut. */
          unsigned      fml;

          f_plain = pic_trial_layout_emit(pf, cmd, lbl_tmp, 0,
              &fml, 1);
          f_win   = pic_trial_layout_emit(pf, cmd, lbl_tmp, 1,
              &fml, 1);
          if (((unsigned long) -1 != f_win)
              && ((unsigned long) -1 != f_plain)) {
            if (classic_trials
                && (0U != page_size)
                && ((f_plain % page_size) > (page_size - 128UL))) {
              /* the baseline sits just under a page boundary: a small layout
               * change can cross it and trigger the discontinuous branch
               * expansion, which the trial cannot see -- keep the baseline */
              win = 0;
            } else if (100U * f_win < 99U * f_plain) {
              win = 1;
            }
          }
        }
      }
      if (pic_env_on("JALV2_CLASSIC_TRIALS_DBG")) {
        fprintf(stderr,
            "classic-trials: raw plain=%lu win=%lu (ml %u/%u) "
            "full plain=%lu win=%lu chunked %d/%d -> win=%d\n",
            tot_plain, tot_win, ml_plain, ml_win, f_plain, f_win,
            base_chunked, win_chunked, win);
      }
      if (pfile_errct_get(pf)) {
        pic_var_trial_install(pf, 0);
      } else {
        pic_var_trial_install(pf, win);
      }
      pic_access_generation_bump();
      /* a refused placement in the layout that will actually be
       * emitted is a hard error (trials above only compared) */
      pic_var_refusal_report(pf);
      pic_var_trials_free();
    }
    if (2 == pic_state.code_gen_pass) {
      /* placement is FINAL here.  Scratch created while a trial layout was
       * being measured (the baked chunk ladder asks for `_pic_temp`) belongs
       * to the layout the trial threw away, so give it an address in the one
       * that is installed; then capture the per-formal runtime chunk maps and
       * place them, which must happen before the preamble -- it registers the
       * shared chunk-walk helpers and picks the reset-vector form from them */
      pic_var_late_replace_all(pf);
      pic_var_chunk_prepare_emit(pf);
      /* the capture pass put the state back on the CALL attachments; the
       * acceptance comparator re-derives them from the parameters */
      pic_var_pair_compare(pf, cmd);
      pic_access_generation_bump();
    }

    /* DEBUG: Track PIC code generation progress */
    if (pic_state.code_gen_pass >= 1) {
      /* per-site buffer names must be identical across emission passes:
       * reset the counter so pass N reuses the names pass N-1 created */
      pic_state.bitarg_ct = 0;
      pic_instr_after_reset(pf);
      pic_code_list_reset(pf);
      pic_instr_emit_bsr_cache_reset();
      pic_last_values_reset();
      pfile_lblptr_set(pf, lbl_tmp);
      pic_code_preamble(pf);
    }

    for (code = pic_code_list_head_get(pf);
         code;
         code = pic_code_next_get(code)) {
      pic_code_cmd_set(code, cmd);
    }
    /* RJ: Here we generate all PIC commands (if I am right). */
    cmd_count = 0;
    for (cmd_ptr = cmd; cmd_ptr; cmd_ptr = cmd_link_get(cmd_ptr)) {
      cmd_count++;
      if (cmd_count <= 5) {
      }
      if (cmd_is_reachable(cmd_ptr)) {
        pic_cmd_out(pf, &cmd_ptr);
      }
    }
    if (0 == pic_state.code_gen_pass) {
      /* we need to create the intrinsic functions here. that guarentees
       * any needed internal variables are also created */
      pic_code_preamble(pf);
      pic_variable_counters_set(pf);
      pic_var_use_stash_from_pass0(pf);
      pic_access_generation_bump();
      pic_reentrancy_guard_scan(pf);
    } else if (1 == pic_state.code_gen_pass) {
      pic_variable_counters_set(pf);
      pic_var_use_stash_merge_pass1(pf);
      pic_access_generation_bump();
      /* Open-array actuals: a DIRECT, non-reentrant call records an
       * (actual -> formal) pair so a holed placement of the actual can
       * propagate its chunk map onto the formal -- the callee's
       * subscripts then walk the actual's chunks. Indirect or
       * reentrant calls cannot be specialized (no resolvable formal /
       * per-invocation homes): those actuals keep the refusal
       * (pic_var_escapes_to_call -- the callee addresses the formal
       * linearly). */
      {
        cmd_t  mark_cmd;
        size_t u3_call_ix;

        u3_call_ix = 0;
        for (mark_cmd = cmd; mark_cmd; mark_cmd = cmd_link_get(mark_cmd)) {
          size_t             ii;
          const value_t     *params;
          size_t             ct;
          pfile_proc_t *tproc;
          boolean_t     direct;

          ct     = cmd_brproc_param_ct_get(mark_cmd);
          params = cmd_brproc_params_get(mark_cmd);
          tproc  = value_proc_get(cmd_brproc_get(mark_cmd));
          if (cmd_brproc_get(mark_cmd)) {
            u3_call_ix++;
          }
          /* a call whose formal cannot be pinned down (function pointer) or
           * whose callee is reentrant / reachable through a function pointer
           * cannot be specialized, and no per-formal layout may be assumed for
           * its open-array formals.  A TASK body can be suspended and re-entered
           * by the scheduler mid-walk (its parameters live in the shared task
           * block), and a FRAME procedure's parameters are not ordinary statics
           * either, so both keep the baked map. */
          direct = (tproc
              && !pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_REENTRANT)
              && !pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_INDIRECT)
              && !pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_TASK)
              && !pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_FRAME))
            ? BOOLEAN_TRUE : BOOLEAN_FALSE;
          if (!direct && tproc) {
            pic_openarray_formals_block(tproc);
          }
          for (ii = 0; ii < ct; ii++) {
            variable_t   avar;
            value_t      fval;
            const char  *u3_action;

            u3_action = "none";
            fval      = VALUE_NONE;
            avar = value_variable_get(params[ii]);
            if (!avar || (VARIABLE_NONE == avar)) {
              if (pic_u3_call_shapes_enabled()) {
                pic_u3_call_shape_dump(mark_cmd, u3_call_ix, ii, params[ii],
                    VALUE_NONE, direct, "no-variable");
              }
              continue;
            }
            if (VALUE_NONE != value_baseofs_get(params[ii])) {
              if (pic_u3_call_shapes_enabled()) {
                pic_u3_call_shape_dump(mark_cmd, u3_call_ix, ii, params[ii],
                    VALUE_NONE, direct, "element");
              }
              /* `arr[i]` handed to a scalar formal (e.g. `serial = svalue[i]`
               * through a device pointer): the CALL SITE resolves the element
               * through the array's own chunk map, so the callee never
               * addresses the array itself.  It is neither an open-array
               * hand-over (do not record a pair) nor an escape (do not make
               * the array's holed placement illegal) -- recording it as a
               * pair is what used to hide the escape, and marking it as an
               * escape is what broke Rob's 16F1825 heap program
               * (demo_sample/16f1825_string_heap_bank.jal). */
              continue;
            }
            if (direct) {
              fval = pfile_proc_param_get(tproc, ii);
              if (fval
                  && (VARIABLE_DEF_TYPE_ARRAY
                    == variable_def_type_get(
                        variable_def_get(avar)))) {
                u3_action = "array-pair";
                pic_u3_pair_attach(pf, mark_cmd, avar,
                    value_variable_get(fval), 0);
                /* a string payload-view actual (the heap array value with a
                 * staged base offset): the formal's map needs the base word */
                if (VARIABLE_NONE != pic_var_strview_site_get(params[ii])) {
                  u3_action = "array-pair-sv";
                  pic_u3_pair_attach(pf, mark_cmd, avar,
                      value_variable_get(fval),
                      CMD_BRANCH_PAIR_FLAG_STRVIEW);
                }
              } else if (fval
                  && (VARIABLE_DEF_TYPE_POINTER == value_type_get(fval))) {
                u3_action = "pointer-passon";
                /* PASS-ON (`inner(data)` inside a procedure that is itself
                 * walking `data`): all this call site knows is a pointer, so
                 * the layout can only come from the source formal's own map.
                 * Recorded as a pair; pic_var_chunk_prepare_emit copies the
                 * source's runtime map (or hands over its compile-time one)
                 * and blocks the formal only when neither exists. */
                pic_u3_pair_attach(pf, mark_cmd, avar,
                    value_variable_get(fval),
                    CMD_BRANCH_PAIR_FLAG_PASSON);
              } else {
                /* non-array actual reaching a non-array formal (a plain
                 * value): nothing to hand over */
                u3_action = fval ? "scalar-block" : "scalar-nofmal";
                if (fval) {
                  pic_var_openarray_formal_block(value_variable_get(fval));
                }
                pic_var_call_actual_bump(avar);
              }
            } else {
              u3_action = "indirect-bump";
              pic_var_call_actual_bump(avar);
            }
            if (pic_u3_call_shapes_enabled()) {
              pic_u3_call_shape_dump(mark_cmd, u3_call_ix, ii, params[ii], fval,
                  direct, u3_action);
            }
          }
          /* U3 test hook: prove the acceptance comparator is non-vacuous by
           * dropping or altering one attachment (JALV2_U3_PAIR_FAULT). */
          if (!u3_fault_applied && cmd_brpairs_ct_get(mark_cmd)) {
            const char *fault;

            fault = getenv("JALV2_U3_PAIR_FAULT");
            if (fault && *fault && (0 != strcmp(fault, "0"))) {
              if (0 == strcmp(fault, "drop")) {
                cmd_brpair_drop_last(mark_cmd);
              } else if (0 == strcmp(fault, "alter")) {
                cmd_branch_pair_t *fpairs;

                fpairs = cmd_brpairs_get(mark_cmd);
                fpairs[cmd_brpairs_ct_get(mark_cmd) - 1].flags ^=
                    CMD_BRANCH_PAIR_FLAG_PASSON;
              }
              u3_fault_applied = BOOLEAN_TRUE;
            }
          }
        }
      }
      /* escape analysis for pointer binds: a BARE use of a bound
       * pointer (no subscript offset -- itself stored, passed,
       * compared, or re-bound) makes its target's addressing linear */
      {
        cmd_t esc_cmd;

        for (esc_cmd = cmd; esc_cmd; esc_cmd = cmd_link_get(esc_cmd)) {
          value_t ops[3];
          size_t  oi;
          size_t  pii;
          size_t  pct;

          ops[0] = cmd_opdst_get(esc_cmd);
          ops[1] = cmd_opval1_get(esc_cmd);
          ops[2] = cmd_opval2_get(esc_cmd);
          for (oi = 0; oi < 3; oi++) {
            variable_t pv;

            pv = ops[oi] ? value_variable_get(ops[oi]) : VARIABLE_NONE;
            if (!pv || (VARIABLE_NONE == pv)) {
              continue;
            }
            if ((OPERATOR_POINTER_ASSIGN == cmd_optype_get(esc_cmd))
                && (0 == oi)) {
              /* G3: a pointer stored into a POINTER-ARRAY SLOT escapes (the
               * slot value can be loaded and subscripted later), so the fat
               * engine must give the target an id BEFORE the descriptor
               * tables are built.  S3: this includes the ARRAY-pointee slot
               * -- its stored value is the ordinary fat pointer (design D4),
               * so it needs the id just as early. */
              if ((VARIABLE_NONE != pv)
                  && pic_value_is_array_of_pointers(ops[oi])) {
                pic_var_pointer_bind_escape(pv);
              }
              continue; /* the bind's own destination */
            }
            if (VALUE_NONE != value_baseofs_get(ops[oi])) {
              continue; /* subscripted dereference */
            }
            if (!pic_var_pointer_bind_is_pvar(pv)) {
              continue; /* not a bound pointer */
            }
            pic_var_pointer_bind_escape(pv);
          }
          pct = cmd_brproc_param_ct_get(esc_cmd);
          for (pii = 0; pii < pct; pii++) {
            variable_t pv;

            pv = value_variable_get(
                cmd_brproc_params_get(esc_cmd)[pii]);
            if (pv && (VARIABLE_NONE != pv)) {
              pic_var_pointer_bind_escape(pv);
            }
          }
        }
      }
      pic_variable_alloc(pf);
    }
    
    /* DEBUG: Track completion of each pass */
  }
  /* After final PIC list: drop 12/14-bit lookup `addwf _pcl` stubs when `_lookup_*`
   * is never referenced (jalv2compiler #34).  Requires complete brdst usage counts. */
  pic_code_tail_optimize(pf);
  /* Refresh depth for pic_cmd_dump / verify reachability; see pic_stack note
   * in pic_code_generate: depth can be wrong before a fresh pass. */
  pic_stack_depth_get(pf);
  /*
   * PIC12/14: pic_code_branchbits_remove (above) and the final
   * pic_code_free_unused / pic_code_bsr_optimize can remove or reorder
   * instructions after pic_code_databits_optimize. pic_opt_verify14 reads
   * pic_code_databits_get()->before; stale annotations produced mass false
   * "data error" warnings. Recompute databits on the final list (PIC18 verify
   * uses BSR, not RP0/RP1 here; extra pass is cheap).
   */
  pic_code_databits_optimize(pf);
  /* pic_code_databits_post_analyze may remove DATALO/DATAHI (classic PIC14); that
   * changes the pic_code list after the last pic_code_bsr_optimize above.
   * Recompute BSR annotations on the final list so pic_opt_verify16 matches MOVLB
   * elision and the worklist (fixes false data error on 14H USB samples). */
  pic_code_bsr_optimize(pf);
  /*
   * finally, let's verify that the optimizations worked!
   */
  pic_opt_verify(pf);
  /* printf("PIC analyze max depth: %u\n", max_depth); */
  /* pic_cmd_dump(pf); */
  /* note: i'll also need to analyze starting at the interrupt vector (4) */
  {
    char *chip_name;

    chip_name = pic_chip_name_get(pf); 
    pic_variable_counters_set(pf);
    pic_asm_header_write(pf, chip_name);
    FREE(chip_name);
  }
  /* now that we've made it this far, let's set each pointer type */
  /*pic_variable_pointer_bits_set(pf);*/
}

boolean_t pic_opcode_is_conditional(pic_opcode_t op)
{
  return (PIC_OPCODE_INCFSZ == op)
    || (PIC_OPCODE_DECFSZ == op)
    || (PIC_OPCODE_BTFSC == op)
    || (PIC_OPCODE_BTFSS == op);
}

boolean_t pic_opcode_is_pseudo_op(pic_opcode_t op)
{
  return (PIC_OPCODE_ORG == op)
      || (PIC_OPCODE_END == op)
      || (PIC_OPCODE_NONE == op)
      || (PIC_OPCODE_BRANCHLO_NOP == op)
      || (PIC_OPCODE_BRANCHHI_NOP == op);
}

boolean_t pic_code_modifies_pcl(pfile_t *pf, pic_code_t code)
{
  pic_opcode_t op;
  boolean_t    rc;

  op = pic_code_op_get(code);
  rc = BOOLEAN_FALSE;
  switch (op) {
    case PIC_OPCODE_MOVWF:
    case PIC_OPCODE_ADDWF:
    case PIC_OPCODE_ANDWF:
    case PIC_OPCODE_XORWF:
    case PIC_OPCODE_IORWF:
    case PIC_OPCODE_SUBWF:
    case PIC_OPCODE_COMF:
    case PIC_OPCODE_DECF:
    case PIC_OPCODE_DECFSZ:
    case PIC_OPCODE_INCF:
    case PIC_OPCODE_INCFSZ:
    case PIC_OPCODE_RLF:
    case PIC_OPCODE_RRF:
    case PIC_OPCODE_SWAPF:
    case PIC_OPCODE_CLRF:
    case PIC_OPCODE_BCF:
    case PIC_OPCODE_BSF:
      /* if this is an operation on which the dest is _pcl,
       * treat it as a return */
      if ((PIC_OPCODE_MOVWF == op)
          || (PIC_OPDST_F == pic_code_dst_get(code))) {
        value_t    val;
        variable_t var;

        val = pic_code_value_get(code);
        var = pfile_variable_find(pf, PFILE_LOG_ERR, "_pcl", 0);
        if (var && VALUE_NONE != val) {
          variable_t vv;
          variable_t mv;
          variable_t mvar;

          vv = value_variable_get(val);
          if (vv) {
            mv = vv;
            while (variable_master_get(mv)) {
              mv = variable_master_get(mv);
            }
            mvar = var;
            while (variable_master_get(mvar)) {
              mvar = variable_master_get(mvar);
            }
            if (mv == mvar) {
              rc = BOOLEAN_TRUE;
            }
          }
        }
        variable_release(var);
      }
      break;

    default:
      break;
  }
  return rc;
}

/*
 * return TRUE if the code writes PCLATH (any direct write to the
 * _pclath register; branchbit pseudo-ops are handled by the caller)
 */
boolean_t pic_code_modifies_pclath(pfile_t *pf, pic_code_t code)
{
  pic_opcode_t op;
  boolean_t    rc;

  op = pic_code_op_get(code);
  rc = BOOLEAN_FALSE;
  switch (op) {
    case PIC_OPCODE_MOVWF:
    case PIC_OPCODE_ADDWF:
    case PIC_OPCODE_ANDWF:
    case PIC_OPCODE_XORWF:
    case PIC_OPCODE_IORWF:
    case PIC_OPCODE_SUBWF:
    case PIC_OPCODE_COMF:
    case PIC_OPCODE_DECF:
    case PIC_OPCODE_INCF:
    case PIC_OPCODE_RLF:
    case PIC_OPCODE_RRF:
    case PIC_OPCODE_SWAPF:
    case PIC_OPCODE_CLRF:
    case PIC_OPCODE_BCF:
    case PIC_OPCODE_BSF:
      if ((PIC_OPCODE_MOVWF == op)
          || (PIC_OPDST_F == pic_code_dst_get(code))) {
        value_t    val;
        variable_t var;

        val = pic_code_value_get(code);
        /* not every 14-bit-class device file declares PCLATH (16F5xx) */
        var = pfile_variable_find(pf, PFILE_LOG_NONE, "_pclath", 0);
        if (var && VALUE_NONE != val) {
          variable_t vv;
          variable_t mv;
          variable_t mvar;

          vv = value_variable_get(val);
          if (vv) {
            mv = vv;
            while (variable_master_get(mv)) {
              mv = variable_master_get(mv);
            }
            mvar = var;
            while (variable_master_get(mvar)) {
              mvar = variable_master_get(mvar);
            }
            if (mv == mvar) {
              rc = BOOLEAN_TRUE;
            }
          }
        }
        variable_release(var);
      }
      break;

    default:
      break;
  }
  return rc;
}



pic_target_cpu_t pic_target_cpu_get(pfile_t *pf)
{
  UNUSED(pf);

  return pic_state.target_cpu;
}

void pic_target_cpu_set(pfile_t *pf, pic_target_cpu_t target)
{
  UNUSED(pf);

  pic_state.target_cpu = target;
}

unsigned pic_target_bank_size_get(pfile_t *pf)
{
  UNUSED(pf);

  return pic_state.target_bank_size;
}

void pic_target_bank_size_set(pfile_t *pf, unsigned sz)
{
  UNUSED(pf);

  if (sz & (sz - 1)) {
    pfile_log(pf, PFILE_LOG_ERR, "Bank size must be a power of 2");
  }
  pic_state.target_bank_size = sz;
}


unsigned pic_target_page_size_get(pfile_t *pf)
{
  UNUSED(pf);

  return pic_state.target_page_size;
}

void pic_target_page_size_set(pfile_t *pf, unsigned sz)
{
  UNUSED(pf);

  if (sz & (sz - 1)) {
    pfile_log(pf, PFILE_LOG_ERR, "Page size must be a power of 2");
  }
  pic_state.target_page_size = sz;
}

pic_target_instr_set_t pic_target_instruction_set_get(pfile_t* pf)
{
    UNUSED(pf);

    return pic_state.target_instr_set;
}

void pic_target_instruction_set_set(pfile_t* pf, pic_target_instr_set_t instruction_set)
{
    UNUSED(pf);

    pic_state.target_instr_set = instruction_set;
}

boolean_t pic_is_12bit(pfile_t *pf)
{
  return (PIC_TARGET_CPU_12BIT == pic_target_cpu_get(pf));
}

/*
 * P3c: a 12-bit core has no FSR/IRP indirect addressing.  The limit first
 * bites in the flag emitter, which looks `_irp' up by name and used to bury
 * the user under "'_irp' not found" (twice for one dynamic store).  Refuse
 * the CAPABILITY here instead: one diagnostic per compile, naming the limit
 * and the way out.  Returns TRUE when the target cannot do it, so the
 * caller must not emit the instruction.
 */
boolean_t pic_refuse_no_indirect(pfile_t *pf)
{
  if (!pic_is_12bit(pf)) {
    return BOOLEAN_FALSE;
  }
  if (!pic_state.indirect_refused) {
    pic_state.indirect_refused = BOOLEAN_TRUE;
    pfile_log(pf, PFILE_LOG_ERR,
        "12-bit core: no indirect addressing (no FSR/IRP); a pointer or a "
        "runtime index needs a 14-bit part -- use a constant index here");
  }
  return BOOLEAN_TRUE;
}

boolean_t pic_is_14bit(pfile_t *pf)
{
  return (PIC_TARGET_CPU_14BIT == pic_target_cpu_get(pf));
}

boolean_t pic_is_14bit_hybrid(pfile_t *pf)
{
  return (PIC_TARGET_CPU_14HBIT == pic_target_cpu_get(pf));
}

/* Classic 14-bit layout trials: the PIC18/14H access-window mechanism
 * applied to the classic core's `pragma shared` common-RAM window.  On by
 * default; JALV2_NO_CLASSIC_LAYOUT_TRIALS opts out (PIC18/14H are gated by
 * JALV2_NO_LAYOUT_TRIALS instead). */
boolean_t pic_classic_layout_trials_enabled(pfile_t *pf)
{
  return pic_is_14bit(pf)
    && !pic_env_on("JALV2_NO_CLASSIC_LAYOUT_TRIALS");
}

boolean_t pic_is_16bit(pfile_t *pf)
{
  return (PIC_TARGET_CPU_16BIT == pic_target_cpu_get(pf));
}

/* back-end registry: target CPU -> descriptor. The composition root
 * (jal_main) registers each non-classic back end at startup; this
 * library holds no libpic32/libesp32 references -- which library serves
 * a core is a wiring decision, not a libpic12 one. A classic-only link
 * registers nothing and every lookup misses. */
#define PIC_BACKEND_REGISTRY_CT 4

static struct {
  pic_target_cpu_t     target;
  const pic_backend_t *be;
} pic_backend_registry[PIC_BACKEND_REGISTRY_CT];

void pic_backend_register(pic_target_cpu_t target, const pic_backend_t *be)
{
  size_t ii;
  size_t slot;

  assert(PIC_TARGET_CPU_NONE != target);
  slot = COUNT(pic_backend_registry);
  for (ii = 0; ii < COUNT(pic_backend_registry); ii++) {
    if (target == pic_backend_registry[ii].target) {
      pic_backend_registry[ii].be = be; /* re-register replaces */
      return;
    }
    if ((PIC_TARGET_CPU_NONE == pic_backend_registry[ii].target)
        && (slot == COUNT(pic_backend_registry))) {
      slot = ii;
    }
  }
  assert(slot < COUNT(pic_backend_registry)); /* registry full */
  pic_backend_registry[slot].target = target;
  pic_backend_registry[slot].be     = be;
}

static const pic_backend_t *pic_backend_find(pic_target_cpu_t target)
{
  size_t ii;

  for (ii = 0; ii < COUNT(pic_backend_registry); ii++) {
    if (target == pic_backend_registry[ii].target) {
      return pic_backend_registry[ii].be;
    }
  }
  return (const pic_backend_t *) 0;
}

void pic32_clock_solve_maybe(pfile_t *pf)
{
  /* pic_state.target_cpu is only latched at codegen (pic_code_generate); at
   * pragma-parse time read the target_cpu const the device file set */
  value_t v = pfile_value_find(pf, PFILE_LOG_NONE, "target_cpu");

  if (v) {
    const pic_backend_t *be
      = pic_backend_find((pic_target_cpu_t) value_const_get(v));

    if (be && be->clock_solve_maybe) {
      be->clock_solve_maybe(pf);
    }
    value_release(v);
  }
}

/* the single seam where non-classic cores delegate: map the selected
 * target to its back-end descriptor. NULL = the classic PIC12/14/14H/
 * 18/SX implementation in this library. */
/* Task bodies may declare variables only on back ends where every
 * auto local gets a UNIQUE static address (the 32-bit linear
 * allocators): a suspended task's locals then cannot collide with
 * another task's or main's.  Classic cores share one software frame
 * area across procs -- keep the var-in-task error there
 * (fix_task_local_var_guard / fix_task_locals_lift). */
boolean_t pic_task_locals_allowed(pfile_t *pf)
{
  const pic_backend_t *be;

  /* parse-time caller (jal_parse_var): target_cpu latches at codegen,
   * so read the device file's const the same way
   * pfile_bitbucket_packed_lo_reserve_get does */
  if (PIC_TARGET_CPU_NONE == pic_target_cpu_get(pf)) {
    value_t chipdef = pfile_value_find(pf, PFILE_LOG_NONE, "target_cpu");

    if (chipdef) {
      pic_target_cpu_set(pf, value_const_get(chipdef));
      value_release(chipdef);
    }
  }
  be = pic_backend_get(pf);
  return ((0 != be) && be->task_locals_allowed)
      ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}


/* the single seam where non-classic cores delegate: map the selected
 * target to its registered back-end descriptor. NULL = the classic
 * PIC12/14/14H/18/SX implementation in this library. */
const pic_backend_t *pic_backend_get(pfile_t *pf)
{
  return pic_backend_find(pic_target_cpu_get(pf));
}

/* cores the selected target has; the classic back end (no descriptor)
 * is single-core */
unsigned pic_core_ct_get(pfile_t *pf)
{
  const pic_backend_t *be;

  /* target_cpu may still be unread (programs without pointers never query
   * it during parsing): lazy-init so the back-end lookup is meaningful */
  if (PIC_TARGET_CPU_NONE == pic_target_cpu_get(pf)) {
    value_t chipdef = pfile_value_find(pf, PFILE_LOG_NONE, "target_cpu");

    if (chipdef) {
      pic_target_cpu_set(pf, value_const_get(chipdef));
      value_release(chipdef);
    }
  }
  be = pic_backend_get(pf);
  if ((0 != be) && (be->core_ct > 0)) {
    return be->core_ct;
  }
  return 1U;
}

unsigned pfile_bitbucket_packed_lo_reserve_get(pfile_t *pf)
{
  /* Runs from pfile_variable_fixup, i.e. possibly before cmd_generate has
   * read target_cpu (programs without pointers never query it during
   * parsing) -- lazy-init the same way pic_pointer_size_get does, so the
   * ESP32/PIC32 pool-bit-0 rule applies at packing time too. */
  if (PIC_TARGET_CPU_NONE == pic_target_cpu_get(pf)) {
    value_t chipdef = pfile_value_find(pf, PFILE_LOG_NONE, "target_cpu");

    if (chipdef) {
      pic_target_cpu_set(pf, value_const_get(chipdef));
      value_release(chipdef);
    }
  }
  /* Classic PIC12/14: keep file bit 0 of the first `_bitbucket` GPR unused by
   * user `var bit` packing so gpsim `expect bit_clear v__bitbucket 0` can
   * refer to that byte while the first user bit (e.g. `var bit flags[0]`) is
   * true. PIC18 / PIC14 enhanced / PIC32 use pool bit 0 (no gpsim bitbucket
   * reservation on MIPS). */
  if (pic_backend_get(pf) || pic_is_16bit(pf)
      || pic_is_14bit_hybrid(pf)) {
    return 0;
  }
  return 1;
}

boolean_t instruction_set_is_p16f1_v1(pfile_t* pf)
{
    return (PIC_TARGET_INSTR_SET_P16F1_V1 == pic_target_instruction_set_get(pf));
}

boolean_t instruction_set_is_pic18f_v6(pfile_t* pf)
{
    return (PIC_TARGET_INSTR_SET_PIC18F_V6 == pic_target_instruction_set_get(pf));
}

boolean_t pic_in_isr(pfile_t *pf)
{
  UNUSED(pf);

  return pic_state.in_isr_flag;
}

unsigned pic_code_gen_pass_get(pfile_t *pf)
{
  UNUSED(pf);

  return pic_state.code_gen_pass;
}

value_t pic_indirect_get(pfile_t *pf, pfile_log_t plog, size_t which)
{
  value_t val;

  val = VALUE_NONE;
  if (0 == which) {
    /* 0 is special -- it can be either "_ind" or "_ind0" */
    val = pfile_value_find(pf, PFILE_LOG_NONE, "_ind");
  }
  if (VALUE_NONE == val) {
    char name[16];

    sprintf(name, "_ind%u", (unsigned) which);
    val = pfile_value_find(pf, plog, name);
  }
  return val;
}

/* The fat-pointer engine is the only representation (the 2026-11-11 flip
 * made it the default; the 2026-11-24 retirement deleted the classic mode).
 * JALV2_FAT_POINTERS was the one-release rollback; it is retired.  A build
 * that still sets it is told once per compile: an ON value is ignored (one
 * JALV2-RETIRED notice), an OFF value is an ERROR (the classic images cannot
 * be produced), and an invalid value keeps the strict JALV2-SWITCH warning
 * (DX F1) and is then ignored.  Called from pic_init (once per compile) and
 * from the --features report (pf == 0, report only). */
void pic_fat_switch_check(pfile_t *pf)
{
  const char *v;

  v = getenv("JALV2_FAT_POINTERS");
  if (!v) {
    return;
  }
  while ((' ' == *v) || ('\t' == *v)) {
    v++;
  }
  if (0 == *v) {
    return;
  }
  /* the strict parser warns once for an invalid value and returns the
   * default; only a valid OFF value reaches the error below */
  if (!pic_env_on_default("JALV2_FAT_POINTERS", BOOLEAN_TRUE)) {
    if (pf) {
      pfile_log(pf, PFILE_LOG_ERR,
          "JALV2-RETIRED: JALV2_FAT_POINTERS no longer selects the classic "
          "pointer representation; the fat engine is always on and the "
          "classic images cannot be produced. Remove the switch (per "
          "program: `pragma target fat_pointers 2byte` selects the 14H "
          "2-byte form; "
          "docs/designs/one-access-model.md#feature-switches)");
    } else {
      fprintf(stderr,
          "JALV2-RETIRED: JALV2_FAT_POINTERS is retired; an off value is a "
          "compile error\n");
    }
  } else {
    fprintf(stderr,
        "JALV2-RETIRED: JALV2_FAT_POINTERS is retired and ignored; the fat "
        "engine is always on "
        "(docs/designs/one-access-model.md#feature-switches)\n");
  }
}

/* TEST-ONLY HOOK, not a user switch (documented; DX F20): JALV2_FAT_FORCE=1
 * forces every chunked bind fat so the dispatch can be witnessed
 * independently of the escape analysis.  It has 33 references across the
 * fat/access/alloc pins and the pointer-array witness; any removal is a
 * separate witness migration.  Parsed by the strict JALV2_* rule (default
 * off). */
boolean_t pic_fat_force_enabled(pfile_t *pf)
{
  (void) pf;
  return pic_env_on("JALV2_FAT_FORCE");
}

/* F4: does this program use the 14H 3-byte pointer form?  The env var is the
 * testing override; `pragma target fat_pointers 3byte` is the program's own
 * switch (value 2). */
boolean_t pic_fat_ptr3_wanted(pfile_t *pf)
{
  value_t v;

  /* F4 (measured 2026-11-09): the 3-byte form costs +1 byte of RAM per pointer
   * and, on a 14H witness, 3 words LESS code than the 2-byte form (the 2-byte
   * form pays an ANDLW mask on the offset's high byte).  It also removes the
   * 3-id cap and the impossible auto-decision, so it is the DEFAULT.  A
   * RAM-tight, pointer-dense program can still ask for 2-byte explicitly
   * (`pragma target fat_pointers 2byte`, value 3). */
  v = pfile_value_find(pf, PFILE_LOG_NONE, "target_fat_pointers");
  if (v) {
    int mode;

    mode = (int) value_const_get(v);
    value_release(v);
    /* 1 = on, 2 = 3byte, 3 = 2byte; `off` is rejected by the pragma parser */
    return (3 == mode) ? BOOLEAN_FALSE : BOOLEAN_TRUE;
  }
  {
    const char *env;

    env = getenv("JALV2_FAT_PTR3");
    if (env && *env) {
      /* an explicit override; an invalid value warns and keeps 3-byte */
      return pic_env_on_default("JALV2_FAT_PTR3", BOOLEAN_TRUE);
    }
  }
  /* no pragma, no override: 3-byte (the engine's only mode) */
  return BOOLEAN_TRUE;
}

pic_fat_target_t pic_fat_target_kind(pfile_t *pf)
{
  if (pic_is_16bit(pf)) {
    return PIC_FAT_TARGET_18;
  }
  if (pic_is_14bit_hybrid(pf)) {
    /* F4: the 3-byte form, when the size toggle selects it */
    if (pic_fat_ptr3_wanted(pf)) {
      return PIC_FAT_TARGET_14H3;
    }
    return PIC_FAT_TARGET_14H;
  }
  return PIC_FAT_TARGET_CLASSIC;
}


variable_sz_t pic_pointer_size_get(pfile_t *pf)
{
  if (PIC_TARGET_CPU_NONE == pic_target_cpu_get(pf)) {
    value_t          chipdef;

    chipdef = pfile_value_find(pf, PFILE_LOG_NONE, "target_cpu");
    if (VALUE_NONE == chipdef) {
      pfile_log(pf, PFILE_LOG_WARN,
          "target cpu not defined, assuming 14 bit core");
      pic_state.target_cpu = PIC_TARGET_CPU_14BIT;
    } else {
      pic_state.target_cpu = value_const_get(chipdef);
      if ((PIC_TARGET_CPU_12BIT != pic_state.target_cpu)
          && (PIC_TARGET_CPU_14BIT != pic_state.target_cpu)
          && (PIC_TARGET_CPU_14HBIT != pic_state.target_cpu)
          && (PIC_TARGET_CPU_16BIT != pic_state.target_cpu)
          && (PIC_TARGET_CPU_MIPS32 != pic_state.target_cpu)
          && (PIC_TARGET_CPU_ESP32 != pic_state.target_cpu)) {
        pfile_log(pf, PFILE_LOG_ERR, "Unsupported core: %u", pic_state.target_cpu);
      }
      value_release(chipdef);
    }
  }
  if (pic_is_14bit_hybrid(pf) && pic_fat_ptr3_wanted(pf)) {
    /* F4: the 3-byte 14H form (14H3), selected by the size toggle */
    return 3;
  }
  {
    const pic_backend_t *be = pic_backend_get(pf);

    if (be) {
      return be->pointer_size_get(pf);
    }
  }
  return (pic_is_16bit(pf)) ? 3 : 2;
}

void pic_init(pfile_t *pf)
{
  pic_fat_switch_check(pf);   /* the retired rollback: one diagnostic/compile */
}


void pic_flag_set(pfile_t *pf, unsigned flag)
{
  UNUSED(pf);
  pic_state.flag |= flag;
}

boolean_t pic_flag_test(pfile_t *pf, unsigned flag)
{
  UNUSED(pf);
  return (pic_state.flag & flag) == flag;
}

