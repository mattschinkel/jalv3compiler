/************************************************************
 **
 ** jal_main.c : JAL main file
 **
 ** Copyright (c) 2005-2005, Kyle A. York
 ** All rights reserved
 **
 ** Original Author: Kyle A. York
 ** Author: Matthew Schinkel, 2026
 ** Changes: fork extensions (heavy rework)
 **
 ************************************************************/
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <limits.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include "../libutils/mem.h"
#include "../libcore/pf_msg.h"
#include "../libcore/pf_expr.h"
#include "../libcore/pf_cmd.h"
#include "../libcore/pf_alias.h"
#include "../libpic12/pic_cmdo.h"
#include "../libpic12/pic.h"
#include "../libpic32/pic32.h"
#include "../libpic12/pic_stk.h"
#include "../libpic12/pic_var.h"
#include "../libpic12/pic_access.h"
#include "../libpic12/pic_inst.h"
#include "../libpic12/picbsrop.h"
#include "../libpic12/piccolst.h"
#include "../libpic12/pic_stvar.h"
#include "../libcore/cmd_optm.h"
#include "../libpic32/mips_reg.h"
#include "../libcore/indirect_alg.h"
#include "../libpic32/mips.h"
#include "../libpic32/mips_alloc.h"
#include "../libesp32/esp.h"
#include "jal_string.h"
#include "jal_error.h"
#include "../libesp32/esp32.h"
#include "../libcore/pfile.h"
#include "jal_blck.h"
#include "jal_expr.h"
#include "jal_file.h"
#include "jal_proc.h"
#include "jal_tokn.h"
#include "jal_build.h"


#if defined (MSDOS) && !defined (__WATCOMC__)
extern unsigned _stklen = 16384;
#endif

/* major * 1000 + minor.  Upstream tracked 2002/2003/2004 (2.2/2.3/
 * 2.4, 2007) then froze at 2004 through the whole 2.5 series.  This
 * fork bumps to 3.0 with its first release (jalv3 3.0a1): new 32-bit
 * targets + language surface (tasks, text casts, & chains). */
#define JAL_VERSION            3000
#define JAL_MSG_COMPDATE       "jal "JAL_VERSION_STR" (compiled %s)"
#define JAL_VERSION_CONST_NAME "jal_version"
#define JAL_BUILD_CONST_NAME   "jal_build"

/* ENG S1: the largest source line -explain-access accepts (the editor /
 * source model is 16-bit line numbered). */
#define JAL_EXPLAIN_LINE_MAX   65535UL


/* format: 
 *   picjal file 
 *     -hex name : set the name of the hex  file, default is file.hex
 *     -qemu-hex : PIC32: emit KSEG virtual hex addresses (QEMU form;
 *                  default is physical for direct ipecmd programming)
 *     -asm name : set the name of the assembly file, default is file.asm
 */     

typedef enum {
  opt_none,
  /* --- file operations --- */
  opt_file_asm,
  opt_file_cod,
  opt_file_hex,
  opt_file_include_path,
  opt_file_include,
  opt_file_lst,
  opt_file_log,
  opt_file_jal,
  opt_dump_plan,
  opt_explain_access,
  /* --- bootloader options --- */
  opt_boot_bloader,
  opt_boot_fuse,
  opt_boot_long_start,
  opt_boot_rickpic,
  opt_boot_loader18,
  opt_boot_bootloader,
  /* --- misc. options --- */
  opt_misc_clear_bss,
  opt_misc_dev_options,
  opt_misc_quiet,
  opt_misc_sim_hex,
  opt_misc_task,
  opt_misc_fastmath,
  /* --- warnings --- */
  opt_warn_all,
  opt_warn_backend,
  opt_warn_conversion,
  opt_warn_directives,
  opt_warn_misc,
  opt_warn_range,
  opt_warn_stack_overflow,
  opt_warn_truncate,
  /* --- optimizations --- */
  opt_opt_cexpr_reduction,
  opt_opt_const_detect,
  opt_opt_expr_reduction,
  opt_opt_load_reduce,
  opt_opt_temp_reduce,
  opt_opt_variable_reduce,
  opt_opt_variable_reuse,
  opt_opt_variable_frame,
  opt_opt_expr_simplify,
  /* --- compiler debugging --- */
  opt_debug_debug,
  opt_debug_pcode,
  opt_debug_codegen,
  opt_debug_emu,
  opt_debug_deadcode
} opt_t;

#define OPT_FLAG_NONE        0x0000 /* no flags                        */
#define OPT_FLAG_PARAM       0x0001 /* requires a parameter            */
#define OPT_FLAG_NO_PREFIX   0x0002 /* allow "no-" prefix              */
#define OPT_FLAG_WARN        0x0004 /* this starts '-W'                */
#define OPT_FLAG_PFLAG       0x0008 /* twiddle a pflag                 */
#define OPT_FLAG_INLINE      0x0010 /* accept -key=value, no "no-" form */
typedef struct {
  opt_t       opt;
  const char *key;
  const char *descr;
  unsigned    opt_flags;  /* OPT_FLAG_* (see above) */
  flag_t      pfile_flag; /* flag to twiddle        */
} opt_def_t;

