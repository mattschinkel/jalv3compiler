/************************************************************
 **
 ** mips_var.c : PIC32 (MIPS32) linear variable allocator
 **
 ** MIPS has a flat 32-bit address space (no banking). Variables that
 ** need storage and do not already have an explicit `at` address are
 ** placed consecutively in RAM starting at MIPS_RAM_BASE (0x80000000),
 ** each naturally aligned to its own size.  Explicit `at` RAM placements
 ** reserve their bytes; the allocator skips those ranges instead of
 ** overlaying them.
 ** Copyright (c) 2026, Matthew Schinkel
 ** All rights reserved
 **
 ************************************************************/
#include "../libutils/mem.h"
#include "../libcore/pfile.h"
#include "../libcore/variable.h"
#include "../libcore/value.h"
#include "../libcore/vardef.h"
#include "../libcore/pf_proc.h"
#include "../libcore/pf_log.h"
#include "mips.h"

/* Compute the real RAM storage size of a variable def for the MIPS flat
 * model.  The built-in "pointer" type def is baked with a nominal size of 2
 * (PIC's FSR width) in jal_blck.c's basetypes table, which is wrong for MIPS
 * (32-bit pointers).  variable_def_sz_get() returns that nominal size, so
 * using it directly would under-allocate pointer storage.  This mirrors
 * libpic12's pic_variable_def_storage_need_get() but uses the
 * architecture-aware pfile_pointer_width_get() (4 for PIC32) and omits the
 * PIC16-only pointer-slot padding (irrelevant to MIPS's flat address space).
 * Recurses through arrays/structures/unions so pointer members are sized
 * correctly everywhere. */
variable_sz_t mips_def_storage_sz(pfile_t *pf, variable_def_t def)
{
  return pfile_flat_def_storage_sz(pf, def);
}

/* High-water RAM offset (from MIPS_RAM_BASE).  Kept after the alloc
 * pass so emit-time buffers (`_mips_bitarg_N`) can be placed without
 * overlapping the linear layout. */
static unsigned long mips_ram_next;

/* Explicit `at` RAM placements.  The allocator must never hand these
 * bytes to an ordinary variable: a pinned USB BDT or buffer is owned by
 * the source, not by the compiler.  Sorted, merged, half-open ranges in
 * offset-from-MIPS_RAM_BASE form. */
typedef struct mips_ram_pin_ {
  unsigned long lo;
  unsigned long hi;
} mips_ram_pin_t;

static mips_ram_pin_t *mips_ram_pins;
static size_t          mips_ram_pin_ct;
static size_t          mips_ram_pin_alloc;

static unsigned long mips_ram_align_up(unsigned long addr, unsigned long align)
{
  return (addr + align - 1UL) & ~(align - 1UL);
}

static void mips_ram_pin_add(unsigned long lo, unsigned long hi)
{
  mips_ram_pin_t *tmp;

  if (hi <= lo) {
    return;
  }
  if (mips_ram_pin_ct == mips_ram_pin_alloc) {
    size_t n;

    n = mips_ram_pin_alloc ? (2U * mips_ram_pin_alloc) : 16U;
    tmp = REALLOC(mips_ram_pins, n * sizeof(*tmp));
    if (!tmp) {
      return;
    }
    mips_ram_pins      = tmp;
    mips_ram_pin_alloc = n;
  }
  mips_ram_pins[mips_ram_pin_ct].lo = lo;
  mips_ram_pins[mips_ram_pin_ct].hi = hi;
  mips_ram_pin_ct++;
}

static void mips_ram_pin_sort_merge(void)
{
  size_t         ii;
  size_t         jj;
  mips_ram_pin_t key;

  for (ii = 1; ii < mips_ram_pin_ct; ii++) {
    key = mips_ram_pins[ii];
    jj  = ii;
    while (jj && (mips_ram_pins[jj - 1].lo > key.lo)) {
      mips_ram_pins[jj] = mips_ram_pins[jj - 1];
      jj--;
    }
    mips_ram_pins[jj] = key;
  }
  jj = 0;
  for (ii = 0; ii < mips_ram_pin_ct; ii++) {
    if (jj && (mips_ram_pins[ii].lo <= mips_ram_pins[jj - 1].hi)) {
      if (mips_ram_pins[ii].hi > mips_ram_pins[jj - 1].hi) {
        mips_ram_pins[jj - 1].hi = mips_ram_pins[ii].hi;
      }
    } else {
      mips_ram_pins[jj] = mips_ram_pins[ii];
      jj++;
    }
  }
  mips_ram_pin_ct = jj;
}

