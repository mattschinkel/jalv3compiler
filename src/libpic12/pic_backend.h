/************************************************************
 **
 ** pic_backend.h : non-classic back-end descriptor
 **
 ** The delegation seam through which libpic12 hands code
 ** generation to the other back-end libraries (libpic32,
 ** libesp32).  The descriptor type lives in this leaf header
 ** so those libraries can publish their descriptors without
 ** pulling in the rest of libpic12's interface; the registry
 ** that maps target CPUs to descriptors is declared in pic.h
 ** and wired by the composition root (jal_main).
 **
 ** Copyright (c) 2026, Matthew Schinkel
 ** All rights reserved
 **
 ************************************************************/
#ifndef _pic_backend_h__
#define _pic_backend_h__

#include "../libcore/pfile.h"
#include "../libcore/cmd_asm.h"

/* back-end descriptor: the per-target delegation seam. A NULL
 * descriptor selects the classic PIC12/14/14H/18/SX implementation in
 * libpic12; the other back ends register theirs at startup
 * (pic_backend_register, jal_main) -- libpic12 itself never references
 * them. pic_cmd_optimize is IR-level and shared by every target, so it
 * is not part of the descriptor. */
typedef struct pic_backend_s {
  void          (*cmd_generate)(pfile_t *pf, const cmd_t cmd);
  void          (*cmd_dump)(pfile_t *pf, const cmd_t cmd, boolean_t first);
  void          (*code_cleanup)(pfile_t *pf);
  void          (*code_emu)(pfile_t *pf);
  variable_sz_t (*pointer_size_get)(pfile_t *pf);
  /* optional: clock-tree solve hook (pragma target OSC/clock), routed
   * by pic32_clock_solve_maybe -- NULL means no clock solver */
  void          (*clock_solve_maybe)(pfile_t *pf);
  /* TRUE when every auto local gets a UNIQUE static address (the 32-bit
   * linear allocators) -- task bodies may then declare variables; a
   * frame-sharing back end (classic) keeps the var-in-task error */
  boolean_t      task_locals_allowed;
  /* cores the target has (1 = single-core; 2 = ESP32 PRO+APP).  The
   * classic back end has no descriptor and counts as 1. */
  unsigned       core_ct;
  /* inline-assembly vocabulary: resolve a register name to its number
   * (NULL: no raw asm on this target), and translate one parsed
   * statement into the resolved raw command at PARSE time so invalid
   * assembly is diagnosed even in code the optimizer later drops. */
  boolean_t    (*asm_reg_get)(const char *name, unsigned *reg);
  boolean_t    (*asm_parse)(pfile_t *pf, const char *mnemonic,
                     size_t arg_ct, const cmd_asm_arg_in_t *args,
                     cmd_asm_raw_t *raw);
} pic_backend_t;

#endif /* _pic_backend_h__ */