static const opt_def_t opt_defs[] = {
  {opt_none, 0, "--- File Options ---", OPT_FLAG_NONE, PFILE_FLAG_NONE},
  {opt_file_asm, "asm",
      "set the name of the asm file (default is basename + '.asm')", 
      OPT_FLAG_PARAM | OPT_FLAG_NO_PREFIX, PFILE_FLAG_NONE},
  {opt_file_cod, "codfile",
      "set the name of the COD file (default is basename + '.cod')",
      OPT_FLAG_PARAM | OPT_FLAG_NO_PREFIX, PFILE_FLAG_NONE},
  {opt_file_hex, "hex",
      "set the name of the hex file (default is basename + '.hex')", 
      OPT_FLAG_PARAM | OPT_FLAG_NO_PREFIX, PFILE_FLAG_NONE},
  {opt_file_include, "include",
      "include {name} before parsing the file", 
      OPT_FLAG_PARAM, PFILE_FLAG_NONE},
  {opt_file_lst, "lst",
      "set the name of the lst file (default is no file created)",
      OPT_FLAG_PARAM | OPT_FLAG_NO_PREFIX, PFILE_FLAG_NONE},
  {opt_file_log, "log",
      "set the name of the log file (default is no file created)",
      OPT_FLAG_PARAM | OPT_FLAG_NO_PREFIX, PFILE_FLAG_NONE},
  {opt_file_include_path, "s",
      "set the include path, elements seperated with ';'", 
      OPT_FLAG_PARAM, PFILE_FLAG_NONE},

  {opt_none, 0, "--- Bootloader Options ---", OPT_FLAG_NONE, PFILE_FLAG_NONE},
  {opt_boot_bloader, "bloader",
      "using screamer/bloader PIC loader", 
      OPT_FLAG_PFLAG, PFILE_FLAG_BOOT_BLOADER},
  {opt_boot_fuse, "fuse",
      "do not put FUSES into the assembly or hex file",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_BOOT_FUSES},
  {opt_boot_long_start, "long-start",
      "force the first instruction to be a long jump",
      OPT_FLAG_PFLAG, PFILE_FLAG_BOOT_LONG_START},
  {opt_boot_rickpic, "rickpic",
      "using Rick Farmer's PIC loader", 
      OPT_FLAG_PFLAG, PFILE_FLAG_BOOT_RICK},
  {opt_boot_loader18, "loader18",
      "Use the 18 series bootloader preamble",
      OPT_FLAG_PFLAG | OPT_FLAG_PARAM, PFILE_FLAG_BOOT_LOADER18},
  {opt_boot_bootloader, "bootloader",
      "PIC32: app for an external bootloader at {addr} (overrides the loader pragma)",
      OPT_FLAG_PARAM, PFILE_FLAG_NONE},
  {opt_none, 0, "--- Misc. Options ---", OPT_FLAG_NONE, PFILE_FLAG_NONE},
  {opt_misc_clear_bss, "clear", 
      "clear data area on program entry",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_MISC_CLEAR_BSS},
  {opt_misc_dev_options, "dev_options",
      "developer sub-commands (= or next argv): syntax = parse+pcode, pointer bind check, no dump/codegen",
      OPT_FLAG_PARAM | OPT_FLAG_INLINE, PFILE_FLAG_NONE},
  {opt_misc_quiet, "quiet",
      "disable/enable compile status updates",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_MISC_QUIET},
  {opt_misc_sim_hex, "qemu-hex",
      "PIC32: emit KSEG virtual addresses in the hex file (QEMU loader "
      "form; default is physical for direct ipecmd programming)",
      OPT_FLAG_NO_PREFIX, PFILE_FLAG_NONE},
  {opt_misc_task, "task",
      "set the maximum # of concurrent tasks", 
      OPT_FLAG_PARAM, PFILE_FLAG_NONE},
  {opt_misc_fastmath, "fastmath",
      "use fast math",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_MISC_FASTMATH},

  {opt_none, 0, "--- Diagnostics ---", OPT_FLAG_NONE, PFILE_FLAG_NONE},
  {opt_dump_plan, "dump-plan",
      "write the access-plan dump to {file}",
      OPT_FLAG_PARAM | OPT_FLAG_NO_PREFIX, PFILE_FLAG_NONE},
  {opt_explain_access, "explain-access",
      "print the access decisions made for {file}:{line}",
      OPT_FLAG_PARAM | OPT_FLAG_NO_PREFIX, PFILE_FLAG_NONE},

  {opt_none, 0, "--- Warnings ---", OPT_FLAG_NONE, PFILE_FLAG_NONE},
  {opt_warn_all, "all",
      "enable/disable all warnings",
      OPT_FLAG_WARN | OPT_FLAG_PFLAG | OPT_FLAG_NO_PREFIX, 
      PFILE_FLAG_WARN_ALL},
  {opt_warn_backend, "codegen",
      "enable/disable code generation warnings",
      OPT_FLAG_WARN | OPT_FLAG_PFLAG | OPT_FLAG_NO_PREFIX,
      PFILE_FLAG_WARN_BACKEND},
  {opt_warn_conversion, "conversion",
      "enable/disable signed/unsigned conversion warning", 
      OPT_FLAG_WARN | OPT_FLAG_PFLAG | OPT_FLAG_NO_PREFIX, 
      PFILE_FLAG_WARN_CONVERSION},
  {opt_warn_directives, "directives",
      "enable/disable warning when a compiler directive is found", 
      OPT_FLAG_WARN | OPT_FLAG_PFLAG | OPT_FLAG_NO_PREFIX, 
      PFILE_FLAG_WARN_DIRECTIVES},
  {opt_warn_misc, "misc",
      "enable/disable uncategorized warnings",
      OPT_FLAG_WARN | OPT_FLAG_PFLAG | OPT_FLAG_NO_PREFIX, 
      PFILE_FLAG_WARN_MISC},
  {opt_warn_range, "range",
      "enable/disable value out of range warnings",
      OPT_FLAG_WARN | OPT_FLAG_PFLAG | OPT_FLAG_NO_PREFIX, 
      PFILE_FLAG_WARN_RANGE},
  {opt_warn_stack_overflow, "stack-overflow",
      "issue a warning on hardware stack overflow instead of an error",
      OPT_FLAG_WARN | OPT_FLAG_PFLAG | OPT_FLAG_NO_PREFIX, 
      PFILE_FLAG_WARN_STACK_OVERFLOW},
  {opt_warn_truncate, "truncate",
      "enable/disable possible truncation in assignment warning", 
      OPT_FLAG_WARN | OPT_FLAG_PFLAG | OPT_FLAG_NO_PREFIX, 
      PFILE_FLAG_WARN_TRUNCATE},

  {opt_none, 0, "--- Optimizations ---", OPT_FLAG_NONE, PFILE_FLAG_NONE},
  {opt_opt_cexpr_reduction, "cexpr-reduction",
      "enable/disable constant expression reduction", 
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_OPT_CEXPR_REDUCTION},
  {opt_opt_const_detect, "const-detect",
      "enable/disable constant detection",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_OPT_CONST_DETECT},
  {opt_opt_expr_reduction, "expr-reduction",
      "enable/disable expression reduction", 
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_OPT_EXPR_REDUCTION},
  {opt_opt_expr_simplify, "expr-simplify",
      "enable/disable expression simplification",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_OPT_EXPR_SIMPLIFY},
  {opt_opt_load_reduce, "load-reduce",
      "enable/disable redundant load removal",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_OPT_LOAD_REDUCE},
  {opt_opt_temp_reduce, "temp-reduce",
      "enable/disable temporary reduction",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_OPT_TEMP_REDUCE},
  {opt_opt_variable_frame, "variable-frame",
      "allocate variables into a full frame",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_OPT_VARIABLE_FRAME},
  {opt_opt_variable_reduce, "variable-reduce",
      "enable/disable unused or unassigned variables removal",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_OPT_VARIABLE_REDUCE},
  {opt_opt_variable_reuse, "variable-reuse",
      "enable/disable reusing variable space",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_OPT_VARIABLE_REUSE},

  {opt_none, 0, "--- Compiler Debugging ---", OPT_FLAG_NONE, PFILE_FLAG_NONE},
  {opt_debug_codegen, "codegen",
      "do not generate any assembly code", 
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_DEBUG_CODEGEN},
  {opt_debug_debug, "debug",
      "debug: -debug (general) | -debug=a,b | -debug a [b…] "
      "(stack|varalloc|unkbase|compiler|pcode|codegen|emu|deadcode|all); see --help",
      OPT_FLAG_NO_PREFIX, PFILE_FLAG_NONE},
  {opt_debug_pcode, "pcode",
      "show pcode in the asm file",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_DEBUG_PCODE},
  {opt_debug_emu, "emu",
      "run the emulator",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_DEBUG_EMULATOR},
  {opt_debug_deadcode, "deadcode",
      "enable dead code elimination",
      OPT_FLAG_NO_PREFIX | OPT_FLAG_PFLAG, PFILE_FLAG_DEBUG_DEADCODE}
};

/* Main pfile flags toggled by -debug=all / -no-debug=all (not codegen) */
#define JAL_DBG_OPT_ALL_FLAGS                                          \
  (PFILE_FLAG_DEBUG_COMPILER | PFILE_FLAG_DEBUG_PCODE                    \
    | PFILE_FLAG_DEBUG_EMULATOR | PFILE_FLAG_DEBUG_DEADCODE)
#define JAL_DBG_PSUB_CLEAR \
  (PFILE_DBGSUB_STACK | PFILE_DBGSUB_VALLOC | PFILE_DBGSUB_UNKBASE)

static boolean_t jal_debug_keyword_is(const char *s)
{
  return (0 == strcmp(s, "stack"))
      || (0 == strcmp(s, "varalloc"))
      || (0 == strcmp(s, "unkbase"))
      || (0 == strcmp(s, "compiler"))
      || (0 == strcmp(s, "pcode"))
      || (0 == strcmp(s, "codegen"))
      || (0 == strcmp(s, "emu"))
      || (0 == strcmp(s, "deadcode"))
      || (0 == strcmp(s, "all"));
}