static boolean_t mips_ram_pin_hit(unsigned long lo, unsigned long hi,
    unsigned long *next)
{
  size_t ii;

  for (ii = 0; ii < mips_ram_pin_ct; ii++) {
    if ((lo < mips_ram_pins[ii].hi)
        && (mips_ram_pins[ii].lo < hi)) {
      if (next) {
        *next = mips_ram_pins[ii].hi;
      }
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* Allocate `sz` bytes at `align`, skipping every explicit pin.  With no
 * pins this is the original bump allocation, byte-for-byte. */
static unsigned long mips_ram_alloc_ofs(unsigned long sz, unsigned long align)
{
  unsigned long ofs;
  unsigned long next;

  ofs = mips_ram_align_up(mips_ram_next, align);
  while (mips_ram_pin_hit(ofs, ofs + sz, &next)) {
    ofs = mips_ram_align_up(next, align);
  }
  mips_ram_next = ofs + sz;
  return ofs;
}

/* A pinned address may be spelled as a RAM offset, KSEG0 or KSEG1.
 * All three name the same physical RAM byte. */
static boolean_t mips_ram_offset_of(pfile_t *pf, variable_base_t base,
    boolean_t allow_top, unsigned long *ofs)
{
  unsigned long top;
  unsigned long size;
  unsigned long b;

  top = mips_ram_top(pf);
  if (top <= MIPS_RAM_BASE) {
    return BOOLEAN_FALSE;
  }
  size = top - MIPS_RAM_BASE;
  b    = (unsigned long) base;
  if (b < 0x80000000UL) {
    *ofs = b;
  } else if (b < 0xA0000000UL) {
    *ofs = b - 0x80000000UL;
  } else if (b < 0xC0000000UL) {
    *ofs = b - 0xA0000000UL;
  } else {
    return BOOLEAN_FALSE;
  }
  if (allow_top) {
    return (*ofs <= size) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
  }
  return (*ofs < size) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

static boolean_t mips_ram_pin_offset(pfile_t *pf, variable_base_t base,
    unsigned long *ofs)
{
  return mips_ram_offset_of(pf, base, BOOLEAN_FALSE, ofs);
}

static void mips_ram_pin_collect(pfile_t *pf)
{
  pfile_proc_t *proc;
  unsigned long ram_size;
  unsigned long data_max;

  mips_ram_pin_ct = 0;
  if (mips_ram_top(pf) <= MIPS_RAM_BASE) {
    return;
  }
  ram_size = mips_ram_top(pf) - MIPS_RAM_BASE;
  data_max = mips_data_max(pf);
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
        variable_def_t def;
        variable_sz_t  sz;
        size_t         ii;

        /* Compiler synthetics (_btempN, procedure pseudo-variables) have
         * no source origin; their base 0 is a marker, not a pin. */
        if (variable_master_get(v)
            || (VARIABLE_DEF_TYPE_FUNCTION == variable_type_get(v))
            || !variable_origin_get(v)) {
          continue;
        }
        def = variable_def_get(v);
        if (!def) {
          continue;
        }
        sz = mips_def_storage_sz(pf, def);
        if (!sz && variable_def_flag_test(def, VARIABLE_DEF_FLAG_BIT)) {
          sz = 1;
        }
        if (!sz) {
          continue;
        }
        for (ii = 0; ii < VARIABLE_MIRROR_CT; ii++) {
          variable_base_t base;
          unsigned long   lo;
          unsigned long   hi;

          base = variable_base_get(v, ii);
          if (VARIABLE_BASE_UNKNOWN == base) {
            continue;
          }
          if (!mips_ram_pin_offset(pf, base, &lo)) {
            continue;
          }
          hi = lo + (unsigned long) sz;
          if (hi > ram_size) {
            hi = ram_size;
          }
          if (hi > data_max) {
            const char *nm = variable_name_get(v);

            pfile_log(pf, PFILE_LOG_ERR,
                "PIC32 explicit RAM placement %s at 0x%08lX (%lu bytes) "
                "overlaps the stack reserve (data limit 0x%08lX)",
                nm ? nm : "?", (unsigned long) (MIPS_RAM_BASE + lo),
                (unsigned long) sz,
                (unsigned long) (MIPS_RAM_BASE + data_max));
          }
          if (hi > lo) {
            mips_ram_pin_add(lo, hi);
          }
        }
      }
    }
  }
  {
    size_t ii;
    size_t ct;

    ct = pfile_data_remove_ct_get(pf);
    for (ii = 0; ii < ct; ii++) {
      ulong         lo;
      ulong         hi;
      unsigned long lo_ofs;
      unsigned long hi_ofs;
      unsigned long hi_end;

      if (!pfile_data_remove_get(pf, ii, &lo, &hi)) {
        continue;
      }
      if (!mips_ram_offset_of(pf, (variable_base_t) lo, BOOLEAN_TRUE,
            &lo_ofs)
          || !mips_ram_offset_of(pf, (variable_base_t) hi, BOOLEAN_TRUE,
            &hi_ofs)) {
        continue;
      }
      if ((lo_ofs >= ram_size) || (hi_ofs < lo_ofs)) {
        continue;
      }
      hi_end = (hi_ofs >= ram_size) ? ram_size : (hi_ofs + 1UL);
      if (hi_end > lo_ofs) {
        mips_ram_pin_add(lo_ofs, hi_end);
      }
    }
  }
  mips_ram_pin_sort_merge();
}

/* ---------- shared indirect-call protocol (libcore indirect_alg) -----
 * The inbox sizing, caller marshalling and callee PROC_ENTER/LEAVE
 * copies live once in indirect_alg.c; this table supplies the MIPS
 * byte movers.  The params of INDIRECT procs keep their LINEAR homes
 * (no re-basing): params living in the inbox would be clobbered by
 * any nested indirect call the proc makes (the ESP32 back end hit
 * exactly that defect). */

/* A4 teardown: the next compile allocates RAM from the bottom again. */
void mips_var_state_reset(void)
{
  mips_ram_next       = 0;
  mips_ram_pin_ct     = 0;
  mips_ram_pin_alloc  = 0;
  FREE(mips_ram_pins);
  mips_ram_pins       = 0;
}

static unsigned mips_ialg_def_bytes(pfile_t *pf, variable_def_t def)
{
  return (unsigned) mips_def_storage_sz(pf, def);
}

static void mips_ialg_scalar_copy(pfile_t *pf, value_t dst, value_t src)
{
  mips_load_value(pf, src, MIPS_REG_T1);
  mips_store_value(pf, dst, MIPS_REG_T1);
}

const ialg_ops_t mips_ialg_ops = {
  mips_ialg_def_bytes,
  mips_is_wide,
  mips_wide_assign,
  mips_ialg_scalar_copy
};

static void mips_var_overlay_indirect(pfile_t *pf)
{
  unsigned      need = ialg_max_signature(pf, &mips_ialg_ops);
  unsigned long ofs;

  ialg_inbox_set(0, 0);
  if (!need) {
    return;
  }
  ofs = mips_ram_alloc_ofs((unsigned long) need, 4UL);
  ialg_inbox_set(ofs, need);
}

void mips_var_place(pfile_t *pf, variable_t v, variable_sz_t sz)
{
  unsigned long align;
  unsigned long ofs;

  if (!v || !sz) {
    return;
  }
  /* Power-of-two only: (sz & ~(sz-1)) is not alignment when sz is 3. */
  if (sz >= 4) {
    align = 4;
  } else if (sz >= 2) {
    align = 2;
  } else {
    align = 1;
  }
  ofs = mips_ram_alloc_ofs((unsigned long) sz, align);
  variable_base_set(v, (variable_base_t) ofs, 0);
  if (pf && (mips_ram_next > mips_data_max(pf))) {
    pfile_log(pf, PFILE_LOG_ERR,
        "PIC32 data (%lu bytes) exceeds SRAM reserve (max %lu)",
        mips_ram_next, mips_data_max(pf));
  }
}

/* Give `v` a RAM offset if it still needs one.  POINTER formals for
 * `bit in bits[]` are created with FLAG_BIT copied from the pointee, so
 * pfile_block_variable_fixup packs them into _bitbucket as a few bits;
 * a MIPS pointer is a 4-byte aligned slot, so unhook the master and
 * place it.  `_name_count` on an open array is a proc-def member that
 * may have a variable with no block entry — still needs a base. */
void mips_var_ensure(pfile_t *pf, variable_t v)
{
  variable_def_t def;
  variable_t     master;
  variable_sz_t  sz;

  if (!v) {
    return;
  }
  def = variable_def_get(v);
  if (def && (VARIABLE_DEF_TYPE_POINTER == variable_def_type_get(def))) {
    if (variable_master_get(v)) {
      /* Was packed into _bitbucket because FLAG_BIT leaked onto the
       * pointer def from the pointee.  Own base is not a real slot. */
      variable_master_set(v, VARIABLE_NONE);
      variable_bit_offset_set(v, 0);
      mips_var_place(pf, v, pfile_pointer_width_get(pf));
      return;
    }
    if (VARIABLE_BASE_UNKNOWN == variable_base_get(v, 0)) {
      mips_var_place(pf, v, pfile_pointer_width_get(pf));
    }
    return;
  }
  master = variable_master_get(v);
  if (master) {
    /* `_btmp` / `_bitbucket` aliases: place the packed master, not the bit. */
    mips_var_ensure(pf, master);
    return;
  }
  if (VARIABLE_BASE_UNKNOWN != variable_base_get(v, 0)) {
    return;
  }
  /* A const that OWNS its bytes (has data) always lives in the flash
   * pool, even when the assign counter was bumped: a byref scalar view
   * (`at` alias) of a string/const literal bumps the literal through
   * its master, which is not a real write -- the bytes stay read-only. */
  if (mips_var_is_flash_const(v)) {
    mips_const_pool_add(v);
    return;
  }
  if (variable_is_pure_const(v)) {
    return;
  }
  sz = mips_def_storage_sz(pf, def);
  if (!sz && def && variable_def_flag_test(def, VARIABLE_DEF_FLAG_BIT)) {
    sz = 1;
  }
  if (sz) {
    mips_var_place(pf, v, sz);
  }
}

void mips_value_ensure(pfile_t *pf, value_t val)
{
  variable_t     v;
  variable_def_t def;
  variable_sz_t  sz;

  if (!val || value_is_const(val) || value_is_label(val)
      || value_is_value(val)) {
    return;
  }
  v = value_variable_get(val);
  if (v) {
    mips_var_ensure(pf, v);
    return;
  }
  def = value_def_get(val);
  if (!def) {
    return;
  }
  sz = mips_def_storage_sz(pf, def);
  if (!sz) {
    sz = (variable_sz_t) value_byte_sz_get(val);
  }
  if (!sz) {
    return;
  }
  v = variable_alloc(TAG_NONE, def);
  if (!v) {
    return;
  }
  mips_var_place(pf, v, sz);
  value_variable_set(val, v);
  variable_release(v);
}

/* Assign storage to a proc parameter value that has a def but no variable
 * (the function return value, which has no tag and so was not allocated a
 * block variable). Creates a variable, gives it the next RAM offset, and
 * attaches it to the value so the body's writes/reads resolve.  Also
 * places an existing param variable that still has an unknown base
 * (`_name_count` on an open array). */
static void mips_var_alloc_param_value(pfile_t *pf, pfile_proc_t *proc)
{
  size_t ii;
  size_t ct = pfile_proc_param_ct_get(proc);

  for (ii = 0; ii < ct; ii++) {
    value_t        pval = pfile_proc_param_get(proc, ii);
    variable_t     v;
    variable_def_t def;
    variable_sz_t  sz;

    if (!pval) continue;
    v = value_variable_get(pval);
    if (v) {
      mips_var_ensure(pf, v);
      continue;
    }
    def = value_def_get(pval);
    if (!def) continue;
    sz = mips_def_storage_sz(pf, def);
    if (!sz) continue;
    {
      variable_t nv = variable_alloc(TAG_NONE, def);
      if (nv) {
        mips_var_place(pf, nv, sz);
        value_variable_set(pval, nv);
        variable_release(nv);
      }
    }
  }
}

void mips_var_alloc(pfile_t *pf)
{
  pfile_proc_t  *proc;

  /* variable_base_t is unsigned (32-bit KSEG `at` + GPR offsets from
   * MIPS_RAM_BASE). Offsets past the device's data ceiling
   * (mips_data_max: RAM top minus the stack reserve) would collide
   * with the stack. */
  mips_ram_pin_collect(pf);
  mips_ram_next = 0;
  ialg_inbox_set(0, 0);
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
        mips_var_ensure(pf, v);
      }
    }
    /* allocate storage for the function return value (no block variable)
     * and any other param that still has no RAM offset */
    mips_var_alloc_param_value(pf, proc);
  }
  mips_task_alloc(pf);
  mips_var_overlay_indirect(pf);
  if (mips_ram_next > mips_data_max(pf)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "PIC32 data (%lu bytes) exceeds SRAM reserve (max %lu)",
        mips_ram_next, mips_data_max(pf));
  }
}