static boolean_t jal_debug_apply_keyword(const char *kw, boolean_t is_no,
    flag_t *pflags, flag_t *psub)
{
  if (0 == strcmp(kw, "stack")) {
    if (is_no) {
      *psub &= ~PFILE_DBGSUB_STACK;
    } else {
      *psub |= PFILE_DBGSUB_STACK;
    }
    return BOOLEAN_TRUE;
  } else if (0 == strcmp(kw, "varalloc")) {
    if (is_no) {
      *psub &= ~PFILE_DBGSUB_VALLOC;
    } else {
      *psub |= PFILE_DBGSUB_VALLOC;
    }
    return BOOLEAN_TRUE;
  } else if (0 == strcmp(kw, "unkbase")) {
    if (is_no) {
      *psub &= ~PFILE_DBGSUB_UNKBASE;
    } else {
      *psub |= PFILE_DBGSUB_UNKBASE;
    }
    return BOOLEAN_TRUE;
  } else if (0 == strcmp(kw, "compiler")) {
    if (is_no) {
      *pflags &= ~PFILE_FLAG_DEBUG_COMPILER;
    } else {
      *pflags |= PFILE_FLAG_DEBUG_COMPILER;
    }
    return BOOLEAN_TRUE;
  } else if (0 == strcmp(kw, "pcode")) {
    if (is_no) {
      *pflags &= ~PFILE_FLAG_DEBUG_PCODE;
    } else {
      *pflags |= PFILE_FLAG_DEBUG_PCODE;
    }
    return BOOLEAN_TRUE;
  } else if (0 == strcmp(kw, "codegen")) {
    if (is_no) {
      *pflags &= ~PFILE_FLAG_DEBUG_CODEGEN;
    } else {
      *pflags |= PFILE_FLAG_DEBUG_CODEGEN;
    }
    return BOOLEAN_TRUE;
  } else if (0 == strcmp(kw, "emu")) {
    if (is_no) {
      *pflags &= ~PFILE_FLAG_DEBUG_EMULATOR;
    } else {
      *pflags |= PFILE_FLAG_DEBUG_EMULATOR;
    }
    return BOOLEAN_TRUE;
  } else if (0 == strcmp(kw, "deadcode")) {
    if (is_no) {
      *pflags &= ~PFILE_FLAG_DEBUG_DEADCODE;
    } else {
      *pflags |= PFILE_FLAG_DEBUG_DEADCODE;
    }
    return BOOLEAN_TRUE;
  } else if (0 == strcmp(kw, "all")) {
    if (is_no) {
      *pflags &= ~JAL_DBG_OPT_ALL_FLAGS;
      *psub &= ~JAL_DBG_PSUB_CLEAR;
    } else {
      *pflags |= JAL_DBG_OPT_ALL_FLAGS;
      *psub |= PFILE_DBGSUB_STACK;
    }
    return BOOLEAN_TRUE;
  }
  fprintf(stderr, "jal: unknown -debug keyword \"%s\"\n", kw);
  return BOOLEAN_FALSE;
}

static boolean_t jal_debug_parse_list(const char *list, boolean_t is_no,
    flag_t *pflags, flag_t *psub)
{
  const char *p;

  p = list;
  while (*p) {
    char   buf[48];
    size_t n;

    while (*p == ' ' || *p == '\t' || *p == ',') {
      p++;
    }
    if (!*p) {
      break;
    }
    n = 0;
    while (*p && *p != ',' && *p != ' ' && *p != '\t' && n < sizeof(buf) - 1) {
      buf[n++] = *p++;
    }
    buf[n] = 0;
    if (n) {
      if (!jal_debug_apply_keyword(buf, is_no, pflags, psub)) {
        return BOOLEAN_FALSE;
      }
    }
  }
  return BOOLEAN_TRUE;
}

/*
 * opt_token_raw is argv[] for this option, e.g. "-debug=stack" or "-no-debug".
 * *arg_io is the index of the next argv element (already past this option).
 */
static void jal_debug_process_option(const char *opt_token_raw,
    boolean_t is_no, int *arg_io, char **argv, int argc,
    flag_t *pflags, flag_t *psub, boolean_t *perr)
{
  const char *t;
  int         consumed_kw;

  t = opt_token_raw;
  if (t && (t[0] == '-')) {
    t++;
  }
  if (!t) {
    return;
  }
  if (0 == strncmp(t, "no-", 3)) {
    t += 3;
  }
  if (0 != memcmp(t, "debug", 5)) {
    return;
  }
  t += 5;
  if (is_no) {
    if ('=' == *t) {
      if (!jal_debug_parse_list(t + 1, BOOLEAN_TRUE, pflags, psub)) {
        *perr = BOOLEAN_TRUE;
      }
    } else {
      *pflags &= ~JAL_DBG_OPT_ALL_FLAGS;
      *psub &= ~JAL_DBG_PSUB_CLEAR;
    }
    return;
  }
  if ('=' == *t) {
    t++;
    if (!*t) {
      fprintf(stderr, "jal: empty -debug= list\n");
      *perr = BOOLEAN_TRUE;
      return;
    }
    if (!jal_debug_parse_list(t, BOOLEAN_FALSE, pflags, psub)) {
      *perr = BOOLEAN_TRUE;
    }
    return;
  }
  if (*t) {
    return;
  }
  consumed_kw = 0;
  while ((*arg_io < argc) && argv[*arg_io] && (argv[*arg_io][0] != '-')) {
    if (!jal_debug_keyword_is(argv[*arg_io])) {
      break;
    }
    if (!jal_debug_apply_keyword(argv[*arg_io], BOOLEAN_FALSE, pflags, psub)) {
      *perr = BOOLEAN_TRUE;
      return;
    }
    (*arg_io)++;
    consumed_kw++;
    if (0 == strcmp(argv[*arg_io - 1], "all")) {
      break;
    }
  }
  if (0 == consumed_kw) {
    *pflags |= PFILE_FLAG_DEBUG_COMPILER;
  }
}

static int file_open(FILE **dst, const char *name, const char *mode,
    const char *ext, size_t base_sz, char *namebuf)
{
  FILE *f;
  int   rc;

  if (!name && ext) {
    strcpy(namebuf + base_sz, ext);
    name = namebuf;
  }
  if (!name) {
    *dst = 0;
    rc   = 0;
  } else {
    f = fopen(name, mode);
    if (0 == f) {
      *dst = 0;
      fprintf(stderr, "Cannot open: %s (%s)\n", name, strerror(errno));
      rc = 1;
    } else {
      *dst = f;
      rc = 0;
    }
  }
  return rc;
}

static void file_remove(const char *name, const char *ext,
    size_t base_sz, char *namebuf)
{
  if (!name) {
    strcpy(namebuf + base_sz, ext);
    name = namebuf;
  }
  /* never remove a destination that is not a regular file: the error path
   * runs on -asm/-hex/-cod targets too, and remove("/dev/null") (probe
   * habit) unlinks the device node -- every later process spawn needing
   * it dies with ENOENT (found 2026-10-30: repeated /dev/null loss on
   * the bench host) */
  {
    struct stat st;

    if ((0 == stat(name, &st)) && !S_ISREG(st.st_mode)) {
      return;
    }
  }
  remove(name);
}

/* Atomic output (write <name>.part, rename over <name>) is only safe when
 * the destination is a regular file or does not exist yet: rename() over
 * e.g. /dev/null replaces the device node with the temp regular file.
 * Non-regular destinations fall back to a direct truncating write (for
 * /dev/null that is the correct discard behavior). */
static boolean_t file_replace_is_safe(const char *name)
{
  struct stat st;

  if (0 != stat(name, &st)) {
    return BOOLEAN_TRUE; /* absent: rename creates it */
  }
  return S_ISREG(st.st_mode) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* Intel HEX is written to temp_out first, then renamed to final_out on success. */
static int hex_atomic_paths_build(
    char *final_out, size_t final_sz,
    char *temp_out, size_t temp_sz,
    const char *hex_name, size_t base_sz, const char *namebuf)
{
  if (hex_name) {
    size_t nlen;

    nlen = strlen(hex_name);
    if (nlen + 6 >= final_sz || nlen + 6 >= temp_sz) {
      return -1;
    }
    memcpy(final_out, hex_name, nlen + 1);
    memcpy(temp_out, hex_name, nlen);
    memcpy(temp_out + nlen, ".part", (size_t) 6);
    return 0;
  }
  if (!namebuf) {
    return -1;
  }
  if (base_sz + 10U >= final_sz || base_sz + 15U >= temp_sz) {
    return -1;
  }
  memcpy(final_out, namebuf, base_sz);
  memcpy(final_out + base_sz, ".hex", (size_t) 5);
  memcpy(temp_out, namebuf, base_sz);
  memcpy(temp_out + base_sz, ".hex.part", (size_t) 10);
  return 0;
}

static void jal_include_process(pfile_t *pf)
{
  /* let's make sure the file hasn't already been included. This
   * needs to be done here, not in pfile, because languages like
   * C allow a file to be included multiple times */
  pfile_source_t *src;
  pfile_source_t *src_link;

  src = pfile_source_list_head_get(pf);
  for (src_link = pfile_source_link_get(src);
       src_link;
       src_link = pfile_source_link_get(src_link)) {
    if (!strcmp(pfile_source_name_get(src), 
          pfile_source_name_get(src_link))) {
      pfile_log(pf, PFILE_LOG_DEBUG, "blocking source: %s", 
          pfile_source_name_get(src));
      pf_token_set(pf, "");
      break;
    }
  }
  if (!src_link) {
    pfile_pos_t pos;
    
    pf_token_get(pf, PF_TOKEN_FIRST);
    pf_token_start_get(pf, &pos);
    pfile_statement_start_set(pf, &pos);
    jal_block_process(pf, JAL_BLOCK_PROCESS_FLAG_NO_BLOCK);
  }
}

/*
 * I'm not going to be nearly as restrictive as the real JAL,
 * the only real change is going to be the relationals always
 * return booleans!
 */ 
static variable_def_t jal_expr_result_def_get(pfile_t *pf, operator_t op,
    value_t val1, value_t val2)
{
  variable_def_t rdef;

  if (operator_is_relation(op)
      || (OPERATOR_NOTL == op)
      || (OPERATOR_LOGICAL == op)) {
    rdef = pfile_variable_def_find(pf, PFILE_LOG_ERR, "bit");
  } else if (VALUE_NONE == val1) {
    rdef = value_def_get(val2);
  } else if (VALUE_NONE == val2) {
    rdef = value_def_get(val1);
  } else if (value_is_single_bit(val1) 
      && value_is_single_bit(val2)
      && ((OPERATOR_ANDB == op)
        || (OPERATOR_ORB == op)
        || (OPERATOR_XORB == op)
        || (OPERATOR_ANDL == op)
        || (OPERATOR_ORL == op))) {
    /* this needs to be done in a bit */
    rdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_BOOLEAN,
        VARIABLE_DEF_FLAG_BIT, 1);
  } else if (value_dflag_test(val1, VARIABLE_DEF_FLAG_UNIVERSAL)
      ^ value_dflag_test(val2, VARIABLE_DEF_FLAG_UNIVERSAL)) {
    /* they're not both universal, so the result is the *non*
     * universal one */
    rdef = value_def_get(
        value_dflag_test(val1, VARIABLE_DEF_FLAG_UNIVERSAL)
          ? val2
          : val1);
  } else {
    rdef = pfile_variable_def_promotion_get_default(pf, op, val1, val2);
  }
  return rdef;
}


/* -dev_options syntax: after jal_file_process, pfile_pointer_slot_bind_check; no label_fixup/cmd_dump */
static boolean_t jal_dev_syntax_only = BOOLEAN_FALSE;

static pfile_vectors_t vectors = {
  /* front-end vectors */
  jal_file_open,
  jal_file_close,
  jal_token_get,
  jal_include_process,
  jal_expr_result_def_get,
  jal_string_expr_concat_emit,
  /* back-end vectors */
  pic_cmd_optimize,
  pic_cmd_generate,
  pic_cmd_dump,
  pic_code_cleanup,
  pic_code_emu,
  pic_pointer_size_get
};

static void jal_show_format(const char *prog, flag_t def)
{
  size_t ii;

  printf("Usage: %s {options} filename\n\n"
         "Default options marked with '*'\n\n",
         prog);

  for (ii = 0; ii < COUNT(opt_defs); ii++) {
    if (opt_defs[ii].key) {
      char buf[3];
      const char *def_disable;
      const char *def_enable;

      def_disable = "";
      def_enable  = "";
      buf[0] = '-';
      buf[1] = 0;
      if (opt_defs[ii].opt_flags & OPT_FLAG_WARN) {
        buf[1] = 'W';
        buf[2] = 0;
      }
      if (opt_defs[ii].opt_flags & OPT_FLAG_PFLAG) {
        if ((def & opt_defs[ii].pfile_flag) == opt_defs[ii].pfile_flag) {
          def_disable = " ";
          def_enable  = "*";
        } else {
          def_disable = "*";
          def_enable  = " ";
        }
      }
      printf("%s%s%s\n", def_enable, buf, opt_defs[ii].key);
      if (opt_defs[ii].opt_flags & OPT_FLAG_NO_PREFIX) {
        printf("%s%sno-%s\n", def_disable, buf, opt_defs[ii].key);
      }
    }
    printf("    %s\n\n", opt_defs[ii].descr);
  }
  printf(
      "-debug fine control (keywords may follow -debug or use -debug=a,b):\n"
      "    stack varalloc unkbase compiler pcode codegen emu deadcode all\n"
      "    Example: -debug=stack   or   -debug stack   (stack trace only)\n"
      "    -debug with no keywords enables general compiler debug (unchanged).\n"
      "    -no-debug clears debug flags except -codegen (codegen stays as set).\n\n");
  printf(
      "-dev_options developer modes (subcommand after '=' or as next argument):\n"
      "    syntax — jal_file_process (parse + initial p-code), then pointer slot bind\n"
      "             check; no label fixup, p-code dump pass, PIC codegen, or asm/hex.\n"
      "    Example: -dev_options=syntax   or   -dev_options syntax\n\n");
}

static boolean_t opt_def_key_comp(const char *arg,
    boolean_t is_no, boolean_t is_warn, const opt_def_t *def)
{
  /* nb: the 2nd line below is a bit obtuse, here's the explanation:
   *     !!(def->opt_flags & OPT_FLAG_WARN)
   *       results in 1 if OPT_FLAG_WARN is set, 0 if not
   *     is_warn ^  !!(def->opt_flags & OPT_FLAG_WARN)
   *       results in 0 if either both are 0 or both are 1
   *     !(...)
   *       results in 1 if either both are 0 or both are 1
   *     in short, if is_warn is 0 skip all definitions with
   *     OPT_FLAG_WARN set, and if is_warn is 1 skip all definitions
   *     with OPT_FLAG_WARN clear
   */
  return (def->key
    && (!(!!is_warn ^ !!(def->opt_flags & OPT_FLAG_WARN)))
    && (!is_no || def->opt_flags & OPT_FLAG_NO_PREFIX)
    && (0 == memcmp(arg, def->key, strlen(def->key))));
}

typedef struct cli_expanded_ {
  char  *data;
  size_t alloc;
  size_t used;
} cli_expanded_t;

/*
 * A4: return every compiler module to its just-loaded state, so the next
 * compile in this process starts clean. Modules whose state is PROCESS
 * level are deliberately absent: the back-end registry (wiring installed
 * by main), and the value/variable/cmd caches with their monotonic id
 * counters (arenas and identifiers that must survive a compile).
 *
 * Only reached with JAL_REPEAT > 1 today; it is the seam the
 * two-compiles-in-one-process test drives.
 */
/*
 * The HEX output is written to a temp file and renamed into place at the
 * end of a successful compile.  A fatal exit (out of memory: see
 * pfile_oom_report) would otherwise leave that temp file behind, so the
 * path is parked here and an atexit hook removes it.
 */
static char jal_hex_temp_path[2048];
static int  jal_hex_temp_live;

static void jal_hex_temp_cleanup(void)
{
  if (jal_hex_temp_live && ('\0' != jal_hex_temp_path[0])) {
    remove(jal_hex_temp_path);
  }
}

/* `pragma target enable_cores N`: N may not exceed the selected target's
 * core count (classic and PIC32 targets have one; ESP32 has two).  Runs
 * once after parsing, before codegen, when the device include has set the
 * target. */
static void jal_target_cores_validate(pfile_t *pf)
{
  value_t       pragma;
  unsigned long want;
  unsigned      have;

  pragma = pfile_value_find(pf, PFILE_LOG_NONE, "target_enable_cores");
  if (!pragma) {
    return;
  }
  want = (unsigned long) value_const_get(pragma);
  value_release(pragma);
  have = pic_core_ct_get(pf);
  if (want > (unsigned long) have) {
    pfile_log(pf, PFILE_LOG_ERR,
        "target has %u core%s; pragma target enable_cores %lu is not "
        "possible", have, (1U == have) ? "" : "s", want);
  }
}

static void jal_reset_between_compiles(void)
{
  jal_string_state_reset();
  jal_error_state_reset();
  jal_expr_state_reset();
  jal_block_state_reset();
  jal_proc_state_reset();
  pic_stk_reset();
  pic_var_reset();
  pic_state_reset();
  pic_chunk_walk_state_reset();
  mips_op_state_reset();
  mips_const_state_reset();
  mips_alloc_state_reset();
  esp_op_state_reset();
  mips_clock_reset();
  mips_var_state_reset();
  mips_opfn_state_reset();
  esp_var_state_reset();
  ialg_state_reset();
  pic_inst_state_reset();
  pic_bsr_state_reset();
  piccolst_state_reset();
  pic_stvar_state_reset();
  cmd_optm_state_reset();
  pfile_alias_state_reset();
  mips_reg_cache_reset();
  esp_float_reset();
  esp_const_pool_reset();
}

int main(int argc, char **argv)
{
  FILE       *f_asm;
  FILE       *f_hex;
  FILE       *f_log;
  FILE       *f_lst;
  const char *hex_name;
  const char *asm_name;
  const char *cod_name;
  const char *lst_name;
  const char *log_name;
  const char *jal_name;
  const char *dump_plan_name;
  const char *explain_name;
  const char *prog_name;
  flag_t      pfile_flags;
  flag_t      pfile_flags_def;
  unsigned    sim_hex = 0;
  flag_t      debug_sub;
  char       *namebuf; /* for creating default names */
  pfile_t    *pf;
  boolean_t   err;
  char       *inc_path;
  char       *pre_include;
  unsigned    task_ct;
  int         arg_no;
  ulong       loader_offset;
  ulong       bootaddr;
  ulong       files_disabled;
  int         files_ok;
  char        hexb_final[2048];
  char        hexb_temp[2048];
  boolean_t   hex_atomic_pending;
  boolean_t   hex_atomic_output;
  boolean_t   cli_info_only;
  unsigned    repeat_ct;   /* JAL_REPEAT: compile N times in one process */
  unsigned    repeat_ix;
  char      **multi_names; /* JAL_MULTI: compile a list of files in one process */
  size_t      multi_ct;
  size_t      multi_ix;

  err            = BOOLEAN_FALSE;
  inc_path       = 0;
  pre_include    = 0;
  task_ct        = 0;
  arg_no         = 0;
  loader_offset  = 0;
  bootaddr       = 0;
  files_disabled = 0;
  hex_atomic_pending = BOOLEAN_FALSE;
  {
    const char *rep_env = getenv("JAL_REPEAT");

    repeat_ct = rep_env ? (unsigned) atoi(rep_env) : 1U;
    if (0U == repeat_ct) {
      repeat_ct = 1U;
    }
  }
  multi_names = 0;
  multi_ct    = 1U;
  {
    const char *multi_env = getenv("JAL_MULTI");

    if (multi_env && *multi_env) {
      FILE *fm;
      char  line[4096];
      size_t cap;

      fm = fopen(multi_env, "r");
      if (!fm) {
        fprintf(stderr, "cannot open JAL_MULTI list %s\n", multi_env);
        return EXIT_FAILURE;
      }
      cap = 64U;
      multi_names = malloc(cap * sizeof(*multi_names));
      multi_ct    = 0U;
      while (fgets(line, (int) sizeof(line), fm)) {
        size_t len = strlen(line);

        while (len && ('\n' == line[len-1] || '\r' == line[len-1])) {
          line[--len] = '\0';
        }
        if (!len) {
          continue;
        }
        if (multi_ct == cap) {
          cap *= 2U;
          multi_names = realloc(multi_names, cap * sizeof(*multi_names));
        }
        assert(multi_names);
        multi_names[multi_ct] = malloc(len + 1U);
        assert(multi_names[multi_ct]);
        strcpy(multi_names[multi_ct], line);
        multi_ct++;
      }
      fclose(fm);
      assert(multi_names);
      if (0U == multi_ct) {
        multi_names[0] = (char *) 0;
        multi_ct = 1U;      /* nothing listed: fall back to argv's file */
        free(multi_names);
        multi_names = 0;
      }
    }
  }
  hex_atomic_output = BOOLEAN_FALSE;
  cli_info_only     = BOOLEAN_FALSE;

  /* wire the non-classic back ends into libpic12's registry -- the
   * single place that knows which library serves a core */
  pic_backend_register(PIC_TARGET_CPU_MIPS32, pic32_backend_get());
  pic_backend_register(PIC_TARGET_CPU_ESP32, esp32_backend_get());
  /* wire the classic opcode semantics for inline-asm commands (the
   * shared IR stores them opaquely) */
  cmd_asm_semantics_set(&pic_asm_semantics);

#ifdef MSDOS
  cos(1.0); /* silly, but it links in the math bits */
#endif

  setvbuf(stdout, 0, _IONBF, 0);
  if (argc) {
    prog_name = argv[arg_no];
    arg_no++;
  } else {
    prog_name = "jalv2";
  }
  f_asm    = 0;
  f_hex    = 0;
  f_lst    = 0;
  f_log    = 0;

  hex_name = 0;
  asm_name = 0;
  jal_name = 0;
  cod_name = 0;
  lst_name = 0;
  log_name = 0;
  dump_plan_name = 0;
  explain_name = 0;
  namebuf  = 0;
  pfile_flags_def = 
    PFILE_FLAG_WARN_ALL
    | PFILE_FLAG_OPT_EXPR_REDUCTION
    | PFILE_FLAG_OPT_CEXPR_REDUCTION
    | PFILE_FLAG_OPT_VARIABLE_REDUCE  /* RE-ENABLED: Test optimized memory usage */
    | PFILE_FLAG_OPT_VARIABLE_REUSE
    | PFILE_FLAG_BOOT_FUSES
    | PFILE_FLAG_DEBUG_CODEGEN  /* ENABLED: Generate actual PIC machine code by default */
    /* ENABLED: aggressive DCE (dead stores to never-read variables,
     * unreachable code, empty blocks).  Upstream left it opt-in, but
     * the jalv25r9 reference compiler ships it ON -- written-never-read
     * storage vars (e.g. sd_card.jal's sd_sector_select) must be
     * eliminated or the fat32 sample grows by ~186 B. */
    | PFILE_FLAG_DEBUG_DEADCODE;
  pfile_flags_def &= ~PFILE_FLAG_WARN_DIRECTIVES;
  pfile_flags = pfile_flags_def;
  debug_sub     = 0;

  printf(JAL_MSG_COMPDATE"\n", __DATE__);

  if (arg_no == argc) {
    err = BOOLEAN_TRUE;
  } else {
    /* Do not stop on err: a bad -debug= token must not skip the .jal path. */
    while (arg_no < argc) {
      size_t           ii;
      const opt_def_t *def;
      const char      *arg;
      boolean_t        is_no;
      boolean_t        is_warn;
      opt_t            opt;

      arg     = argv[arg_no];
      is_no   = BOOLEAN_FALSE;
      is_warn = BOOLEAN_FALSE;
      opt     = opt_none;
      def     = 0;

      ii = 0;
      if ((0 == strcmp(arg, "--help"))
          || (0 == strcmp(arg, "/help"))
          || (0 == strcmp(arg, "/h"))
          || (0 == strcmp(arg, "/?"))) {
        jal_show_format(argv[0], pfile_flags_def);
        cli_info_only = BOOLEAN_TRUE;
        arg_no = argc;
      } else if (0 == strcmp(arg, "--version")) {
        cli_info_only = BOOLEAN_TRUE;
        arg_no = argc;
      } else if ((0 == strcmp(arg, "--features"))
          || (0 == strcmp(arg, "-v"))
          || (0 == strcmp(arg, "/features"))) {
        /* DX F1: the effective JALV2_* feature modes (and any invalid-value
         * warnings) before compiling anything */
        pic_features_report();
        cli_info_only = BOOLEAN_TRUE;
        arg_no = argc;
      } else if (arg[0] == '-') {
        /* this is an option */
        arg++;
        if (arg[0] == 'W') {
          /* this is a warning option */
          is_warn = BOOLEAN_TRUE;
          arg++;
        }
        if (memcmp(arg, "no-", 3) == 0) {
          /* a no prefix */
          is_no = BOOLEAN_TRUE;
          arg += 3;
        }
        /* Allow GNU-style long options: --opt -> -opt was stripped once above */
        while (arg[0] == '-') {
          arg++;
        }
        for (ii = 0; ii < COUNT(opt_defs); ii++) {
          if (opt_def_key_comp(arg, is_no, is_warn, opt_defs + ii)) {
            if (!def) {
              def = opt_defs + ii;
            } else {
              fprintf(stderr, "ambiguous argument: %s\n", argv[arg_no]);
              err = BOOLEAN_TRUE;
            }
          }
        }
        if (!def) {
          fprintf(stderr, "unknown option: %s\n", argv[arg_no]);
          err = BOOLEAN_TRUE;
        } else {
          opt = def->opt;
        }
        arg_no++;
      } else {
        opt = opt_file_jal;
      }

      if ((arg_no == argc) 
          && def
          && (def->opt_flags & OPT_FLAG_PARAM)
          && !is_no
          /* -opt=value carries its parameter on the option itself (K5) */
          && (!(def->opt_flags & (OPT_FLAG_NO_PREFIX | OPT_FLAG_INLINE))
            || (0 == strchr(argv[arg_no - 1], '=')))) {
        fprintf(stderr, "Required parameter to %s is missing!\n",
            def->key);
        err = BOOLEAN_TRUE;
      } else {
        const char **need;
        char       **need_append;

        need = 0;
        need_append = 0;
        switch (opt) {
          case opt_file_asm:          need        = &asm_name;    break;
          case opt_file_cod:          need        = &cod_name;    break;
          case opt_file_hex:          need        = &hex_name;    break;
          case opt_file_include:      need_append = &pre_include; break;
          case opt_file_include_path: need_append = &inc_path;    break;
          case opt_file_jal:          need        = &jal_name;    break;
          case opt_file_lst:          need        = &lst_name;    break;
          case opt_file_log:          need        = &log_name;    break;
          case opt_dump_plan:         need        = &dump_plan_name; break;
          case opt_explain_access:    need        = &explain_name; break;
          case opt_boot_rickpic:
             if (!is_no) {
               pfile_flags &= ~PFILE_FLAG_BOOT_FUSES;
             }
             break;
          case opt_misc_sim_hex:
            sim_hex = is_no ? 0u : 1u;
            break;
          case opt_boot_bloader:
          case opt_boot_fuse:
          case opt_boot_long_start:
          case opt_misc_clear_bss:
          case opt_misc_quiet:
          case opt_misc_fastmath:
          case opt_warn_conversion:
          case opt_warn_truncate:
          case opt_warn_all:
          case opt_warn_backend:
          case opt_warn_directives:
          case opt_warn_misc:
          case opt_warn_range:
          case opt_warn_stack_overflow:
          case opt_opt_expr_reduction:
          case opt_opt_cexpr_reduction:
          case opt_opt_temp_reduce:
          case opt_opt_const_detect:
          case opt_opt_variable_frame:
          case opt_opt_variable_reduce:
          case opt_opt_variable_reuse:
          case opt_opt_load_reduce:
          case opt_debug_debug:
            jal_debug_process_option(argv[arg_no - 1], is_no, &arg_no, argv,
                argc, &pfile_flags, &debug_sub, &err);
            break;
          case opt_debug_pcode:
          case opt_debug_codegen: 
          case opt_debug_emu:
          case opt_debug_deadcode:
          case opt_opt_expr_simplify:
          case opt_none:
            break;
          case opt_misc_task:
            {
              char *eptr;

              task_ct = strtoul(argv[arg_no], &eptr, 10);
              arg_no++;
              if (*eptr) {
                fprintf(stderr, "number expected\n");
                err = BOOLEAN_TRUE;
              } else if (0 == task_ct) {
                fprintf(stderr, "task count must be > 0\n");
                err = BOOLEAN_TRUE;
              } 
            }
            break;
          case opt_misc_dev_options:
            {
              const char *full;
              const char *param;
              const char *eq;

              full = argv[arg_no - 1];
              if (full[0] == '-') {
                full++;
              }
              if (full[0] == '-') {
                full++;
              }
              eq = strchr(full, '=');
              if (eq) {
                param = eq + 1;
              } else if (arg_no < argc) {
                param = argv[arg_no];
                arg_no++;
              } else {
                fprintf(stderr,
                    "Required parameter to dev_options is missing "
                    "(try -dev_options=syntax or -dev_options syntax)\n");
                err = BOOLEAN_TRUE;
                break;
              }
              if (!param || !*param) {
                fprintf(stderr, "dev_options: empty subcommand\n");
                err = BOOLEAN_TRUE;
              } else if (0 == strcmp(param, "syntax")) {
                jal_dev_syntax_only = BOOLEAN_TRUE;
              } else {
                fprintf(stderr,
                    "unknown dev_options subcommand \"%s\" "
                    "(supported: syntax)\n",
                    param);
                err = BOOLEAN_TRUE;
              }
            }
            break;
          case opt_boot_loader18:
            {
              char *eptr;

              if (argv[arg_no] && ISDIGIT(*argv[arg_no])) {
                loader_offset = strtoul(argv[arg_no], &eptr, 10);
                if (*eptr
                  || ((ULONG_MAX == loader_offset) && (ERANGE == errno))) {
                  fprintf(stderr, "Invalid loader18 value\n");
                  err = BOOLEAN_TRUE;
                } else {
                  arg_no++;
                }
              } else {
                loader_offset = 0x0800;
              }
            }
            break;
          case opt_boot_bootloader:
            {
              char *eptr;

              if (argv[arg_no] && ISDIGIT(*argv[arg_no])) {
                bootaddr = strtoul(argv[arg_no], &eptr, 0);
                if (*eptr
                  || ((ULONG_MAX == bootaddr) && (ERANGE == errno))) {
                  fprintf(stderr, "Invalid bootloader address\n");
                  err = BOOLEAN_TRUE;
                } else {
                  arg_no++;
                }
              } else {
                fprintf(stderr,
                  "bootloader requires an address (e.g. -bootloader 0x9D000000)\n");
                err = BOOLEAN_TRUE;
              }
            }
            break;
        }
        if (need) {
          if (*need) {
            const char *opt_name;

            if (!def) {
              opt_name = "source file";
            } else {
              opt_name = def->key;
            }
            if (is_no) {
              *need = 0;
              files_disabled |= (1 << opt);
            } else {
              fprintf(stderr, 
                  "%s previously defined (as \"%s\")\n", opt_name, *need);
              err = BOOLEAN_TRUE;
            }
          } else {
            if (is_no) {
              files_disabled |= (1 << opt);
            } else if (def
                && (def->opt_flags & (OPT_FLAG_NO_PREFIX | OPT_FLAG_INLINE))
                && (0 != strchr(argv[arg_no - 1], '='))) {
              /* -opt=value: the value rides on the option itself */
              *need = strchr(argv[arg_no - 1], '=') + 1;
              arg_no--;
              files_disabled &= ~(1 << opt);
            } else {
              *need = argv[arg_no];
              files_disabled &= ~(1 << opt);
            }
          }
          /*
           * the `no-' version requires no extra parameters
           */
          if (!is_no) {
            arg_no++;
          }
        } else if (need_append) {
          char  *tmp;
          size_t str_len;
          size_t argv_len;

          argv_len = strlen(argv[arg_no]) + 1; /* add 1 for the seperator */
          str_len  = (*need_append) ? strlen(*need_append) : 0;

          tmp = REALLOC(*need_append, str_len + argv_len + 1);
          if (!tmp) {
            fprintf(stderr, "out of memory?\n");
          } else {
            *need_append = tmp;
            if (str_len) {
              tmp[str_len] = ';';
              str_len++;
            }
            memcpy(tmp + str_len, argv[arg_no], argv_len);
          }
          arg_no++;
        }
        if (def && (def->opt_flags & OPT_FLAG_PFLAG)
            && (opt != opt_debug_debug)) {
          if (is_no) {
            pfile_flags &= ~def->pfile_flag;
          } else {
            pfile_flags |= def->pfile_flag;
          }
        }
      }
    }
  }
  if (cli_info_only) {
    FREE(inc_path);
    FREE(pre_include);
    return EXIT_SUCCESS;
  }
  if (dump_plan_name) {
    /* ENG S1: an empty path used to fall back to plan.log in the current
     * directory; a requested dump must name its file. */
    if (0 == *dump_plan_name) {
      fprintf(stderr, "jal: -dump-plan needs a file name\n");
      err = BOOLEAN_TRUE;
    } else {
      pic_access_dump_set(dump_plan_name);
    }
  }
  if (explain_name) {
    /* K5: split at the LAST colon so Windows drive letters survive */
    const char *colon;

    colon = strrchr(explain_name, ':');
    if ((0 == colon) || (0 == colon[1])) {
      fprintf(stderr,
          "jal: -explain-access needs <file>:<line>, got '%s'\n",
          explain_name);
      err = BOOLEAN_TRUE;
    } else if ((size_t) (colon - explain_name) >= 512) {
      /* ENG S1: a name that had to be truncated could never match a
       * source line, so refuse it instead of reporting "no access" */
      fprintf(stderr,
          "jal: -explain-access: the file name is too long (max 511)\n");
      err = BOOLEAN_TRUE;
    } else {
      char          file[512];
      size_t        len;
      char         *end;
      unsigned long line;

      len = (size_t) (colon - explain_name);
      if (0 == len) {
        fprintf(stderr,
            "jal: -explain-access needs a file name before ':line'\n");
        err = BOOLEAN_TRUE;
      } else {
        memcpy(file, explain_name, len);
        file[len] = 0;
        /* ENG S1: the line must be a plain decimal in 1..65535.  The old
         * strtoul-only parse accepted 0, a non-numeric tail (line 0) and
         * an overflow (line 4294967295) and then reported "no access". */
        line = strtoul(colon + 1, &end, 10);
        if ((end == (colon + 1)) || (0 != *end)
            || (line < 1) || (line > JAL_EXPLAIN_LINE_MAX)) {
          fprintf(stderr,
              "jal: -explain-access line must be 1..%u, got '%s'\n",
              (unsigned) JAL_EXPLAIN_LINE_MAX, colon + 1);
          err = BOOLEAN_TRUE;
        } else {
          pic_access_explain_set(jal_name, file, (unsigned) line);
        }
      }
    }
  }
  if (!jal_name) {
    fprintf(stderr, "no source file, use %s --help for help\n",
        prog_name);
    err = BOOLEAN_TRUE;
  }
  if (err) {
    /*jal_show_format(argv[0], pfile_flags_def);*/
  } else {
    size_t sz;

    /* first, if jal_name includes a path, prepend it to inc_path */
    for (sz = strlen(jal_name);
         sz && (jal_name[sz-1] != '/') && (jal_name[sz-1] != '\\');
         sz--)
      ; /* empty body */
    if (sz > 1) {
      /* prepend jal_name[0..sz] to inc_path */
      sz--;
      if (!inc_path) {
        inc_path = MALLOC(sz + 1);
        if (!inc_path) {
          fprintf(stderr, "out of memory\n");
          err = 1;
        } else {
          memcpy(inc_path, jal_name, sz);
          inc_path[sz] = 0;
        }
      } else {
        size_t inc_sz;
        char  *tmp;

        inc_sz = 1 + strlen(inc_path);
        tmp = REALLOC(inc_path, inc_sz + sz + 1);
        if (!tmp) {
          fprintf(stderr, "out of memory\n");
          err = 1;
        } else {
          memmove(tmp + sz + 1, tmp, inc_sz);
          memcpy(tmp, jal_name, sz);
          tmp[sz] = ';';
          inc_path = tmp;
        }
      }
    }
    sz = 0;
    if (!hex_name || !asm_name || !cod_name) {
      /* need to create a name buffer */
      for (sz = strlen(jal_name);
           sz 
           && ('.' != jal_name[sz-1]) 
           && ('/' != jal_name[sz-1])
           && ('\\' != jal_name[sz-1]);
           sz--)
        ; /* null body */
      if (!sz || ('.' != jal_name[sz-1])) {
        sz = strlen(jal_name);
      } else {
        sz--;
      }
      namebuf = MALLOC(sz + 5);
      if (!namebuf) {
        fprintf(stderr, "out of memory\n");
        err = 1;
      } else {
        memcpy(namebuf, jal_name, sz);
      }
    }
    if (!err && !jal_dev_syntax_only
        && !(files_disabled & (1 << opt_file_hex))) {
      if (0 != hex_atomic_paths_build(hexb_final, sizeof hexb_final,
            hexb_temp, sizeof hexb_temp, hex_name, sz,
            namebuf)) {
        fprintf(stderr, "jal: hex output path too long\n");
        err = BOOLEAN_TRUE;
      } else if (!file_replace_is_safe(hexb_final)) {
        /* non-regular destination (e.g. /dev/null): write directly,
         * never rename over it */
        hex_atomic_pending = BOOLEAN_FALSE;
        hex_atomic_output = BOOLEAN_FALSE;
      } else {
        hex_atomic_pending = BOOLEAN_TRUE;
        hex_atomic_output = BOOLEAN_TRUE;
        /* park the temp path so a fatal exit can still remove it */
        strncpy(jal_hex_temp_path, hexb_temp, sizeof jal_hex_temp_path - 1);
        jal_hex_temp_path[sizeof jal_hex_temp_path - 1] = '\0';
        jal_hex_temp_live = 1;
        atexit(jal_hex_temp_cleanup);
      }
    }
    /* -dev_options syntax emits nothing, so it must not create or
     * truncate the output targets either: they used to be opened here,
     * before the mode was acted on, leaving an empty asm and an
     * EOF-only hex in place of a previous image.  A named -log is still
     * opened -- it carries the parse diagnostics. */
    files_ok = 0;
    if (!err) {
      if (jal_dev_syntax_only) {
        files_ok = (0 == file_open(&f_log, log_name, "wt", 0, sz, namebuf));
      } else {
        files_ok = (0 == file_open(&f_asm, asm_name, "wt", 
            (files_disabled & (1 << opt_file_asm)) ? 0 : ".asm", sz, namebuf)
          && (0 == file_open(&f_hex,
            hex_atomic_pending ? hexb_temp : hex_name,
            "wt",
            hex_atomic_pending
              ? 0
              : ((files_disabled & (1 << opt_file_hex)) ? 0 : ".hex"),
            sz, namebuf))
          && (0 == file_open(&f_lst, lst_name, "wt", 0,      sz, namebuf))
          && (0 == file_open(&f_log, log_name, "wt", 0,      sz, namebuf)));
      }
    }
    if (files_ok) {
      result_t rc;

      if (!cod_name && !(files_disabled & (1 << opt_file_cod))) {
        strcpy(namebuf + sz, ".cod");
        cod_name = namebuf;
      }
      if (!(pfile_flags & PFILE_FLAG_DEBUG_DEADCODE)) {
        /* turning off dead code elimination implies PCODE */
        pfile_flags |= PFILE_FLAG_DEBUG_PCODE;
      }
      for (multi_ix = 0U; multi_ix < multi_ct; multi_ix++) {
      if (multi_names && multi_names[multi_ix]) {
        jal_name = multi_names[multi_ix];
        fprintf(stderr, "=== FILE %s\n", jal_name);
        fflush(stderr);
      }
      for (repeat_ix = 0U; repeat_ix < repeat_ct; repeat_ix++) {
      boolean_t  rep_emit;

      /* JAL_MULTI never emits: the output names were derived from argv's
       * file, so writing them for a list would overwrite one path N times. */
      rep_emit = (boolean_t) ((repeat_ix + 1U == repeat_ct) && !multi_names);
          rc = pfile_open(&pf,
          rep_emit ? f_asm : (FILE *) 0, rep_emit ? f_asm : (FILE *) 0,
          rep_emit ? f_hex : (FILE *) 0, f_log,
          cod_name, pfile_flags, &vectors, 0, task_ct, "JAL "JAL_VERSION_STR);
      if (RESULT_OK == rc) {
        pfile_mips_sim_hex_set(pf, sim_hex);
        pfile_debug_sub_set(pf, debug_sub);
        if (log_name) {
          pfile_log(pf, PFILE_LOG_INFO, JAL_MSG_COMPDATE, __DATE__);
        }
        rc = pfile_source_set(pf, jal_name);
        if (RESULT_OK == rc) {
          value_t        builtin;
          variable_def_t def;

          pfile_loader_offset_set(pf, loader_offset);
          def = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
            VARIABLE_DEF_FLAG_CONST, 4);
          builtin = VALUE_NONE;
          pfile_value_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL,
            JAL_VERSION_CONST_NAME, def, &builtin);
          value_const_set(builtin, JAL_VERSION);
          value_release(builtin);

          pfile_value_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL,
            JAL_BUILD_CONST_NAME, def, &builtin);
          value_const_set(builtin, JAL_BUILD);
          value_release(builtin);

          pfile_include_path_set(pf, inc_path);
          jal_file_process(pf, pre_include);
          if (bootaddr) {
            jal_loader_external_force(pf, bootaddr);
          }
          jal_target_cores_validate(pf);
          jal_task_core_finalize(pf);
          if (!pfile_errct_get(pf) 
              /*|| pfile_flag_test(pf, PFILE_FLAG_DEBUG)*/) {
            pfile_stats_t stats;
            char         *name_buf;

            pfile_stats_get(pf, &stats);
            pfile_log(pf, PFILE_LOG_INFO, 
              "%lu tokens, %lu chars; %lu lines; %lu files",
              pfile_token_ct_get(pf), stats.chars, stats.lines, stats.files);
            if (jal_dev_syntax_only) {
              pfile_pointer_slot_bind_check(pf);
              if (pfile_errct_get(pf)) {
                fprintf(stderr,
                    "jal: -dev_options syntax — parse finished with errors "
                    "(%lu tokens, %lu lines, %lu files); "
                    "pointer slot bind check reported problems; "
                    "skipped label fixup, p-code dump opts, and codegen\n",
                    (unsigned long) pfile_token_ct_get(pf),
                    (unsigned long) stats.lines,
                    (unsigned long) stats.files);
              } else {
                fprintf(stderr,
                    "jal: -dev_options syntax — parse finished OK "
                    "(%lu tokens, %lu lines, %lu files); "
                    "pointer slot bind check passed; "
                    "skipped label fixup, p-code dump opts, and codegen\n",
                    (unsigned long) pfile_token_ct_get(pf),
                    (unsigned long) stats.lines,
                    (unsigned long) stats.files);
              }
            } else {
              pfile_label_fixup(pf);
              name_buf = MALLOC(sizeof(JAL_MSG_COMPDATE) + 1 + sizeof(__DATE__));
              if (name_buf) {
                sprintf(name_buf, JAL_MSG_COMPDATE"\n", __DATE__);
              }
              pfile_cmd_dump(pf, (name_buf) ? name_buf : prog_name, argc, argv);
              if (name_buf) {
                FREE(name_buf);
              }
            }
          }
        } else {
          pfile_log(pf, PFILE_LOG_ERR, PFILE_MSG_CANNOT_OPEN, jal_name);
        }
        /* the counts are nouns: "1 error, 0 warnings", not "1 errors" --
         * every harness accepts the plural (`errors?`) so the singular is
         * backward compatible, and the reader sees the real count shape */
        pfile_log(pf, PFILE_LOG_INFO, "%u error%s, %u warning%s",
            pfile_errct_get(pf),
            (1U == pfile_errct_get(pf)) ? "" : "s",
            pfile_warnct_get(pf),
            (1U == pfile_warnct_get(pf)) ? "" : "s");
        err = pfile_errct_get(pf);
        pfile_close(pf);
        if (explain_name) {
          int explain_rc;

          /* K5/E2: print the collected decisions for the requested line.
           * A compile that already failed keeps its failure; otherwise a
           * REFUSE row is the exit-1 case. */
          explain_rc = pic_access_explain_print();
          if (!err && (0 != explain_rc)) {
            err = BOOLEAN_TRUE;
          }
        }
      }
      jal_reset_between_compiles();
      }
      }
    }
    if (f_hex) {
      fclose(f_hex);
    }
    if (hex_atomic_pending) {
      if (!err) {
#if defined(_WIN32)
        remove(hexb_final);
#endif
        if (0 != rename(hexb_temp, hexb_final)) {
          fprintf(stderr, "jal: could not install hex output %s: %s\n",
              hexb_final, strerror(errno));
          err = BOOLEAN_TRUE;
          remove(hexb_temp);
        }
      } else {
        remove(hexb_temp);
      }
      hex_atomic_pending = BOOLEAN_FALSE;
      jal_hex_temp_live = 0;
    }
    if (f_asm) {
      fclose(f_asm);
    }
    if (err && !jal_dev_syntax_only) {
      if (!(pfile_flags & PFILE_FLAG_DEBUG_COMPILER) && !debug_sub) {
        file_remove(asm_name, ".asm", sz, namebuf);
      }
      if (!hex_atomic_output) {
        file_remove(hex_name, ".hex", sz, namebuf);
      }
      file_remove(cod_name, ".cod", sz, namebuf);
      file_remove(cod_name, ".lst", sz, namebuf);
      file_remove(cod_name, ".log", sz, namebuf);
    } 

    FREE(inc_path);
    FREE(pre_include);
    FREE(namebuf);
  }
  return (err) ? EXIT_FAILURE : EXIT_SUCCESS;
}

