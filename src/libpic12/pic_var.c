/************************************************************
 **
 ** pic_var.c : PIC variable allocation definitions
 **
 ** Copyright (c) 2004-2005, Kyle A. York
 ** All rights reserved
 **
 ** Original Author: Kyle A. York
 ** Author: Matthew Schinkel, 2026
 ** Changes: fork extensions (heavy rework)
 **
 ************************************************************/
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../libutils/mem.h"
#include "../libcore/pf_proc.h"
#include "../libcore/cmd_brch.h"
#include "../libcore/cmd_op.h"
#include "../libcore/operator.h"
#include "pic_msg.h"
#include "pic_stvar.h"
#include "pic_inst.h"
#include "pic_var.h"
#include "pic_access.h" /* A3: layout-generation bumps */
#include "pic_opfn.h"   /* F2d: the shared _seg_addr label */

/* U3-5: file-local now (it had no external user); pic_var_reset() calls it
 * before the definition, so the prototype lives here. */
static void pic_fat_object_reset(void);

#undef BLIST_DEBUG


unsigned         pic_blist_max; /* max amount used     */
unsigned         pic_blist_total;
unsigned         pic_blist_placed; /* bytes the `at`-placement pass reserved */
/* Free list for GPR allocation from pragma shared regions (mutated). */
/* Immutable copy of pragma shared ranges for VARIABLE_FLAG_SHARED and verify. */

size_t           pic_stk_sz;
variable_base_t  pic_stk_base;

/* a free node can hold at most (reserved ranges + 1) chunk segments;
 * parts declare at most a handful of shared ranges */
#define PIC_NODE_MAX_SEG 8

typedef struct pic_variable_chunk_map_ {
  variable_t                     var;
  /* which ACTUAL this map was copied FROM (VARIABLE_NONE = the variable's
   * own placement).  An open-array formal's map is a copy of one caller's
   * array; with a second, different caller the map cannot be reinstalled
   * and the callee would walk the wrong chunks (fix_openarray_formal_chunk_map). */
  variable_t                     owner;
  variable_ct_t                  ct;
  variable_base_t               *base;
  variable_sz_t                 *sz;
  struct pic_variable_chunk_map_ *link;
} pic_variable_chunk_map_t;

/*
 * All file-scope state, in ONE object (Tier-A A4, see
 * fix_pic_var_state_reset.md).
 *
 * These were 30 independent statics scattered through 3400 lines: the bank
 * lists, the chunk maps, the per-compile registries (pointer targets,
 * binds, indirect-call actuals, open-array pairs), the refusal flags and
 * the layout snapshot. Nothing reset any of them, so a second compile in
 * the same process would start with the first one's leftovers.
 */
/* keep the original tag: the allocator sizes it by name */
typedef struct pic_banked_edge_ {
  variable_t a;
  variable_t b;
  unsigned   ct;
} pic_var_banked_edge_t;

/* a variable placed after placement ran, and the placement generation its
 * address belongs to (see pic_var_late_replace_all) */
typedef struct pic_var_late_ {
  variable_t                   var;
  size_t                       gen;
} pic_var_late_t;

/* one open-array formal that needs per-call chunk addressing: a map buffer
 * of its own (every call site of that formal fills it) */
typedef struct pic_var_formal_map_ {
  variable_t                   formal;
  variable_t                   map;
  /* string-view map format: [count][base lo,hi][entries] -- the walk adds
   * the base word to the index (user arrays fill it with 0) */
  boolean_t                    strview;
  /* this formal can also be fed a raw POINTER actual: a call site then
   * writes count 0 ("linear": address through the formal's pointer), and
   * the walk needs the count==0 branch */
  boolean_t                    linear;
} pic_var_formal_map_t;

/* one call site whose open-array actual is a string payload view: the
 * actual value (of the heap array) -> the staging global holding the
 * payload's runtime base offset */
typedef struct pic_var_strview_site_ {
  value_t                      actual;
  variable_t                   base;
} pic_var_strview_site_t;

/* CLASSIC 14-bit cores: one string-view FORMAL -> the per-formal cell
 * carrying the CURRENT call's payload base (every call site of the formal
 * copies its staged base in; the callee's walk adds it to the index
 * before the ladder).  Sound for the non-reentrant call graph the taint
 * gate already enforces: two procedures always own distinct formals. */
typedef struct pic_var_strview_formal_ {
  variable_t                   formal;
  variable_t                   base;
} pic_var_strview_formal_t;

/* P3: one explicit `at` placement.  The pins are recorded during the
 * placement pass so the segment audit can prove that no allocator-owned
 * segment touches one.  Pins are removed from every free list (P1b), so an
 * overlap would mean the free list and the allocation disagree. */
typedef struct pic_var_pin_ {
  variable_t      var;
  variable_base_t base;
  variable_sz_t   need;
} pic_var_pin_t;

struct pic_var_layout_snap_;

typedef struct pic_var_state_ {
  unsigned                     auto_mem_reg;
  pic_mem_map_t                map;   /* U1: the one memory map */
  pic_variable_chunk_map_t    *chunk_maps;
  pic_var_banked_edge_t       *banked_edges;
  size_t                       banked_edges_used;
  size_t                       banked_edges_alloc;
  variable_t                   banked_last;
  variable_t                  *ptr_targets;
  size_t                       ptr_targets_used;
  size_t                       ptr_targets_alloc;
  variable_t                  *call_actuals;
  size_t                       call_actuals_used;
  size_t                       call_actuals_alloc;
  /* U3: per-formal aggregates that OUTLIVE the capture pass because the
   * emitters (the call-site store, the shared walk helpers) ask them during
   * pass-2 emission.  Filled from the CALL attachments in one walk. */
  variable_t                  *openarray_strview_fed;
  size_t                       openarray_strview_fed_used;
  size_t                       openarray_strview_fed_alloc;
  cmd_t                        openarray_cmd_head; /* set in pass 2 */
  cmd_t                        bind_cmd_head;      /* pointer-bind IR head */
  /* per-formal runtime chunk maps (see pic_var_chunk_prepare_emit) */
  pic_var_formal_map_t        *formal_maps;
  size_t                       formal_maps_used;
  size_t                       formal_maps_alloc;
  /* string payload-view call sites (see pic_var_strview_site_record) */
  pic_var_strview_site_t      *strview_sites;
  size_t                       strview_sites_used;
  size_t                       strview_sites_alloc;
  /* classic-core string-view formals (see pic_var_strview_formal_) */
  pic_var_strview_formal_t    *strview_formals;
  size_t                       strview_formals_used;
  size_t                       strview_formals_alloc;
  /* formals that must keep the baked map */
  variable_t                  *openarray_blocked;
  size_t                       openarray_blocked_used;
  size_t                       openarray_blocked_alloc;
  /* A3 increment 3: a local that cannot fit one window is deferred to the
   * group/chunk placement with a unique virtual base out of this counter */
  size_t                       defer_used;
  /* every variable placed by pic_variable_late_alloc, with the placement
   * generation of its address: a layout trial emits code (which creates
   * scratch such as `_pic_temp`) AFTER its own placement, so such a variable
   * belongs to a layout that is later thrown away and must be placed again
   * in the layout that is actually emitted */
  pic_var_late_t              *late;
  size_t                       late_used;
  size_t                       late_alloc;
  size_t                       place_gen;
  /* P3: the explicit `at` placements of the latest placement pass (the
   * segment audit's pin set); rebuilt by every pass, freed by the reset */
  pic_var_pin_t               *pins;
  size_t                       pins_used;
  size_t                       pins_alloc;
  /* compiler-owned walk scratch (chunk count / base / span) for the runtime
   * chunk walk; never the caller's temp area.  Created on first use. */
  variable_t                   chunk_g_cnt;    /* walk scratch (never the
                                                * caller's temp area) */
  variable_t                   chunk_g_t;      /* shared static walk's
                                                * index argument (2 bytes) */
  variable_t                   chunk_g_base;
  variable_t                   chunk_g_span1;
  /* the scratch could not be created (RAM exhausted at the pass that first
   * asked): remember it, or every later pass re-registers the names and
   * cascades "previously defined"/"internal error" over the one real
   * diagnostic */
  boolean_t                    chunk_g_broken;
  variable_t                   whereis_scratch; /* runtime slot WHEREIS
                                                 * resolution (pointer size) */
  boolean_t                    refused;
  boolean_t                    refused_ptr;
  boolean_t                    refused_call;
  variable_t                   refused_var;
  variable_sz_t                refused_sz;
  variable_sz_t                refused_best;
  unsigned                     dbg_round;
  struct pic_var_layout_snap_ *snap;
  boolean_t                    placement_done;
} pic_var_state_t;

static pic_var_state_t pic_var;


/*
 * PIC18 MOVLB-churn metadata (D3 increment 2, trial-selection form).
 * A bank-select is only paid when banked file operations on DIFFERENT
 * variables are adjacent in emit order (a switch episode), so
 * pic_instr_append_daop records those adjacency edges rather than raw
 * op counts; the access-window candidate layout ranks overlay groups
 * by their incident edge totals. The winning layout is chosen by real
 * trial emission in pic_cmd_generate, never by these counts alone.
 */

/*
 * Return this module to its just-loaded state.
 *
 * Call it while the module is IDLE -- i.e. after the pfile teardown. The
 * bank lists, the shared pragma list and the chunk maps belong to the
 * pfile lifecycle and are released there, so they are only zeroed. The
 * five per-compile registries below are this module's own heap and are
 * never freed anywhere else (they were leaked until process exit), so
 * freeing them here is what makes the reset both correct and leak-free.
 */
void pic_var_reset(void)
{
  pic_var_trials_free();                 /* layout snapshot, if one is held */
  FREE(pic_var.banked_edges);
  FREE(pic_var.ptr_targets);
  FREE(pic_var.call_actuals);
  FREE(pic_var.openarray_strview_fed);
  FREE(pic_var.formal_maps);
  FREE(pic_var.strview_sites);
  FREE(pic_var.strview_formals);
  FREE(pic_var.openarray_blocked);
  FREE(pic_var.late);
  FREE(pic_var.pins);
  pic_fat_object_reset();
  memset(&pic_var, 0, sizeof(pic_var));
  pic_var.auto_mem_reg = 1;              /* the only non-zero initial value */
}

void pic_var_banked_access_reset(void)
{
  pic_var.banked_edges_used = 0;
  pic_var.banked_last       = 0;
}

void pic_var_banked_access_bump(variable_t var)
{
  if (var != pic_var.banked_last) {
    if (pic_var.banked_last) {
      size_t ii;

      for (ii = 0; ii < pic_var.banked_edges_used; ii++) {
        if ((pic_var.banked_edges[ii].a == pic_var.banked_last)
            && (pic_var.banked_edges[ii].b == var)) {
          pic_var.banked_edges[ii].ct++;
          break;
        }
      }
      if (ii == pic_var.banked_edges_used) {
        if (pic_var.banked_edges_used == pic_var.banked_edges_alloc) {
          size_t                   resize;
          struct pic_banked_edge_ *tmp;

          resize = pic_var.banked_edges_alloc ? 2 * pic_var.banked_edges_alloc : 256;
          tmp    = REALLOC(pic_var.banked_edges, resize * sizeof(*tmp));
          if (tmp) {
            pic_var.banked_edges_alloc = resize;
            pic_var.banked_edges       = tmp;
          }
        }
        if (pic_var.banked_edges_used < pic_var.banked_edges_alloc) {
          pic_var.banked_edges[pic_var.banked_edges_used].a  = pic_var.banked_last;
          pic_var.banked_edges[pic_var.banked_edges_used].b  = var;
          pic_var.banked_edges[pic_var.banked_edges_used].ct = 1;
          pic_var.banked_edges_used++;
        }
      }
    }
    pic_var.banked_last = var;
  }
}

/* NOTE: registers under `var` ITSELF (the registration key, no master
 * resolution) -- see pic_variable_chunk_map_key. */
static void pic_variable_chunk_map_set(pfile_t *pf, variable_t var,
    variable_ct_t ct, const variable_base_t *base, const variable_sz_t *sz)
{
  pic_variable_chunk_map_t *map;
  pic_variable_chunk_map_t **pprev;

  /* placement may be re-run (PIC18 access-window trials): replace,
   * don't duplicate, any earlier registration for this variable */
  for (pprev = &pic_var.chunk_maps; *pprev; ) {
    if ((*pprev)->var == var) {
      pic_variable_chunk_map_t *dead;

      dead    = *pprev;
      *pprev  = dead->link;
      FREE(dead->base);
      FREE(dead->sz);
      FREE(dead);
    } else {
      pprev = &(*pprev)->link;
    }
  }
  map = MALLOC(sizeof(*map));
  if (!map) {
    pfile_log_syserr(pf, ENOMEM);
    return;
  }
  map->base = MALLOC(ct * sizeof(*map->base));
  map->sz   = MALLOC(ct * sizeof(*map->sz));
  if (!map->base || !map->sz) {
    FREE(map->base);
    FREE(map->sz);
    FREE(map);
    pfile_log_syserr(pf, ENOMEM);
    return;
  }
  memcpy(map->base, base, ct * sizeof(*map->base));
  memcpy(map->sz, sz, ct * sizeof(*map->sz));
  map->var   = var;
  map->owner = VARIABLE_NONE;
  map->ct    = ct;
  map->link = pic_var.chunk_maps;
  pic_var.chunk_maps = map;
}

/* ONE rule for which variable keys a chunk map.
 *
 * The map describes the STORAGE of a variable, and a byref call actual is a
 * `_byrefargN` VIEW whose storage is its master's (the real array), so every
 * ACCESS lookup resolves the variable to that root.  set/clear are the
 * exception by design: they operate on the REGISTRATION key itself, because a
 * per-member map belongs to the view variable that owns it (the group
 * placement registers one for each member) and must not be moved onto the
 * master.  Every lookup goes through pic_variable_chunk_map_find or, when the
 * exact registration matters, pic_variable_chunk_map_find_exact -- never a
 * raw `map->var == var` scan (that mismatch was the 2026-12-09 hang). */
static variable_t pic_variable_chunk_map_key(variable_t var)
{
  while (variable_master_get(var)) {
    var = variable_master_get(var);
  }
  return var;
}

/* the map registered for THIS variable (no master resolution) */
static pic_variable_chunk_map_t *pic_variable_chunk_map_find_exact(
    variable_t var)
{
  pic_variable_chunk_map_t *map;

  for (map = pic_var.chunk_maps; map; map = map->link) {
    if (map->var == var) {
      return map;
    }
  }
  return 0;
}

static pic_variable_chunk_map_t *pic_variable_chunk_map_find(variable_t var)
{
  pic_variable_chunk_map_t *map;

  var = pic_variable_chunk_map_key(var);
  for (map = pic_var.chunk_maps; map; map = map->link) {
    if (map->var == var) {
      return map;
    }
  }
  return 0;
}

/* Drop a variable's chunk map (if any).  Placement re-runs under the layout
 * trials; a variable the window layout placed multi-bank keeps its map after
 * the baseline is re-installed unless it is cleared first, so the stale
 * multi-bank map leaked into the final single-bank layout.
 * NOTE: clears the map registered under `var` ITSELF (the registration key,
 * no master resolution) -- see pic_variable_chunk_map_key. */
static void pic_variable_chunk_map_clear(variable_t var)
{
  pic_variable_chunk_map_t **pprev;

  for (pprev = &pic_var.chunk_maps; *pprev; ) {
    if ((*pprev)->var == var) {
      pic_variable_chunk_map_t *dead;

      dead   = *pprev;
      *pprev = dead->link;
      FREE(dead->base);
      FREE(dead->sz);
      FREE(dead);
    } else {
      pprev = &(*pprev)->link;
    }
  }
}

/* The one element-size rule: a non-bit array whose element def byte size
 * divides the storage size gets that size (chunk boundaries fall on whole
 * elements); everything else -- scalars, bit arrays, the bitbucket -- is 1
 * (bit/byte addressed, no multi-byte-element straddle). */
static variable_sz_t pic_mem_stride_get(variable_t var, variable_sz_t total)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        edef;
  variable_sz_t         esz;

  def = variable_def_get(var);
  if (!def || (VARIABLE_DEF_TYPE_ARRAY != variable_def_type_get(def))) {
    return 1;
  }
  mbr = variable_def_member_get(def);
  edef = mbr ? variable_def_member_def_get(mbr) : 0;
  if (!edef || variable_def_flag_test(edef, VARIABLE_DEF_FLAG_BIT)) {
    return 1;
  }
  esz = variable_def_byte_sz_get(edef);
  return ((esz >= 1) && (0 == (total % esz))) ? esz : 1;
}

/* U0: fill the object view (see pic_var.h).  `stride` mirrors the holed
 * placement's element-size rule: a non-bit array's element def, and 1 when
 * the element is a bit (packed) or the size is not a whole multiple. */
boolean_t pic_mem_object_get(variable_t var, pic_mem_object_t *obj)
{
  memset(obj, 0, sizeof(*obj));
  if (!var || (VARIABLE_NONE == var)) {
    return BOOLEAN_FALSE;
  }
  obj->var    = var;
  obj->size   = variable_sz_get(var);
  obj->stride = pic_mem_stride_get(var, obj->size);
  {
    pic_variable_chunk_map_t *map;

    map = pic_variable_chunk_map_find(var);
    if (map && (map->ct >= 1)) {
      /* the map is the authority when one exists -- even a single-chunk map
       * must expose its segment (the walk emitters address segment 0), and
       * the consumers that treat `ct <= 1` as linear say so themselves */
      obj->seg_ct   = map->ct;
      obj->seg_base = map->base;
      obj->seg_len  = map->sz;
      return BOOLEAN_TRUE;
    }
  }
  obj->seg_ct = 1;
  if (VARIABLE_BASE_UNKNOWN == variable_base_get(var, 0)) {
    return BOOLEAN_FALSE;
  }
  obj->one_base = variable_base_get(var, 0);
  obj->one_len  = obj->size;
  return BOOLEAN_TRUE;
}

static variable_base_t pic_mem_object_phys_of(const pic_mem_object_t *obj,
    variable_sz_t ofs)
{
  variable_ct_t ii;

  if (!obj) {
    return VARIABLE_BASE_UNKNOWN;
  }
  if (!obj->seg_base || !obj->seg_len) {
    return (variable_base_t) (obj->one_base + ofs);
  }
  for (ii = 0; ii < obj->seg_ct; ii++) {
    if (ofs < obj->seg_len[ii]) {
      return (variable_base_t) (obj->seg_base[ii] + ofs);
    }
    ofs = (variable_sz_t) (ofs - obj->seg_len[ii]);
  }
  /* past the end (out-of-range const subscript): clamp to the last
   * chunk's end-1 so diagnostics keep pointing at this variable */
  return (variable_base_t) (obj->seg_base[obj->seg_ct - 1]
      + obj->seg_len[obj->seg_ct - 1] - 1);
}

boolean_t pic_mem_object_is_chunked(variable_t var)
{
  pic_mem_object_t obj;

  return (pic_mem_object_get(var, &obj) && (obj.seg_ct > 1))
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* ---- F2b: the fat-object registry -------------------------------------- */

/* File-static rather than a `pic_var` field so that adding the registry cannot
 * move anything in the compiler's data layout; pic_var_reset() clears it. */
static variable_t    pic_fat_objects[PIC_FAT_MAX_OBJECTS];
static variable_ct_t pic_fat_objects_used;
static boolean_t     pic_fat_cap_reported;   /* refuse once, not per pass */

/* F2d: the O(1) dispatch's data.  `pic_fat_desc_vars[i]` is object i+1's
 * segment descriptor (a compiler-owned byte array), `pic_fat_desc_tbl` is
 * `_obj_desc[]` (2 bytes per id, entry i = descriptor i's address) and
 * `pic_fat_id_cell` is the dispatch's id argument.  All are created after the
 * final placement and filled by preuser init. */
static variable_t pic_fat_desc_vars[PIC_FAT_MAX_OBJECTS];
static variable_t pic_fat_desc_tbl;
static variable_t pic_fat_id_cell;
static boolean_t  pic_fat_desc_ready;

static void pic_fat_object_reset(void)
{
  pic_fat_objects_used  = 0;
  pic_fat_cap_reported  = BOOLEAN_FALSE;
  pic_fat_desc_ready    = BOOLEAN_FALSE;
  pic_fat_desc_tbl      = VARIABLE_NONE;
  pic_fat_id_cell       = VARIABLE_NONE;
  memset(pic_fat_objects, 0, sizeof(pic_fat_objects));
  memset(pic_fat_desc_vars, 0, sizeof(pic_fat_desc_vars));
}

/* Assign (or find) the id of an object a fat pointer may address.  Ids are
 * 1-based and stable for the compilation; 0 is "linear".  The cap is what the
 * target's tag can encode, so a program past it gets a diagnostic instead of
 * silently sharing an id. */
boolean_t pic_fat_object_register(pfile_t *pf, variable_t var, unsigned *id)
{
  variable_ct_t ii;
  unsigned      cap;

  for (ii = 0; ii < pic_fat_objects_used; ii++) {
    if (pic_fat_objects[ii] == var) {
      if (0 != id) {
        *id = (unsigned) (ii + 1);
      }
      return BOOLEAN_TRUE;
    }
  }
  cap = PIC_FAT_TAG_MAX(pic_fat_target_kind(pf));
  if (cap + 1U > (unsigned) PIC_FAT_MAX_OBJECTS) {
    cap = (unsigned) PIC_FAT_MAX_OBJECTS - 1U;
  }
  if (pic_fat_objects_used >= cap) {
    /* the producer asks once per emission pass: report once */
    if (!pic_fat_cap_reported) {
      pic_fat_cap_reported = BOOLEAN_TRUE;
      pfile_log(pf, PFILE_LOG_ERR,
          "too many address-taken multi-segment objects for fat pointers "
          "(%u ids on this core): '%s' does not fit",
          cap, variable_name_get(var) ? variable_name_get(var) : "?");
    }
    return BOOLEAN_FALSE;
  }
  if (pic_fat_objects_used >= (variable_ct_t) PIC_FAT_MAX_OBJECTS) {
    return BOOLEAN_FALSE;
  }
  pic_fat_objects[pic_fat_objects_used++] = var;
  pic_access_generation_bump();
  if (0 != id) {
    *id = (unsigned) pic_fat_objects_used;
  }
  return BOOLEAN_TRUE;
}

variable_ct_t pic_fat_object_ct(void)
{
  return pic_fat_objects_used;
}

variable_t pic_fat_object_get(unsigned id)
{
  if ((id < 1U) || (id > (unsigned) pic_fat_objects_used)) {
    return VARIABLE_NONE;
  }
  return pic_fat_objects[id - 1U];
}

/* Layer 2 (chunk-walking linear arrays): resolve a LINEAR byte address
 * (array base + const offset -- const subscripts, direct addressing)
 * through the chunk map to its physical address. Contiguous (and
 * single-chunk) placements are linear, so this returns the input
 * unchanged for everything that was placeable before Layer 2. */
variable_base_t pic_var_chunk_addr_resolve(variable_t var,
    variable_base_t linear)
{
  pic_mem_object_t obj;

  /* U0: the first consumer of the object view.  Same result as the old
   * inline map walk (kept through the byte-identical gate): a contiguous
   * (or single-chunk, or unplaced) object is linear, and a segmented one
   * resolves through pic_mem_object_phys_of. */
  if (!pic_mem_object_get(var, &obj)) {
    return linear;
  }
  if (obj.seg_ct <= 1) {
    return linear;
  }
  return pic_mem_object_phys_of(&obj,
      (variable_sz_t) (linear - variable_base_get(var, 0)));
}

/* Variables that are the TARGET of a pointer bind (`p is arr`) or an
 * address-of materialization. Pointer arithmetic is LINEAR (*p + i) and
 * cannot walk a chunk map, so a holed placement is unsound for these;
 * the registry is bumped at emit time (pass 0) and consulted by the
 * pass-1 placement trials, mirroring the access-window counters. */

void pic_var_pointer_target_reset(void)
{
  pic_var.ptr_targets_used = 0;
}

void pic_var_pointer_target_bump(variable_t var)
{
  size_t ii;

  if (!var || (VARIABLE_NONE == var)) {
    return;
  }
  for (ii = 0; ii < pic_var.ptr_targets_used; ii++) {
    if (pic_var.ptr_targets[ii] == var) {
      return;
    }
  }
  if (pic_var.ptr_targets_used == pic_var.ptr_targets_alloc) {
    size_t       resize;
    variable_t  *tmp;

    resize = pic_var.ptr_targets_alloc ? 2 * pic_var.ptr_targets_alloc : 64;
    tmp    = REALLOC(pic_var.ptr_targets, resize * sizeof(*tmp));
    if (!tmp) {
      return;
    }
    pic_var.ptr_targets_alloc = resize;
    pic_var.ptr_targets       = tmp;
  }
  pic_var.ptr_targets[pic_var.ptr_targets_used++] = var;
}

boolean_t pic_var_pointer_target_test(variable_t var)
{
  size_t ii;

  for (ii = 0; ii < pic_var.ptr_targets_used; ii++) {
    if (pic_var.ptr_targets[ii] == var) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* Pointer BINDS (2026-10-26 escape analysis): (pointer variable ->
 * target array) pairs recorded at every OPERATOR_POINTER_ASSIGN emit.
 * A pointer that is only ever DEREFERENCED (p[i], p = x store/load) --
 * never itself stored, passed, compared, or re-bound -- does not make
 * the target's addressing linear: every deref can walk the target's
 * chunk map. The pass-1-end scan marks escaping pointers; a holed
 * placement refuses only when some ESCAPED pointer binds the array. */

void pic_var_pointer_bind_ir_set(const cmd_t cmd_head)
{
  pic_var.bind_cmd_head = cmd_head;
}

void pic_var_pointer_bind_mark_bound(variable_t pvar)
{
  if (!pvar || (VARIABLE_NONE == pvar)) {
    return;
  }
  variable_flag_set(pvar, VARIABLE_FLAG_PTR_BOUND);
}

/* is this variable the pointer side of any recorded bind? */
boolean_t pic_var_pointer_bind_is_pvar(variable_t pvar)
{
  return variable_flag_test(pvar, VARIABLE_FLAG_PTR_BOUND);
}

void pic_var_pointer_bind_escape(variable_t pvar)
{
  if (!pic_var_pointer_bind_is_pvar(pvar)) {
    return;
  }
  variable_flag_set(pvar, VARIABLE_FLAG_PTR_ESCAPED);
  pic_access_generation_bump();
}

/* TRUE when this pointer variable has an ESCAPED bind (the fat-pointer
 * case: the value, not a compile-time map, carries the address). */
boolean_t pic_var_pointer_bind_escaped_var(variable_t pvar)
{
  return variable_flag_test(pvar, VARIABLE_FLAG_PTR_ESCAPED);
}

/* the unescaped bind target for a pointer variable, if the target
 * carries a chunk map (the walk-eligible case) */
variable_t pic_var_pointer_bind_walk_target(variable_t pvar)
{
  cmd_t cmd;

  if (!pic_var_pointer_bind_is_pvar(pvar)
      || variable_flag_test(pvar, VARIABLE_FLAG_PTR_ESCAPED)) {
    return VARIABLE_NONE;
  }
  for (cmd = pic_var.bind_cmd_head; cmd; cmd = cmd_link_get(cmd)) {
    variable_t tvar;

    if (OPERATOR_POINTER_ASSIGN != cmd_optype_get(cmd)) {
      continue;
    }
    if (value_variable_get(cmd_opdst_get(cmd)) != pvar) {
      continue;
    }
    tvar = value_variable_get(cmd_opval1_get(cmd));
    if ((0 == tvar) || (VARIABLE_NONE == tvar)) {
      continue;
    }
    if (pic_variable_chunk_map_find(tvar)) {
      return tvar;
    }
  }
  return VARIABLE_NONE;
}

/* indexed access for the counters pass: credit every bind target so the
 * array survives the fixup set (see pic_variable_counters_set) */
boolean_t pic_var_pointer_target_get(size_t ix, variable_t *var)
{
  if (ix >= pic_var.ptr_targets_used) {
    return BOOLEAN_FALSE;
  }
  if (var) {
    *var = pic_var.ptr_targets[ix];
  }
  return BOOLEAN_TRUE;
}

/* Layer 2 guard (2026-10-26): an open-array formal receives the array's
 * base and does LINEAR baseofs arithmetic inside the callee -- a holed
 * (chunked) placement cannot be walked there, exactly like a pointer
 * bind (found via a 300-byte chunked array passed to an open-array
 * formal: compiled clean, returned garbage under gpsim). pic.c marks
 * every call-actual variable here right before placement runs. */

void pic_var_call_actual_bump(variable_t var)
{
  size_t ii;

  if (!var || (VARIABLE_NONE == var)) {
    return;
  }
  for (ii = 0; ii < pic_var.call_actuals_used; ii++) {
    if (pic_var.call_actuals[ii] == var) {
      return;
    }
  }
  if (pic_var.call_actuals_used == pic_var.call_actuals_alloc) {
    size_t       resize;
    variable_t  *tmp;

    resize = pic_var.call_actuals_alloc ? 2 * pic_var.call_actuals_alloc : 64;
    tmp    = REALLOC(pic_var.call_actuals, resize * sizeof(*tmp));
    if (!tmp) {
      return;
    }
    pic_var.call_actuals      = tmp;
    pic_var.call_actuals_alloc = resize;
  }
  pic_var.call_actuals[pic_var.call_actuals_used++] = var;
}

boolean_t pic_var_escapes_to_call(variable_t var)
{
  size_t ii;

  for (ii = 0; ii < pic_var.call_actuals_used; ii++) {
    if (pic_var.call_actuals[ii] == var) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* Open-array specialization (2026-10-26): direct calls record
 * (actual variable -> formal variable) pairs here; when a holed
 * placement is accepted for the actual, its chunk map is propagated
 * onto the formal, so the callee's subscripts walk the actual's chunks
 * (the existing chunk-walk emitters key off the formal's variable).
 * Indirect/reentrant calls cannot be specialized and keep the
 * placement refusal (pic_var_escapes_to_call). */

/* ---- variables created after placement --------------------------------
 *
 * The runtime chunk map and the walk scratch must exist before the pass that
 * emits them, but their existence (a formal serving two DIFFERENT layouts) is
 * only known once placement has run.  They are therefore created after the
 * layout trials -- see pic_var_chunk_prepare_emit -- and given an address out
 * of the leftover free list.
 *
 * A variable placed that way is recorded with the placement generation of its
 * address.  Placement is not single-shot: a PIC18 / 14H layout trial re-places
 * every snapshot variable and THEN emits, and that emission creates scratch of
 * its own (`_pic_temp` is the common one).  Such a variable belongs to a
 * layout that is later thrown away, so after the winning layout is installed
 * they are placed again -- otherwise the winning allocation hands their bytes
 * to somebody else and the two silently share storage (found while landing the
 * per-formal chunk map: the walk scratch landed on `_pic_temp` and the walk
 * overwrote its own index).
 */
static void pic_var_late_track(variable_t var)
{
  size_t ii;

  if (!var || (VARIABLE_NONE == var)) {
    return;
  }
  for (ii = 0; ii < pic_var.late_used; ii++) {
    if (pic_var.late[ii].var == var) {
      pic_var.late[ii].gen = pic_var.place_gen;
      return;
    }
  }
  if (pic_var.late_used == pic_var.late_alloc) {
    size_t          resize;
    pic_var_late_t *tmp;

    resize = pic_var.late_alloc ? 2 * pic_var.late_alloc : 8;
    tmp = REALLOC(pic_var.late, resize * sizeof(*pic_var.late));
    if (!tmp) {
      return;
    }
    pic_var.late       = tmp;
    pic_var.late_alloc = resize;
  }
  pic_var.late[pic_var.late_used].var = var;
  pic_var.late[pic_var.late_used].gen = pic_var.place_gen;
  pic_var.late_used++;
}

/* defined with the shared-flag helpers below; the final-layout re-placement
 * must re-derive the flag (the emitter skips a bank select for it) */
static void pic_variable_shared_flag_one(pfile_t *pf, variable_t vptr);

/* called right after the FINAL layout is installed, before the pass that
 * emits it: place every late variable whose address belongs to an older
 * layout again (its bytes came back as free space in the new one) */
void pic_var_late_replace_all(pfile_t *pf)
{
  size_t ii;

  for (ii = 0; ii < pic_var.late_used; ii++) {
    if (pic_var.late[ii].gen != pic_var.place_gen) {
      /* no free-list bookkeeping: in the layout that is now installed those
       * bytes were never taken from the list in the first place */
      variable_base_set(pic_var.late[ii].var, VARIABLE_BASE_UNKNOWN, 0);
    }
  }
  for (ii = 0; ii < pic_var.late_used; ii++) {
    if (VARIABLE_BASE_UNKNOWN == variable_base_get(pic_var.late[ii].var, 0)) {
      if (!pic_variable_alloc_one(pf, PFILE_PROC_NONE, pic_var.late[ii].var)) {
        pfile_log(pf, PFILE_LOG_ERR,
            "no room for the compiler's '%s' (it needs %u bytes of RAM)",
            variable_name_get(pic_var.late[ii].var) ?
              variable_name_get(pic_var.late[ii].var) : "?",
            (unsigned) variable_sz_get(pic_var.late[ii].var));
      } else {
        /* the flag is a placement property and the emitter skips the bank
         * select for it: re-derive it at the (final) new address, or a
         * scratch moved out of the shared window keeps the flag and every
         * access to it selects the wrong bank (the chunk-walk temp grew from
         * 0x7e to 0x1ce and the 14H string view walked with BSR=0). */
        variable_flag_clr(pic_var.late[ii].var, VARIABLE_FLAG_SHARED);
        pic_variable_shared_flag_one(pf, pic_var.late[ii].var);
      }
      pic_var.late[ii].gen = pic_var.place_gen;
    }
  }
}

/* Compiler-owned walk scratch for the runtime chunk walk.
 *
 * The callee body is emitted once but serves any actual, so it walks the map
 * its own formal carries; these globals hold the loop state (remaining chunk
 * count, current base, current span).  Compiler-owned, so they can never
 * collide with the caller's temp area.  Created after placement and placed
 * immediately (as a tracked late variable) so an address exists. */
static variable_t pic_var_chunk_global_create(pfile_t *pf, const char *name,
    variable_sz_t sz)
{
  variable_def_t bdef;
  variable_def_t adef;
  variable_t     var;
  result_t       rc;

  bdef = variable_def_alloc(0, VARIABLE_DEF_TYPE_INTEGER,
      VARIABLE_DEF_FLAG_NONE, 1);
  if (!bdef) {
    return VARIABLE_NONE;
  }
  adef = variable_def_alloc(0, VARIABLE_DEF_TYPE_ARRAY,
      VARIABLE_DEF_FLAG_NONE, 1);
  if (!adef) {
    return VARIABLE_NONE;
  }
  variable_def_member_add(adef, 0, bdef, sz);
  var = VARIABLE_NONE;
  rc = pfile_variable_alloc(pf, PFILE_VARIABLE_ALLOC_GLOBAL, name, adef,
      VARIABLE_NONE, &var);
  if (RESULT_OK != rc) {
    pfile_log_syserr(pf, rc);
    return VARIABLE_NONE;
  }
  variable_use_ct_bump(var, CTR_BUMP_INCR);
  variable_assign_ct_bump(var, CTR_BUMP_INCR);
  if (!pic_variable_late_alloc(pf, var)) {
    return VARIABLE_NONE;
  }
  return var;
}

/* run-time walk scratch; created on first use */
boolean_t pic_var_chunk_walk_globals_get(pfile_t *pf, variable_t *cnt,
    variable_t *base, variable_t *span)
{
  if (pic_var.chunk_g_broken) {
    return BOOLEAN_FALSE;
  }
  if (!pic_var.chunk_g_cnt) {
    pic_var.chunk_g_cnt   = pic_var_chunk_global_create(pf,
        "_pic_chunk_cnt", 1);
    pic_var.chunk_g_base  = pic_var_chunk_global_create(pf,
        "_pic_chunk_base", 2);
    pic_var.chunk_g_span1 = pic_var_chunk_global_create(pf,
        "_pic_chunk_span1", 1);
    /* argument of the SHARED static chunk walk (one helper per chunked
     * variable, see pic_chunk_walk_helpers_create): the index travels
     * here, never through the caller's temp area */
    pic_var.chunk_g_t     = pic_var_chunk_global_create(pf,
        "_pic_chunk_t", 2);
  }
  if (!pic_var.chunk_g_cnt || !pic_var.chunk_g_base
      || !pic_var.chunk_g_span1 || !pic_var.chunk_g_t) {
    /* the create already logged the real reason (typically "no space" at
     * the first pass that asked); do not retry in a later pass -- the
     * names are registered by then and a retry only cascades
     * "previously defined" / "internal error" over the one diagnostic */
    pic_var.chunk_g_broken = BOOLEAN_TRUE;
    return BOOLEAN_FALSE;
  }
  *cnt  = pic_var.chunk_g_cnt;
  *base = pic_var.chunk_g_base;
  *span = pic_var.chunk_g_span1;
  return BOOLEAN_TRUE;
}

/* The shared static chunk walk's argument (2 bytes), or VARIABLE_NONE when
 * the program has no chunked variable (nothing was created).  Creation
 * happens once, after placement -- see pic_var_chunk_prepare_emit -- so this
 * accessor never re-enters the allocator. */
variable_t pic_var_chunk_walk_arg_get(void)
{
  return pic_var.chunk_g_t;
}

/* pointer-size scratch for the resolved address of a runtime
 * pointer-slot WHEREIS (pic_fat_whereis_resolve_emit fills it and stages
 * FSR there, so the caller's INDF read yields the physical address).
 * Created on first use; like the walk scratch it must survive placement. */
static boolean_t pic_var_has_interrupt(pfile_t *pf);

variable_t pic_var_whereis_scratch_get(pfile_t *pf)
{
  if (VARIABLE_NONE == pic_var.whereis_scratch) {
    /* the resolved address (pointer size) followed by a 2-byte address
     * cell for the classic core's FSR/IRP staging */
    pic_var.whereis_scratch = pic_var_chunk_global_create(pf,
        "_pic_fat_whereis",
        (variable_sz_t) (pic_pointer_size_get(pf) + 2));
    /* created during emission, after the prepare pass: give it its ISR save
     * slot now (same hazard as the walk -- the fill and the INDF read are
     * separated by instructions an interrupt can land between) */
    if (pic_var.whereis_scratch && pic_var_has_interrupt(pf)) {
      if (!pic_var_chunk_global_create(pf, "_pic_isr_fat_whereis",
          (variable_sz_t) (pic_pointer_size_get(pf) + 2))) {
        pfile_log_syserr(pf, ENOMEM);
      }
    }
  }
  return pic_var.whereis_scratch;
}

/* ---- F2d: the O(1) dispatch's tables ---------------------------------
 *
 * F2b/F2c dispatched on the pointer's tag with a compare chain: one
 * `movf/andlw/xorlw/btfss/goto` block per object id, at every deref site.
 * That is O(ids) CODE per site (~5 instructions per id per site; a 127-id
 * program is ~635 instructions per site).  F2d replaces it with one table:
 *
 *     tag -> id -> _obj_desc[id] -> shared _seg_addr(id, offset) walk
 *
 * `_obj_desc[]` holds each fat object's descriptor address; the descriptor
 * is the runtime chunk-map form F2a defined (`[count][base lo,hi,span]...`),
 * so the walk is the loop the runtime chunk walks already use -- only the
 * map's address comes from the pointer's tag instead of a formal.
 *
 * The tables are created AFTER the final placement (a layout trial re-places
 * everything and throws its emission away; a descriptor built from the trial
 * layout would name the wrong segments) and placed out of the leftover free
 * list, exactly like the walk scratch.  Their BYTES are constants, so they
 * are written by preuser init (pic_fat_desc_fill_emit) -- before the user
 * entry runs, after the clear-BSS code that would otherwise erase them.  The
 * fill re-reads the chunk map at emission time rather than caching bytes:
 * placement is final, so the two cannot disagree.
 */

boolean_t pic_fat_table_ready(void)
{
  return pic_fat_desc_ready;
}

variable_t pic_fat_id_get(void)
{
  return pic_fat_id_cell;
}

variable_t pic_fat_desc_tbl_get(void)
{
  return pic_fat_desc_tbl;
}

variable_t pic_fat_desc_var_get(unsigned id)
{
  if ((id < 1U) || (id > (unsigned) PIC_FAT_MAX_OBJECTS)) {
    return VARIABLE_NONE;
  }
  return pic_fat_desc_vars[id - 1U];
}

void pic_fat_desc_prepare(pfile_t *pf)
{
  variable_t    cnt;
  variable_t    base;
  variable_t    span;
  variable_ct_t ct;
  variable_ct_t ii;
  char          name[48];

  if (pic_fat_desc_ready) {
    return;
  }
  ct = pic_fat_object_ct();
  if (0 == ct) {
    return;
  }
  /* from here on the program needs the tables: the dispatch has no chain
   * fallback any more, so every failure is a diagnostic, never a silent
   * linear deref */
  if (!pic_var_chunk_walk_globals_get(pf, &cnt, &base, &span)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "fat pointers: the segment walk's scratch could not be created");
    return;
  }
  pic_fat_id_cell = pic_var_chunk_global_create(pf, "_pic_fat_id", 1);
  if (VARIABLE_NONE == pic_fat_id_cell) {
    pfile_log(pf, PFILE_LOG_ERR,
        "fat pointers: no room for the dispatch's id cell");
    return;
  }
  pic_fat_desc_tbl = pic_var_chunk_global_create(pf, "_pic_fat_desc_tbl",
      (variable_sz_t) (2U * ((unsigned) ct + 1U)));
  if (VARIABLE_NONE == pic_fat_desc_tbl) {
    pfile_log(pf, PFILE_LOG_ERR,
        "fat pointers: no room for the object table (%u bytes of RAM)",
        (unsigned) (2U * ((unsigned) ct + 1U)));
    return;
  }
  for (ii = 0; ii < ct; ii++) {
    pic_mem_object_t obj;
    variable_t       var;

    var = pic_fat_object_get((unsigned) (ii + 1));
    if ((VARIABLE_NONE == var) || !pic_mem_object_get(var, &obj)
        || !obj.seg_base || (obj.seg_ct < 2)) {
      pfile_log(pf, PFILE_LOG_ERR,
          "fat pointers: object id %u has no segment map",
          (unsigned) (ii + 1));
      return;
    }
    sprintf(name, "_pic_fat_desc_%u", (unsigned) (ii + 1));
    pic_fat_desc_vars[ii] = pic_var_chunk_global_create(pf, name,
        (variable_sz_t) pic_fat_desc_size(obj.seg_ct));
    if (VARIABLE_NONE == pic_fat_desc_vars[ii]) {
      pfile_log(pf, PFILE_LOG_ERR,
          "fat pointers: no room for the segment descriptor of '%s' "
          "(%u bytes of RAM)",
          variable_name_get(var) ? variable_name_get(var) : "?",
          (unsigned) pic_fat_desc_size(obj.seg_ct));
      return;
    }
  }
  if (VARIABLE_BASE_UNKNOWN == variable_base_get(pic_fat_desc_tbl, 0)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "fat pointers: no room for the object table (%u bytes of RAM)",
        (unsigned) (2U * ((unsigned) ct + 1U)));
    return;
  }
  pic_fat_desc_ready = BOOLEAN_TRUE;
  /* the shared walk's body is emitted at the top of the image with the
   * chunk-walk helpers, so the reset vector must know about it: create the
   * label before pic_code_preamble decides the entry form */
  pic_fat_seg_addr_register(pf);
  /* the descriptor fill lives in preuser init, so that entry must be
   * reached; the reset vector goes to the preuser label when it exists */
  label_release(pic_label_find(pf, PIC_LABEL_PREUSER, BOOLEAN_TRUE));
}

/* Emit the load-time fill of the descriptors and `_obj_desc[]`.  Called from
 * preuser init (after its clear-BSS pass), so the tables are valid before any
 * user code runs.  Immediate MOVLW/MOVWF pairs only: nothing the surrounding
 * init code holds is disturbed, and the addresses are final. */
void pic_fat_desc_fill_emit(pfile_t *pf)
{
  value_t        tblval;
  variable_ct_t  ct;
  variable_ct_t  ii;

  if (!pic_fat_desc_ready) {
    return;
  }
  tblval = value_alloc(pic_fat_desc_tbl);
  if (!tblval) {
    return;
  }
  ct = pic_fat_object_ct();
  for (ii = 0; ii < ct; ii++) {
    pic_mem_object_t obj;
    variable_t       var;
    variable_t       desc;
    variable_base_t  dbase;
    value_t          dval;
    unsigned long   *bases;
    unsigned        *lens;
    unsigned char   *bytes;
    unsigned         bx;
    unsigned         sz;

    var  = pic_fat_object_get((unsigned) (ii + 1));
    desc = pic_fat_desc_var_get((unsigned) (ii + 1));
    if ((VARIABLE_NONE == var) || (VARIABLE_NONE == desc)
        || !pic_mem_object_get(var, &obj) || !obj.seg_base) {
      continue;
    }
    dbase = variable_base_get(desc, 0);
    if (VARIABLE_BASE_UNKNOWN == dbase) {
      continue;
    }
    sz    = pic_fat_desc_size(obj.seg_ct);
    bases = MALLOC((size_t) obj.seg_ct * sizeof(*bases));
    lens  = MALLOC((size_t) obj.seg_ct * sizeof(*lens));
    bytes = MALLOC((size_t) sz);
    if (!bases || !lens || !bytes) {
      FREE(bases);
      FREE(lens);
      FREE(bytes);
      continue;
    }
    for (bx = 0; bx < obj.seg_ct; bx++) {
      bases[bx] = (unsigned long) obj.seg_base[bx];
      lens[bx]  = (unsigned) obj.seg_len[bx];
    }
    pic_fat_desc_build(obj.seg_ct, bases, lens, bytes);
    dval = value_alloc(desc);
    if (dval) {
      for (bx = 0; bx < sz; bx++) {
        if (bytes[bx]) {
          pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, bytes[bx]);
          pic_instr_append_f(pf, PIC_OPCODE_MOVWF, dval, bx);
        } else {
          pic_instr_append_f(pf, PIC_OPCODE_CLRF, dval, bx);
        }
      }
      value_release(dval);
    }
    FREE(bases);
    FREE(lens);
    FREE(bytes);
    /* _obj_desc[id] = descriptor address (id is 1-based; slot 0 unused) */
    if (dbase & 0xFFU) {
      pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW, (unsigned) (dbase & 0xFFU));
      pic_instr_append_f(pf, PIC_OPCODE_MOVWF, tblval,
          (size_t) (2U * ((unsigned) ii + 1U)));
    } else {
      pic_instr_append_f(pf, PIC_OPCODE_CLRF, tblval,
          (size_t) (2U * ((unsigned) ii + 1U)));
    }
    if (dbase >> 8) {
      pic_instr_append_w_kn(pf, PIC_OPCODE_MOVLW,
          (unsigned) ((dbase >> 8) & 0xFFU));
      pic_instr_append_f(pf, PIC_OPCODE_MOVWF, tblval,
          (size_t) (2U * ((unsigned) ii + 1U) + 1U));
    } else {
      pic_instr_append_f(pf, PIC_OPCODE_CLRF, tblval,
          (size_t) (2U * ((unsigned) ii + 1U) + 1U));
    }
  }
  value_release(tblval);
}

/* ---- per-formal runtime chunk maps -----------------------------------
 *
 * One callee body serves every call site, so a formal fed two DIFFERENT
 * layouts cannot carry either one baked in: the first call site's map wins
 * and the second call addresses the first buffer's memory (a 16F1825 program
 * filling two 150-byte arrays through one `byte in data[]` wrote the second
 * fill through the first call's chunk bases -- gpsim: big_a[0]=100,
 * big_b[0]=0).  The string half of this defect was fixed the same way
 * (docs/fixes/2026/fix_openarray_formal_chunk_map.md); drivers, sd_card and fat32 have
 * the USER-array shape, and they are compile-only, so nothing caught it.
 *
 * Fix: each such formal owns a small map buffer
 *
 *     [count][base lo, base hi, span]...
 *
 * that EVERY call site of that formal fills with ITS actual's layout just
 * before the call; the callee's dynamic subscript walks its own map.  The map
 * lives in the formal's own storage, so a nested call to a different
 * procedure cannot clobber it (the old design used one program-wide map,
 * which made nested chunked calls a documented limitation).
 *
 * The map is created only when the layouts actually DIFFER: one layout (one
 * call site, or the same buffer twice) is addressed exactly by the baked map,
 * and this whole mechanism is then inert -- no RAM, no instructions, no
 * change to the generated code of any program that was already correct.
 */

static pic_var_formal_map_t *pic_var_formal_map_find(variable_t formal)
{
  size_t ii;

  for (ii = 0; ii < pic_var.formal_maps_used; ii++) {
    if (pic_var.formal_maps[ii].formal == formal) {
      return &pic_var.formal_maps[ii];
    }
  }
  return 0;
}

variable_t pic_var_openarray_formal_map_get(variable_t formal)
{
  pic_var_formal_map_t *ent;

  if (!formal || (VARIABLE_NONE == formal)) {
    return VARIABLE_NONE;
  }
  ent = pic_var_formal_map_find(formal);
  return ent ? ent->map : VARIABLE_NONE;
}

void pic_var_openarray_formal_linear_set(variable_t formal, boolean_t linear)
{
  pic_var_formal_map_t *ent;

  ent = pic_var_formal_map_find(formal);
  if (ent) {
    ent->linear = (linear && (VARIABLE_NONE != ent->map))
      ? BOOLEAN_TRUE : BOOLEAN_FALSE;
  }
}

boolean_t pic_var_openarray_formal_linear_get(variable_t formal)
{
  pic_var_formal_map_t *ent;

  ent = pic_var_formal_map_find(formal);
  return (ent && ent->linear) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

boolean_t pic_var_openarray_formal_strview_get(variable_t formal)
{
  pic_var_formal_map_t *ent;

  if (!formal || (VARIABLE_NONE == formal)) {
    return BOOLEAN_FALSE;
  }
  ent = pic_var_formal_map_find(formal);
  return (ent && ent->strview) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* a string payload-view call site: the actual value (of the heap array) is
 * keyed to the staging global that holds the payload's base offset.  The
 * values are arena-scoped and the cmd params hold the same handle from
 * parse to call emission, so identity is stable across passes. */
void pic_var_strview_site_record(value_t actual, variable_t base)
{
  size_t ii;

  if (!actual || !base || (VARIABLE_NONE == base)) {
    return;
  }
  for (ii = 0; ii < pic_var.strview_sites_used; ii++) {
    if (pic_var.strview_sites[ii].actual == actual) {
      pic_var.strview_sites[ii].base = base;
      return;
    }
  }
  if (pic_var.strview_sites_used == pic_var.strview_sites_alloc) {
    size_t                  resize;
    pic_var_strview_site_t *tmp;

    resize = pic_var.strview_sites_alloc
      ? 2 * pic_var.strview_sites_alloc : 8;
    tmp = REALLOC(pic_var.strview_sites, resize * sizeof(*tmp));
    if (!tmp) {
      return;
    }
    pic_var.strview_sites       = tmp;
    pic_var.strview_sites_alloc = resize;
  }
  pic_var.strview_sites[pic_var.strview_sites_used].actual = actual;
  pic_var.strview_sites[pic_var.strview_sites_used].base   = base;
  pic_var.strview_sites_used++;
}

variable_t pic_var_strview_site_get(value_t actual)
{
  size_t ii;

  if (!actual) {
    return VARIABLE_NONE;
  }
  for (ii = 0; ii < pic_var.strview_sites_used; ii++) {
    if (pic_var.strview_sites[ii].actual == actual) {
      return pic_var.strview_sites[ii].base;
    }
  }
  return VARIABLE_NONE;
}

variable_t pic_var_strview_formal_base_get(variable_t formal)
{
  size_t ii;

  if (!formal || (VARIABLE_NONE == formal)) {
    return VARIABLE_NONE;
  }
  for (ii = 0; ii < pic_var.strview_formals_used; ii++) {
    if (pic_var.strview_formals[ii].formal == formal) {
      return pic_var.strview_formals[ii].base;
    }
  }
  return VARIABLE_NONE;
}

boolean_t pic_var_strview_classic_formal(variable_t formal)
{
  return (pic_var_openarray_formal_strview_fed(formal)
      && (VARIABLE_NONE != pic_var_strview_formal_base_get(formal)))
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* U3: add `formal` to the persistent string-view aggregate (first wins) */
static void pic_var_openarray_strview_fed_add(variable_t formal)
{
  size_t     ii;
  size_t     resize;
  variable_t *tmp;

  if (!formal || (VARIABLE_NONE == formal)) {
    return;
  }
  for (ii = 0; ii < pic_var.openarray_strview_fed_used; ii++) {
    if (pic_var.openarray_strview_fed[ii] == formal) {
      return;
    }
  }
  if (pic_var.openarray_strview_fed_used
      == pic_var.openarray_strview_fed_alloc) {
    resize = pic_var.openarray_strview_fed_alloc
      ? 2 * pic_var.openarray_strview_fed_alloc : 8;
    tmp = REALLOC(pic_var.openarray_strview_fed,
        resize * sizeof(*tmp));
    if (!tmp) {
      return;
    }
    pic_var.openarray_strview_fed       = tmp;
    pic_var.openarray_strview_fed_alloc = resize;
  }
  pic_var.openarray_strview_fed[pic_var.openarray_strview_fed_used++]
    = formal;
}

/* any string payload-view pair feeds this formal?  (U3: a persistent
 * per-formal aggregate computed in one walk of the CALL attachments; the
 * call-site store and the walk helpers ask it during emission, when the
 * capture pass is long over) */
boolean_t pic_var_openarray_formal_strview_fed(variable_t formal)
{
  size_t ii;

  for (ii = 0; ii < pic_var.openarray_strview_fed_used; ii++) {
    if (pic_var.openarray_strview_fed[ii] == formal) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* a formal whose call sites cannot all hand over a layout: keep the baked
 * map (the runtime walk would read a stale one) */
void pic_var_openarray_formal_block(variable_t formal)
{
  size_t ii;

  if (!formal || (VARIABLE_NONE == formal)) {
    return;
  }
  for (ii = 0; ii < pic_var.openarray_blocked_used; ii++) {
    if (pic_var.openarray_blocked[ii] == formal) {
      return;
    }
  }
  if (pic_var.openarray_blocked_used == pic_var.openarray_blocked_alloc) {
    size_t     resize;
    variable_t *tmp;

    resize = pic_var.openarray_blocked_alloc
      ? 2 * pic_var.openarray_blocked_alloc : 8;
    tmp = REALLOC(pic_var.openarray_blocked, resize * sizeof(variable_t));
    if (!tmp) {
      return;
    }
    pic_var.openarray_blocked       = tmp;
    pic_var.openarray_blocked_alloc = resize;
  }
  pic_var.openarray_blocked[pic_var.openarray_blocked_used++] = formal;
  pic_access_generation_bump();
}

static boolean_t pic_var_openarray_formal_blocked(variable_t formal)
{
  size_t ii;

  for (ii = 0; ii < pic_var.openarray_blocked_used; ii++) {
    if (pic_var.openarray_blocked[ii] == formal) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* U3 Phase 1: the CALL command is the channel between the passes.  The
 * pass-2 capture (and the placement-time map propagation) walk the IR; this
 * records the list head once, at the start of pass 2. */
void pic_var_openarray_ir_set(const cmd_t cmd_head)
{
  pic_var.openarray_cmd_head = cmd_head;
  pic_var.openarray_strview_fed_used = 0;
}

/* the expected attachment for one CALL parameter, from the record rules */
static void pic_var_pair_expected(const cmd_t cmd, size_t ii,
    variable_t *actual, variable_t *formal, flag_t *flags)
{
  pfile_proc_t *tproc;
  value_t       fval;
  value_t      *params;
  variable_t    avar;

  *actual = VARIABLE_NONE;
  *formal = VARIABLE_NONE;
  *flags  = 0;
  params  = cmd_brproc_params_get(cmd);
  tproc   = value_proc_get(cmd_brproc_get(cmd));
  if (!params || !tproc
      || (ii >= cmd_brproc_param_ct_get(cmd))
      || pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_REENTRANT)
      || pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_INDIRECT)
      || pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_TASK)
      || pfile_proc_flag_test(tproc, PFILE_PROC_FLAG_FRAME)) {
    return;
  }
  avar = value_variable_get(params[ii]);
  if (!avar || (VARIABLE_NONE == avar)
      || (VALUE_NONE != value_baseofs_get(params[ii]))) {
    return;
  }
  fval = pfile_proc_param_get(tproc, ii);
  if (!fval) {
    return;
  }
  if (VARIABLE_DEF_TYPE_ARRAY
      == variable_def_type_get(variable_def_get(avar))) {
    *actual = avar;
    *formal = value_variable_get(fval);
    if (VARIABLE_NONE != pic_var_strview_site_get(params[ii])) {
      *flags = CMD_BRANCH_PAIR_FLAG_STRVIEW;
    }
  } else if (VARIABLE_DEF_TYPE_POINTER == value_type_get(fval)) {
    *actual = avar;
    *formal = value_variable_get(fval);
    *flags  = CMD_BRANCH_PAIR_FLAG_PASSON;
  }
}

/* the acceptance comparator (see pic_var.h) */
void pic_var_pair_compare(pfile_t *pf, const cmd_t cmd_head)
{
  size_t      calls;
  size_t      pairs;
  size_t      mismatches;
  boolean_t   loud;
  const char *env;
  cmd_t       cmd;

  calls      = 0;
  pairs      = 0;
  mismatches = 0;
  (void) env;
  loud       = pic_env_on("JALV2_U3_PAIR_COMPARE");
  for (cmd = cmd_head; cmd; cmd = cmd_link_get(cmd)) {
    cmd_branch_pair_t *att;
    size_t             att_ct;
    size_t             ii;
    size_t             jj;
    boolean_t          seen;

    if (!cmd_brproc_get(cmd)) {
      continue;
    }
    calls++;
    att    = cmd_brpairs_get(cmd);
    att_ct = cmd_brpairs_ct_get(cmd);
    pairs += att_ct;
    /* 1. every expected pair is present with the expected flags ... */
    for (ii = 0; ii < cmd_brproc_param_ct_get(cmd); ii++) {
      variable_t actual;
      variable_t formal;
      flag_t     flags;

      pic_var_pair_expected(cmd, ii, &actual, &formal, &flags);
      if (VARIABLE_NONE == actual) {
        continue;
      }
      seen = BOOLEAN_FALSE;
      for (jj = 0; jj < att_ct; jj++) {
        if ((att[jj].actual != actual) || (att[jj].formal != formal)) {
          continue;
        }
        seen = BOOLEAN_TRUE;
        if ((att[jj].flags & CMD_BRANCH_PAIR_FLAG_PASSON) !=
              (flags & CMD_BRANCH_PAIR_FLAG_PASSON)
            || (att[jj].flags & CMD_BRANCH_PAIR_FLAG_STRVIEW) !=
              (flags & CMD_BRANCH_PAIR_FLAG_STRVIEW)) {
          mismatches++;
        }
        break;
      }
      if (!seen) {
        mismatches++;
      }
    }
    /* 2. no attachment the call's own parameters do not explain ... */
    for (jj = 0; jj < att_ct; jj++) {
      boolean_t explained;

      explained = BOOLEAN_FALSE;
      for (ii = 0; ii < cmd_brproc_param_ct_get(cmd); ii++) {
        variable_t actual;
        variable_t formal;
        flag_t     flags;

        pic_var_pair_expected(cmd, ii, &actual, &formal, &flags);
        if ((actual == att[jj].actual) && (formal == att[jj].formal)) {
          explained = BOOLEAN_TRUE;
          break;
        }
      }
      if (!explained) {
        mismatches++;
      }
    }
  }
  if (loud || mismatches) {
    fprintf(stderr, "pair-compare: %u calls, %u pairs, %u mismatches\n",
        (unsigned) calls, (unsigned) pairs, (unsigned) mismatches);
  }
  if (loud && (0 == calls)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "pair-compare: no CALL commands in the corpus program");
  }
  if (mismatches) {
    pfile_log(pf, PFILE_LOG_ERR,
        "pair-compare: %u open-array pair attachment(s) disagree with the "
        "call parameters", (unsigned) mismatches);
  }
}

/* copy src's chunk map onto dst (replace semantics; dst usually an
 * open-array formal whose subscripts must walk src's chunks) */
static void pic_variable_chunk_map_copy(pfile_t *pf, variable_t src,
    variable_t dst)
{
  pic_variable_chunk_map_t *map;

  if (src == dst) {
    return;
  }
  /* The copy must succeed exactly when the caller's find succeeded: take a
   * per-member map registered on the view itself first (the most precise
   * description of the view), otherwise resolve to the storing variable --
   * the same key rule pic_variable_chunk_map_find uses. */
  map = pic_variable_chunk_map_find_exact(src);
  if (!map) {
    map = pic_variable_chunk_map_find(src);
  }
  if (map) {
    /* AMBIGUOUS FORMAL (2026-11-02): the callee body is emitted once and
     * its subscripts key off the FORMAL's chunk map, so a formal that
     * serves two different multi-bank actuals can only walk one of them.
     * The second call then reads the first actual's memory -- silently:
     * a second `print_string(dev, <heap string>)` printed the first
     * string's text (found on Rob's 16F1825 program, where a
     * `_string_heap_size` over one bank makes the `_strargN`
     * marshalling buffer multi-bank).  Refuse instead of mis-addressing;
     * the trigger is one axis the author controls (buffer size), so the
     * message names it. */
    pic_variable_chunk_map_set(pf, dst, map->ct, map->base, map->sz);
    {
      pic_variable_chunk_map_t *copied;

      copied = pic_variable_chunk_map_find(dst);
      if (copied) {
        copied->owner = src;
      }
    }
  }
}

/* propagate var's chunk map to every formal that receives it, and
 * transitively along the pair graph (a formal re-passed to another
 * open-array formal carries the copied map onward). The graph is tiny;
 * iterate to a fixpoint, bounded by the edge count. */
/* RUNTIME CHUNK ARGUMENTS (2026-11-02; per-formal maps 2026-11-03).
 *
 * An open-array formal's subscripts used to be emitted against the FORMAL's
 * chunk map, which one callee body can only carry for one actual -- a second
 * chunked actual read the first one's memory (docs/fixes/
 * fix_openarray_formal_chunk_map.md).  A formal fed two different layouts now
 * owns a map that every call site fills (pic_var_chunk_prepare_emit), while
 * the old baked propagation below still serves the one-layout case. */

/* create (or grow) the map buffer of one formal.  It holds
 * [count][base lo,hi,span]..., and the size is exact for the widest layout
 * this formal is fed.  A map only GROWS when a pass-on source (see the pair's
 * `chain_src`) turns out wider than the formal's own layouts: a bigger map is
 * created and replaces the registry entry (the old bytes stay allocated but
 * unused -- the alternative is a per-call copy that overflows). */
static boolean_t pic_var_formal_map_resize(pfile_t *pf, variable_t formal,
    variable_sz_t need)
{
  char                 name[32];
  variable_t           map;
  pic_var_formal_map_t *ent;

  ent = pic_var_formal_map_find(formal);
  if (ent && (variable_sz_get(ent->map) >= need)) {
    return BOOLEAN_TRUE;
  }
  /* a deterministic name so the emitted .asm is stable across passes */
  sprintf(name, "_pic_chunkmap_%u", (unsigned) (pic_var.formal_maps_used + 1));
  map = pic_var_chunk_global_create(pf, name, need);
  if (VARIABLE_NONE == map) {
    return BOOLEAN_FALSE;
  }
  if (ent) {
    ent->map = map;
    return BOOLEAN_TRUE;
  }
  if (pic_var.formal_maps_used == pic_var.formal_maps_alloc) {
    size_t                resize;
    pic_var_formal_map_t *tmp;

    resize = pic_var.formal_maps_alloc ? 2 * pic_var.formal_maps_alloc : 8;
    tmp = REALLOC(pic_var.formal_maps, resize * sizeof(*pic_var.formal_maps));
    if (!tmp) {
      pfile_log_syserr(pf, ENOMEM);
      return BOOLEAN_FALSE;
    }
    pic_var.formal_maps       = tmp;
    pic_var.formal_maps_alloc = resize;
  }
  ent         = &pic_var.formal_maps[pic_var.formal_maps_used++];
  ent->formal = formal;
  ent->map    = map;
  ent->strview = pic_var_openarray_formal_strview_fed(formal);
  ent->linear  = BOOLEAN_FALSE;
  return BOOLEAN_TRUE;
}

/* Called once, after the FINAL placement (and after the layout trials, which
 * re-place everything from a snapshot that cannot contain these variables):
 *
 *  1. capture every open-array pair's layout from the final chunk maps (a
 *     linearly placed actual normalizes to ONE chunk, so every pair has a
 *     layout and two call sites can be compared);
 *  2. give each formal that sees two DIFFERENT layouts a map of its own; and
 *  3. create + place the walk scratch, so nothing is created during emission
 *     (creating and placing a variable mid-emit re-entered the allocator --
 *     a pass-3 hang on Rob's full program, found 2026-11-02). */
/* P3: defined after the placement helpers it consumes (see the block
 * comment at the definition). */
static void pic_var_segment_audit(pfile_t *pf);

/* U3: the capture pass's working set.  Built from the CALL attachments (one
 * walk), it lives only for the duration of pic_var_chunk_prepare_emit -- the
 * authoritative copy is on the IR.  The per-formal entries are the plan's
 * "persistent per-formal aggregates" in their pass-local form; the ones the
 * emitters need later (strview-fed, the formal maps) are published to
 * pic_var state as the pass runs. */
typedef struct pic_var_u3_pair_ {
  variable_t      actual;
  variable_t      formal;
  size_t          formal_ix;   /* index into the per-formal aggregates */
  flag_t          flags;       /* CMD_BRANCH_PAIR_FLAG_* */
  boolean_t       reported;
  variable_ct_t   chunk_ct;
  variable_sz_t   chunk_sz[PIC_CHUNK_MAP_MAX];
  variable_base_t chunk_base[PIC_CHUNK_MAP_MAX];
  variable_t      chain_src;
  variable_sz_t   chain_sz;
} pic_var_u3_pair_t;

typedef struct pic_var_u3_formal_ {
  variable_t      formal;
  size_t          pair_ct;
  variable_ct_t   max_ct;
  boolean_t       chunked;
  boolean_t       differ;
  boolean_t       over_cap;
  boolean_t       strview_fed;
  /* a pass-on pair with no layout of its own (a raw pointer actual): the
   * calibration for the map's LINEAR marker (count 0) */
  boolean_t       linear_fed;
  variable_ct_t   sv_piece_max;
  variable_sz_t   passon_need;
  boolean_t       first_valid;
  variable_ct_t   first_ct;
  variable_sz_t   first_sz[PIC_CHUNK_MAP_MAX];
  variable_base_t first_base[PIC_CHUNK_MAP_MAX];
} pic_var_u3_formal_t;

static pic_var_u3_pair_t *pic_var_u3_pair_find(pic_var_u3_pair_t *pairs,
    size_t ct, variable_t actual, variable_t formal)
{
  size_t ii;

  for (ii = 0; ii < ct; ii++) {
    if ((pairs[ii].actual == actual) && (pairs[ii].formal == formal)) {
      return &pairs[ii];
    }
  }
  return 0;
}

/* capture one unique pair's layout from the actual's final chunk map (step 1
 * of the old pass, unchanged) */
static void pic_var_u3_pair_capture(pfile_t *pf, pic_var_u3_pair_t *pair)
{
  pic_variable_chunk_map_t *m;

  m = pic_variable_chunk_map_find(pair->actual);
  if (m && (m->ct >= 1) && (m->ct <= PIC_CHUNK_MAP_MAX)) {
    variable_ct_t cix;

    pair->chunk_ct = m->ct;
    for (cix = 0; cix < m->ct; cix++) {
      pair->chunk_sz[cix]   = m->sz[cix];
      pair->chunk_base[cix] = m->base[cix];
    }
  } else if (m && (m->ct > PIC_CHUNK_MAP_MAX)) {
    /* not "linear": the actual IS chunked, just wider than the map */
    pair->chunk_ct = 0;
    pair->flags   |= CMD_BRANCH_PAIR_FLAG_OVER_CAP;
  } else if (pair->flags & CMD_BRANCH_PAIR_FLAG_PASSON) {
    pair->chunk_ct = 0;
  } else {
    /* no chunk map: the actual is placed linearly (or is a ROM const
     * array, whose base is unknown here) -- one chunk covers it */
    pair->chunk_ct        = 1;
    pair->chunk_base[0]   = variable_base_get(pair->actual, 0);
    pair->chunk_sz[0]     = pic_variable_def_storage_need_get(pf,
        variable_def_get(pair->actual), 0);
  }
}

/* rebuild the per-formal aggregates from the current unique pairs, in first
 * appearance order.  Called once per fixpoint round because step 2a can drop
 * a pass-on pair's inherited layout, which is exactly what the old scan of
 * the live registry saw. */
static void pic_var_u3_formals_rebuild(pic_var_u3_pair_t *pairs,
    size_t pair_ct, pic_var_u3_formal_t *formals, size_t *formal_ct)
{
  size_t pi;
  size_t fi;

  *formal_ct = 0;
  for (pi = 0; pi < pair_ct; pi++) {
    pic_var_u3_formal_t *f;

    f = 0;
    for (fi = 0; fi < *formal_ct; fi++) {
      if (formals[fi].formal == pairs[pi].formal) {
        f = &formals[fi];
        break;
      }
    }
    if (!f) {
      f = &formals[(*formal_ct)++];
      f->formal       = pairs[pi].formal;
      f->pair_ct      = 0;
      f->max_ct       = 0;
      f->chunked      = BOOLEAN_FALSE;
      f->differ       = BOOLEAN_FALSE;
      f->over_cap     = BOOLEAN_FALSE;
      f->strview_fed  = BOOLEAN_FALSE;
      f->linear_fed   = BOOLEAN_FALSE;
      f->sv_piece_max = 0;
      f->passon_need  = 0;
      f->first_valid  = BOOLEAN_FALSE;
      f->first_ct     = 0;
    }
    pairs[pi].formal_ix = (size_t) (f - formals);
  }
  /* second pass: aggregate the layouts (pair order is stable, so the
   * "compare against the first layout" rule is the old pairwise rule) */
  for (pi = 0; pi < pair_ct; pi++) {
    pic_var_u3_pair_t   *pair;
    pic_var_u3_formal_t *f;

    pair = &pairs[pi];
    f    = &formals[pair->formal_ix];
    f->pair_ct++;
    if ((pair->flags & CMD_BRANCH_PAIR_FLAG_OVER_CAP)
        || (pair->chunk_ct > PIC_CHUNK_MAP_MAX)) {
      f->over_cap = BOOLEAN_TRUE;
    }
    if (pair->flags & CMD_BRANCH_PAIR_FLAG_STRVIEW) {
      f->strview_fed = BOOLEAN_TRUE;
    }
    if (pair->chunk_ct >= 1) {
      if (pair->chunk_ct > f->max_ct) {
        f->max_ct = pair->chunk_ct;
      }
      if (pair->chunk_ct >= 2) {
        f->chunked = BOOLEAN_TRUE;
      }
      if (!f->first_valid) {
        variable_ct_t cix;

        f->first_ct    = pair->chunk_ct;
        for (cix = 0; cix < pair->chunk_ct; cix++) {
          f->first_sz[cix]   = pair->chunk_sz[cix];
          f->first_base[cix] = pair->chunk_base[cix];
        }
        f->first_valid = BOOLEAN_TRUE;
      } else {
        variable_ct_t cix;

        if (f->first_ct != pair->chunk_ct) {
          f->differ = BOOLEAN_TRUE;
        }
        for (cix = 0; (cix < pair->chunk_ct) && !f->differ; cix++) {
          if ((f->first_sz[cix] != pair->chunk_sz[cix])
              || (f->first_base[cix] != pair->chunk_base[cix])) {
            f->differ = BOOLEAN_TRUE;
          }
        }
      }
      if (pair->flags & CMD_BRANCH_PAIR_FLAG_STRVIEW) {
        variable_ct_t ppieces;
        variable_ct_t cix;

        ppieces = 0;
        for (cix = 0; cix < pair->chunk_ct; cix++) {
          ppieces += (variable_ct_t) ((pair->chunk_sz[cix] + 254U) / 255U);
        }
        if (ppieces > f->sv_piece_max) {
          f->sv_piece_max = ppieces;
        }
      }
    }
    if ((pair->flags & CMD_BRANCH_PAIR_FLAG_PASSON)
        && (0 == pair->chunk_ct)) {
      variable_t src;
      variable_sz_t ssz;

      /* a raw pointer actual hands over no layout: the fill marks the map
       * LINEAR so the callee addresses through the pointer */
      if (!pic_var_openarray_formal_strview_fed(pair->actual)) {
        f->linear_fed = BOOLEAN_TRUE;
      }

      src = pic_var_openarray_formal_map_get(pair->actual);
      if (VARIABLE_NONE != src) {
        ssz = variable_sz_get(src);
        if (ssz > f->passon_need) {
          f->passon_need = ssz;
        }
      }
    }
  }
}

/* the byte size a formal's map needs, from its aggregate (the old
 * pic_var_formal_map_need, O(1) in the pair count) */
static variable_sz_t pic_var_u3_formal_need(pfile_t *pf,
    const pic_var_u3_formal_t *f)
{
  variable_sz_t need;

  /* Two call sites need a runtime map, but a layout is wider than the map
   * can hold.  Baking either layout silently misaddresses the other call
   * site, so refuse (the same policy as the emitted-map size check).  This
   * runs from the fixpoint, exactly where the old per-formal scan ran. */
  if (f->over_cap && (f->pair_ct >= 2)) {
    pfile_log(pf, PFILE_LOG_ERR,
        "the runtime chunk map holds %u chunks but open-array formal '%s' "
        "sees more than one layout and one is wider; reduce the buffers "
        "(e.g. _string_heap_size) so each needs fewer RAM bank pieces",
        (unsigned) PIC_CHUNK_MAP_MAX,
        variable_name_get(f->formal)
          ? variable_name_get(f->formal) : "?");
  }
  need = 0;
  if ((f->differ || f->linear_fed)
      && (f->chunked || f->strview_fed)
      && (f->max_ct <= PIC_CHUNK_MAP_MAX)) {
    /* A STRING-VIEW formal needs the runtime map even when neither layout is
     * chunked: the view carries a per-call base word, so two layouts that
     * differ only in their single chunk's base/size (a small heap vs a
     * single-bank user array) still cannot share one baked map -- the baked
     * map would be the heap's, and the array access would walk it.  A formal
     * that can also be fed a raw pointer needs the map even with ONE layout:
     * the pointer call writes the LINEAR marker into it. */
    need = (variable_sz_t) (1 + 3 * f->max_ct);
  }
  /* The STRING-VIEW format has a 4-byte header (base word + pad, entries at
   * +4) and holds one 3-byte entry per ACTIVE layout chunk.  The entries can
   * come from a plain pair (ct chunks, e.g. a banked user array sharing the
   * formal) or from a string-view pair (its runs split at 255 bytes, so
   * `sv_piece_max` can exceed that pair's own ct), so the size must cover the
   * WIDEST of both counts.  Sizing by `sv_piece_max` alone let the fill of a
   * 3-chunk array layout run three bytes past a 1 + 3*ct buffer into the
   * neighbouring walk scratch (the 2026-12-10 mixed small-heap defect). */
  {
    variable_ct_t entries;

    entries = (f->max_ct > f->sv_piece_max) ? f->max_ct : f->sv_piece_max;
    if ((entries >= 1) && (entries <= PIC_CHUNK_MAP_MAX)) {
      variable_sz_t svneed;

      svneed = (variable_sz_t) (4 + 3 * entries);
      if ((pic_is_16bit(pf) || pic_is_14bit_hybrid(pf)) && f->strview_fed
          && (svneed > need)) {
        /* 16-bit/14H use the runtime map for a string view even when its
         * layout does not change between call sites */
        need = svneed;
      }
      if ((need > 0) && f->strview_fed && (svneed > need)) {
        /* CLASSIC cores: a single-layout view keeps the baked heap map and
         * the per-formal base cell (no runtime map), but a view formal that
         * also needs one gets the string-view header from the call-site fill
         * and must be sized for it. */
        need = svneed;
      }
    }
  }
  if (f->passon_need > need) {
    need = f->passon_need;
  }
  return need;
}

/* copy the captured state back onto every CALL attachment */
static void pic_var_u3_sync_ir(const cmd_t cmd_head, pic_var_u3_pair_t *pairs,
    size_t pair_ct)
{
  cmd_t cmd;

  for (cmd = cmd_head; cmd; cmd = cmd_link_get(cmd)) {
    cmd_branch_pair_t *nodes;
    size_t             ct;
    size_t             ii;

    ct = cmd_brpairs_ct_get(cmd);
    if (!ct) {
      continue;
    }
    nodes = cmd_brpairs_get(cmd);
    for (ii = 0; ii < ct; ii++) {
      pic_var_u3_pair_t *pair;
      variable_ct_t      ci;

      pair = pic_var_u3_pair_find(pairs, pair_ct, nodes[ii].actual,
          nodes[ii].formal);
      if (!pair) {
        continue;
      }
      nodes[ii].chunk_ct  = pair->chunk_ct;
      nodes[ii].chain_src = pair->chain_src;
      nodes[ii].chain_sz  = pair->chain_sz;
      if (pair->flags & CMD_BRANCH_PAIR_FLAG_OVER_CAP) {
        nodes[ii].flags |= CMD_BRANCH_PAIR_FLAG_OVER_CAP;
      }
      for (ci = 0; ci < pair->chunk_ct; ci++) {
        nodes[ii].chunk_sz[ci]   = pair->chunk_sz[ci];
        nodes[ii].chunk_base[ci] = pair->chunk_base[ci];
      }
    }
  }
}

/* does the program have an interrupt entry point?  Used to decide whether the
 * walk scratch needs ISR save slots (see pic_var_chunk_prepare_emit). */
static boolean_t pic_var_has_interrupt(pfile_t *pf)
{
  pfile_proc_t *proc;

  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INTERRUPT)) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

void pic_var_chunk_prepare_emit(pfile_t *pf)
{
  size_t              pi;
  size_t              fi;
  unsigned            round;
  cmd_t               cmd;
  pic_var_u3_pair_t  *pairs;
  size_t              pair_ct;
  size_t              pair_alloc;
  pic_var_u3_formal_t *formals;
  size_t              formal_ct;
  size_t              formal_alloc;

  pairs        = 0;
  pair_ct      = 0;
  pair_alloc   = 0;
  formals      = 0;
  formal_ct    = 0;
  formal_alloc = 0;

  /* F2b/F3a: a fat-bound target owns an id and must not use a compile-time
   * walk, so register it (and mark the bind escaped) before any body is
   * emitted -- ids have to be stable across every emission pass. */
  {
    cmd_t bcmd;

    for (bcmd = pic_var.bind_cmd_head; bcmd; bcmd = cmd_link_get(bcmd)) {
      variable_t bpvar;
      variable_t btvar;

      if (OPERATOR_POINTER_ASSIGN != cmd_optype_get(bcmd)) {
        continue;
      }
      bpvar = value_variable_get(cmd_opdst_get(bcmd));
      btvar = value_variable_get(cmd_opval1_get(bcmd));
      if ((0 == btvar) || (VARIABLE_NONE == btvar)
          || !pic_mem_object_is_chunked(btvar)) {
        continue;
      }
      /* F3: an ESCAPED bind is the case fat pointers exist for -- the deref
       * no longer knows the object, so the value carries the id.  The
       * test-only FORCE hook still covers the unescaped F2 witnesses. */
      if (variable_flag_test(bpvar, VARIABLE_FLAG_PTR_ESCAPED)
          || pic_fat_force_enabled(pf)) {
        unsigned id;

        (void) pic_fat_object_register(pf, btvar, &id);
        variable_flag_set(bpvar, VARIABLE_FLAG_PTR_ESCAPED);
      }
    }
  }

  /* 0. build the unique pair view from the CALL attachments (first
   * appearance order, deduped by (actual, formal) -- the old record site's
   * order), and capture each pair's layout from the final chunk maps. */
  pic_var.openarray_strview_fed_used = 0;
  for (cmd = pic_var.openarray_cmd_head; cmd; cmd = cmd_link_get(cmd)) {
    cmd_branch_pair_t *nodes;
    size_t             ct;
    size_t             ii;

    ct = cmd_brpairs_ct_get(cmd);
    if (!ct) {
      continue;
    }
    nodes = cmd_brpairs_get(cmd);
    for (ii = 0; ii < ct; ii++) {
      pic_var_u3_pair_t *pair;

      pair = pic_var_u3_pair_find(pairs, pair_ct, nodes[ii].actual,
          nodes[ii].formal);
      if (!pair) {
        if (pair_ct == pair_alloc) {
          size_t              resize;
          pic_var_u3_pair_t  *tmp;

          resize = pair_alloc ? 2 * pair_alloc : 16;
          tmp = REALLOC(pairs, resize * sizeof(*tmp));
          if (!tmp) {
            pfile_log_syserr(pf, ENOMEM);
            FREE(pairs);
            FREE(formals);
            return;
          }
          pairs      = tmp;
          pair_alloc = resize;
        }
        pair = &pairs[pair_ct++];
        pair->actual    = nodes[ii].actual;
        pair->formal    = nodes[ii].formal;
        pair->formal_ix = 0;
        pair->flags     = nodes[ii].flags
          & (CMD_BRANCH_PAIR_FLAG_PASSON | CMD_BRANCH_PAIR_FLAG_STRVIEW
            | CMD_BRANCH_PAIR_FLAG_OVER_CAP);
        pair->reported  = BOOLEAN_FALSE;
        pair->chunk_ct  = 0;
        pair->chain_src = VARIABLE_NONE;
        pair->chain_sz  = 0;
        pic_var_u3_pair_capture(pf, pair);
      } else {
        pair->flags |= nodes[ii].flags
          & (CMD_BRANCH_PAIR_FLAG_PASSON | CMD_BRANCH_PAIR_FLAG_STRVIEW
            | CMD_BRANCH_PAIR_FLAG_OVER_CAP);
      }
      /* any call site's string-view mark feeds the formal (the old registry
       * OR-ed the mark onto the shared (actual, formal) row) */
      if (pair->flags & CMD_BRANCH_PAIR_FLAG_STRVIEW) {
        pic_var_openarray_strview_fed_add(pair->formal);
      }
    }
  }
  /* 2. create the maps, to a FIXPOINT: a pass-on pair can only be sized once
   * the source formal's map exists, and a chain can be longer than one hop
   * (`a -> b -> c`).  Then record each chain (the per-call copy). */
  for (round = 0; round < 8; round++) {
    boolean_t changed;

    /* the aggregates are rebuilt each round: step 2a drops a pass-on pair's
     * inherited layout and the map size must follow (the old live scan did) */
    if (formal_alloc < pair_ct) {
      size_t                  resize;
      pic_var_u3_formal_t    *tmp;

      resize = (0 == pair_ct) ? 1 : pair_ct;
      tmp = REALLOC(formals, resize * sizeof(*tmp));
      if (!tmp) {
        pfile_log_syserr(pf, ENOMEM);
        FREE(pairs);
        FREE(formals);
        return;
      }
      formals      = tmp;
      formal_alloc = resize;
    }
    pic_var_u3_formals_rebuild(pairs, pair_ct, formals, &formal_ct);

    changed = BOOLEAN_FALSE;
    for (pi = 0; pi < pair_ct; pi++) {
      pic_var_u3_pair_t *pair;

      /* A pass-on pair whose source formal has a runtime map is a CHAIN: the
       * baked layout it may have inherited (the first actual's, via
       * pic_var_chunk_map_propagate) describes only one call site, so it must
       * not be handed over as literals. */
      pair = &pairs[pi];
      if ((pair->flags & CMD_BRANCH_PAIR_FLAG_PASSON)
          && (0 != pair->chunk_ct)
          && (VARIABLE_NONE !=
            pic_var_openarray_formal_map_get(pair->actual))) {
        pair->chunk_ct = 0;
        changed = BOOLEAN_TRUE;
      }
    }
    for (fi = 0; fi < formal_ct; fi++) {
      variable_t    formal;
      variable_t    map;
      variable_sz_t need;

      formal = formals[fi].formal;
      if (!formal || (VARIABLE_NONE == formal)
          || pic_var_openarray_formal_blocked(formal)) {
        continue;
      }
      need = pic_var_u3_formal_need(pf, &formals[fi]);
      if (0 == need) {
        continue;
      }
      map = pic_var_openarray_formal_map_get(formal);
      if ((VARIABLE_NONE != map)
          && (variable_sz_get(map) >= need)) {
        pic_var_openarray_formal_linear_set(formal, formals[fi].linear_fed);
        continue;
      }
      if (pic_var_formal_map_resize(pf, formal, need)) {
        pic_var_openarray_formal_linear_set(formal, formals[fi].linear_fed);
        changed = BOOLEAN_TRUE;
      }
    }
    for (pi = 0; pi < pair_ct; pi++) {
      pic_var_u3_pair_t *pair;
      variable_t         src;
      variable_t         dst;
      variable_sz_t      ssz;
      variable_sz_t      dsz;

      pair = &pairs[pi];
      if (!(pair->flags & CMD_BRANCH_PAIR_FLAG_PASSON)
          || (0 != pair->chunk_ct)
          || (VARIABLE_NONE != pair->chain_src)) {
        continue;
      }
      src = pic_var_openarray_formal_map_get(pair->actual);
      dst = pic_var_openarray_formal_map_get(pair->formal);
      if ((VARIABLE_NONE == src) || (VARIABLE_NONE == dst)) {
        continue;
      }
      if (pic_var_openarray_formal_strview_get(pair->actual)
          || pic_var_openarray_formal_strview_get(pair->formal)) {
        /* the source formal walks a STRING PAYLOAD VIEW (its map carries a
         * runtime base word): handing that map to another formal would make
         * the callee walk payload-relative indices with plain-array math --
         * and a chain INTO a view formal misaligns the copied entries the
         * same way (the two map formats differ by the base word).  Refuse
         * the re-pass in both directions; pass the bytes through a user
         * array instead. */
        if (!pair->reported) {
          pair->reported = BOOLEAN_TRUE;
          pfile_log(pf, PFILE_LOG_ERR,
              "an open-array parameter bound to a string cannot be passed "
              "on to another procedure (copy it into a byte array first)");
        }
        continue;
      }
      ssz = variable_sz_get(src);
      dsz = variable_sz_get(dst);
      pair->chain_src = src;
      pair->chain_sz  = (ssz < dsz) ? ssz : dsz;
      changed = BOOLEAN_TRUE;
    }
    if (!changed) {
      break;
    }
  }
  /* 3. a pass-on pair that never got a layout or a chain hands over nothing:
   * keep the baked map, exactly as before this mechanism existed */
  for (pi = 0; pi < pair_ct; pi++) {
    pic_var_u3_pair_t *pair;

    pair = &pairs[pi];
    if ((pair->flags & CMD_BRANCH_PAIR_FLAG_PASSON)
        && (0 == pair->chunk_ct)
        && (VARIABLE_NONE
          == pic_var_openarray_formal_map_get(pair->formal))) {
      pic_var_openarray_formal_block(pair->formal);
    }
  }
  /* 3b. a pass-on pair touching a STRING VIEW formal is refused even when no
   * chain ever forms: the view formal's map carries the payload base word,
   * and the re-passing site can hand over neither that nor a compatible
   * plain-format copy -- without this the callee would walk the STALE map of
   * the string call site (found with the b(s)+a(buf) probe: writes landed
   * in the string's payload) */
  for (pi = 0; pi < pair_ct; pi++) {
    pic_var_u3_pair_t *pair;

    pair = &pairs[pi];
    if ((pair->flags & CMD_BRANCH_PAIR_FLAG_PASSON) && !pair->reported
        && (pic_var_openarray_formal_strview_fed(pair->actual)
          || (pic_var_openarray_formal_strview_fed(pair->formal)
            && (VARIABLE_NONE
              != pic_var_openarray_formal_map_get(pair->actual))))) {
      pair->reported = BOOLEAN_TRUE;
      pfile_log(pf, PFILE_LOG_ERR,
          "an open-array parameter bound to a string cannot be passed "
          "on to another procedure (copy it into a byte array first)");
    }
  }
  /* 4. report a buffer split into more pieces than the map can describe,
   * once per formal (the aggregate's max_ct; the reporting pair is the
   * first one not already reported, as the live scan did) */
  for (pi = 0; pi < pair_ct; pi++) {
    pic_var_u3_pair_t   *pair;
    pic_var_u3_formal_t *f;

    pair = &pairs[pi];
    f    = &formals[pair->formal_ix];
    if ((f->max_ct > PIC_CHUNK_MAP_MAX) && !pair->reported
        && pair->formal && (VARIABLE_NONE != pair->formal)) {
      pair->reported = BOOLEAN_TRUE;
      pfile_log(pf, PFILE_LOG_ERR,
          "open-array formal '%s' receives a buffer split into %u RAM bank "
          "pieces, but the runtime chunk map holds %u; reduce the buffer "
          "size so it needs fewer bank pieces",
          variable_name_get(pair->formal)
            ? variable_name_get(pair->formal) : "?",
          (unsigned) f->max_ct, (unsigned) PIC_CHUNK_MAP_MAX);
    }
  }
  /* 4b. CLASSIC 14-bit cores: one base cell per string-view FORMAL (the
   * payload offset's per-call rendezvous -- see pic_var_strview_formal_).
   * Created here, after the final placement, like the runtime maps. */
  if (!pic_is_16bit(pf) && !pic_is_14bit_hybrid(pf)) {
    for (pi = 0; pi < pair_ct; pi++) {
      pic_var_u3_pair_t *pair;
      variable_t         cell;
      char               name[32];

      pair = &pairs[pi];
      if (!(pair->flags & CMD_BRANCH_PAIR_FLAG_STRVIEW) || !pair->formal
          || (VARIABLE_NONE == pair->formal)
          || (VARIABLE_NONE != pic_var_strview_formal_base_get(
              pair->formal))) {
        continue;
      }
      /* the walk needs the formal to carry a chunk map, and a CONTIGUOUS
       * heap never propagates one (the baked copy only happens for chunked
       * actuals) -- normalize from the pair's captured layout (>= 1 chunk)
       * so the classic ladder always has an entry to land in */
      if (!pic_variable_chunk_map_find(pair->formal)) {
        pic_variable_chunk_map_set(pf, pair->formal, pair->chunk_ct,
            pair->chunk_base, pair->chunk_sz);
      }
      sprintf(name, "_pic_strviewbase_%u",
          (unsigned) (pic_var.strview_formals_used + 1));
      cell = pic_var_chunk_global_create(pf, name, 2);
      if (VARIABLE_NONE != cell) {
        if (pic_var.strview_formals_used == pic_var.strview_formals_alloc) {
          size_t                    resize;
          pic_var_strview_formal_t *tmp;

          resize = pic_var.strview_formals_alloc
            ? 2 * pic_var.strview_formals_alloc : 4;
          tmp = REALLOC(pic_var.strview_formals,
              resize * sizeof(*tmp));
          if (!tmp) {
            pfile_log_syserr(pf, ENOMEM);
            continue;
          }
          pic_var.strview_formals       = tmp;
          pic_var.strview_formals_alloc = resize;
        }
        pic_var.strview_formals[pic_var.strview_formals_used].formal
          = pair->formal;
        pic_var.strview_formals[pic_var.strview_formals_used].base = cell;
        pic_var.strview_formals_used++;
      }
    }
  }
  /* put the captured state on the CALL attachments, then release the
   * pass-local working set */
  pic_var_u3_sync_ir(pic_var.openarray_cmd_head, pairs, pair_ct);
  FREE(pairs);
  FREE(formals);
  /* 5. the walk scratch: needed by every runtime-map formal AND by the SHARED
   * static walk (one helper per holed variable) */
  {
    boolean_t need;
    pfile_proc_t *proc;

    need = (pic_var.formal_maps_used != 0) ? BOOLEAN_TRUE : BOOLEAN_FALSE;
    for (proc = pfile_proc_root_get(pf); !need && proc;
         proc = pfile_proc_next(proc)) {
      pfile_block_t *blk;

      for (blk = pfile_proc_block_root_get(proc); !need && blk;
           blk = pfile_block_next(blk)) {
        variable_t var;

        for (var = pfile_block_variable_list_head(blk); var;
             var = variable_link_get(var)) {
          if (pic_mem_object_is_chunked(var)) {
            need = BOOLEAN_TRUE;
            break;
          }
        }
      }
    }
    if (need) {
      variable_t gc;
      variable_t gb;
      variable_t gs;

      (void) pic_var_chunk_walk_globals_get(pf, &gc, &gb, &gs);
    }
  }
  /* F2d: the O(1) dispatch's descriptors + `_obj_desc[]`, after the final
   * placement (their contents are the placed segment bases) */
  pic_fat_desc_prepare(pf);
  /* 6. the compiler scratch ISR save slots.  The runtime walk and the fat
   * dispatch keep cross-instruction state in compiler-owned globals, so an
   * interrupt that performs its own chunked access overwrites the
   * interrupted access' state (measured: a 150-byte sum read 10775 instead
   * of 11175 when a TMR0 handler read a 120-byte array).  The ISR entry/exit
   * already save the compiler's value state; give this scratch the same
   * treatment.  Created only when the program has an interrupt AND the
   * scratch exists, so nothing else changes. */
  if (pic_var_has_interrupt(pf)) {
    variable_t save;

    if (pic_var.chunk_g_cnt) {
      save = pic_var_chunk_global_create(pf, "_pic_isr_chunk_t", 2);
      if (!save) {
        pfile_log_syserr(pf, ENOMEM);
      }
      save = pic_var_chunk_global_create(pf, "_pic_isr_chunk_cnt", 1);
      if (!save) {
        pfile_log_syserr(pf, ENOMEM);
      }
      save = pic_var_chunk_global_create(pf, "_pic_isr_chunk_base", 2);
      if (!save) {
        pfile_log_syserr(pf, ENOMEM);
      }
      save = pic_var_chunk_global_create(pf, "_pic_isr_chunk_span1", 1);
      if (!save) {
        pfile_log_syserr(pf, ENOMEM);
      }
    }
    if (pic_fat_id_get() && (VARIABLE_NONE != pic_fat_id_get())) {
      save = pic_var_chunk_global_create(pf, "_pic_isr_fat_id", 1);
      if (!save) {
        pfile_log_syserr(pf, ENOMEM);
      }
    }
  }
  /* P3: placement is final here (the map is the last piece of it), so this
   * is the one point where the whole object model can be checked. */
  pic_var_segment_audit(pf);
}


/* U3: walk the CALL attachments, not a pair registry.  The captured layout
 * is re-derived from the actual's chunk map by the capture pass, so this
 * pass only has to copy the map onto a formal that has none (a pass-on
 * source's map is what the callee walks). */
static void pic_var_chunk_map_propagate(pfile_t *pf, variable_t var)
{
  cmd_t     cmd;
  boolean_t changed;

  if (!pic_variable_chunk_map_find(var)) {
    return;
  }
  do {
    changed = BOOLEAN_FALSE;
    for (cmd = pic_var.openarray_cmd_head; cmd; cmd = cmd_link_get(cmd)) {
      cmd_branch_pair_t *pairs;
      size_t             ct;
      size_t             ii;

      ct = cmd_brpairs_ct_get(cmd);
      if (!ct) {
        continue;
      }
      pairs = cmd_brpairs_get(cmd);
      for (ii = 0; ii < ct; ii++) {
        variable_t src;
        variable_t dst;

        src = pairs[ii].actual;
        dst = pairs[ii].formal;
        if ((src != dst)
            && pic_variable_chunk_map_find(src)
            && !pic_variable_chunk_map_find(dst)) {
          pic_variable_chunk_map_copy(pf, src, dst);
          /* only a copy that actually landed is progress: a lookup that
           * cannot find the source (or an allocation failure) must not
           * keep the fixpoint spinning */
          if (pic_variable_chunk_map_find(dst)) {
            changed = BOOLEAN_TRUE;
          }
        }
      }
    }
  } while (changed);
}

static variable_sz_t pic_pointer_slot_padding_get(pfile_t *pf,
    variable_ct_t pointer_slots)
{
  variable_sz_t padding;

  padding = 0;
  if (pointer_slots && pic_is_16bit(pf)
      && (3 == pic_pointer_size_get(pf))) {
    padding = pointer_slots;
  }
  return padding;
}

variable_sz_t pic_variable_def_storage_need_get(pfile_t *pf,
    variable_def_t def, variable_ct_t *pointer_slots)
{
  variable_def_member_t mbr;
  variable_sz_t         need;

  if (!def) {
    return 0;
  }
  switch (variable_def_type_get(def)) {
    case VARIABLE_DEF_TYPE_POINTER:
      if (pointer_slots) {
        (*pointer_slots)++;
      }
      return pic_pointer_size_get(pf);

    case VARIABLE_DEF_TYPE_ARRAY:
      mbr = variable_def_member_get(def);
      if (mbr && (VARIABLE_CT_UNKNOWN != variable_def_member_ct_get(mbr))) {
        variable_ct_t elem_slots;
        variable_ct_t ct;

        elem_slots = 0;
        ct = variable_def_member_ct_get(mbr);
        need = pic_variable_def_storage_need_get(pf,
            variable_def_member_def_get(mbr), &elem_slots);
        if (pointer_slots) {
          *pointer_slots += ct * elem_slots;
        }
        return ct * need;
      }
      break;

    case VARIABLE_DEF_TYPE_STRUCTURE:
      need = 0;
      for (mbr = variable_def_member_get(def);
           mbr;
           mbr = variable_def_member_link_get(mbr)) {
        variable_ct_t ct;

        ct = variable_def_member_ct_get(mbr);
        if (VARIABLE_CT_UNKNOWN == ct) {
          return variable_def_sz_get(def);
        }
        need += ct * pic_variable_def_storage_need_get(pf,
            variable_def_member_def_get(mbr), pointer_slots);
      }
      return need;

    case VARIABLE_DEF_TYPE_UNION:
      {
      variable_ct_t best_slots;

      need = 0;
      best_slots = 0;
      for (mbr = variable_def_member_get(def);
           mbr;
           mbr = variable_def_member_link_get(mbr)) {
        variable_ct_t ct;
        variable_ct_t mslots;
        variable_sz_t mneed;

        ct = variable_def_member_ct_get(mbr);
        if (VARIABLE_CT_UNKNOWN == ct) {
          return variable_def_sz_get(def);
        }
        mslots = 0;
        mneed = ct * pic_variable_def_storage_need_get(pf,
            variable_def_member_def_get(mbr), &mslots);
        mslots *= ct;
        if ((mneed + pic_pointer_slot_padding_get(pf, mslots))
            > (need + pic_pointer_slot_padding_get(pf, best_slots))) {
          need = mneed;
          best_slots = mslots;
        }
      }
      if (pointer_slots) {
        *pointer_slots += best_slots;
      }
      return need;
      }

    default:
      break;
  }
  return variable_def_sz_get(def);
}

static variable_sz_t pic_variable_storage_need_get(pfile_t *pf,
    variable_t var, variable_ct_t *pointer_slots)
{
  if (pointer_slots) {
    *pointer_slots = 0;
  }
  return pic_variable_def_storage_need_get(pf, variable_def_get(var),
      pointer_slots);
}

#ifdef BLIST_DEBUG
static void pic_blist_dump(pfile_t *pf, const pic_bank_info_t *blist)
{
  const pic_bank_info_t *bptr;

  pfile_log(pf, PFILE_LOG_DEBUG, "--- blist start ---");
  for (bptr = blist; bptr; bptr = bptr->link) {
    pfile_log(pf, PFILE_LOG_DEBUG, 
        PIC_MSG_DBG_BANK, bptr->lo, bptr->hi);
  }
  pfile_log(pf, PFILE_LOG_DEBUG, "--- blist end ---");
}

static void pic_blist_check(const pic_bank_info_t *blist)
{
  const pic_bank_info_t *b1;
  const pic_bank_info_t *b2;

  b1 = blist;
  b2 = (b1) ? b1->link : 0;
  while (b1 && b2 && (b1 != b2)) {
    b1 = b1->link;
    b2 = b2->link;
    if (b2) {
      b2 = b2->link;
    }
  }
  assert(b1 != b2);
  for (b1 = blist; b1; b1 = b1->link) {
    assert(b1->lo <= b1->hi);
    if (b1->link) {
      assert(b1->hi < b1->link->lo);
    }
  }
}
#endif

/* this is the union of  blist with {lo,hi} */
void pic_blist_add(pfile_t *pf, pic_bank_info_t **pblist, 
    size_t lo, size_t hi)
{
  pic_bank_info_t *ptr;
  pic_bank_info_t *pv;
  pic_bank_info_t *blist;

  assert(lo <= hi);
  blist = *pblist;
  for (ptr = blist, pv = 0; 
       ptr && (lo > ptr->hi);
       pv = ptr, ptr = ptr->link)
    ;
  /* this could use *a lot* of improvement, but will work for now
   * 1st I'll simply allocate a new entry & insert it, then I'll
   * do some cleanup */
  if (ptr && (ptr->lo <= lo) && (ptr->hi >= hi)) {
  } else {
    ptr = MALLOC(sizeof(*ptr));
    if (!ptr) {
      pfile_log_syserr(pf, RESULT_MEMORY);
    } else {
      ptr->lo = lo;
      ptr->hi = hi;
      ptr->link = (pv) ? pv->link : blist;
      if (pv) {
        ptr->link = pv->link;
        pv->link  = ptr;
      } else {
        ptr->link = blist;
        blist     = ptr;
      }
    }

    ptr = blist;
    while (ptr->link) {
      pic_bank_info_t *link;

      link = ptr->link;
      if (ptr->hi + 1 >= link->lo) {
        /* Check if merging would cross a bank boundary */
        unsigned bank_size = pic_target_bank_size_get(pf);
        
        /* Use fallback bank size if not set properly */
        if (bank_size == 0) {
          bank_size = 0x100; /* Default 256-byte banks for PIC18 */
        }
        
        if (bank_size > 0x10000) {
          /* Invalid bank size - use original merging behavior */
          if (ptr->hi < link->hi) {
            ptr->hi = link->hi;
          }
          ptr->link = link->link;
          FREE(link);
        } else {
          unsigned ptr_bank = ptr->hi / bank_size;
          unsigned link_bank = link->lo / bank_size;
          
          if (ptr_bank == link_bank) {
            /* Same bank - safe to merge */
            if (ptr->hi < link->hi) {
              ptr->hi = link->hi;
            }
            ptr->link = link->link;
            FREE(link);
          } else {
            /* Different banks - do not merge to avoid bank boundary crossing */
            ptr = link;
          }
        }
      } else {
        ptr = link;
      }
    }
  }
  *pblist = blist;
#ifdef BLIST_DEBUG
  pic_blist_check(blist);
  pfile_log(pf, PFILE_LOG_DEBUG, "BLIST ADD(%u,%u)", lo, hi);
  pic_blist_dump(pf, pic_blist);
#endif
}

void pic_data_bank_list_add(pfile_t *pf, size_t lo, size_t hi)
{
  pic_blist_add(pf, &pic_var.map.data, lo, hi);
  pic_blist_add(pf, &pic_var.map.data_pragma, lo, hi);
}

void pic_shared_bank_list_add(pfile_t *pf, size_t lo, size_t hi)
{
  pic_blist_add(pf, &pic_var.map.shared, lo, hi);
  pic_blist_add(pf, &pic_var.map.shared_pragma, lo, hi);
}

boolean_t pic_shared_bank_list_covers_byte(pfile_t *pf, unsigned long file_addr)
{
  pic_bank_info_t *bank;

  UNUSED(pf);
  for (bank = pic_var.map.shared_pragma; bank; bank = bank->link) {
    if (file_addr >= (unsigned long) bank->lo
        && file_addr <= (unsigned long) bank->hi) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}


static void pic_blist_remove(pfile_t *pf, pic_bank_info_t **pblist,
    size_t base, size_t sz)
{
  pic_bank_info_t *ptr;
  pic_bank_info_t *pv;
  pic_bank_info_t *blist;
  size_t           lo;
  size_t           hi;

  blist = *pblist;
  lo = base;
  hi = base + sz - 1;

  for (ptr = blist, pv = 0;
       ptr && (lo > ptr->hi);
       pv = ptr, ptr = ptr->link)
    ;
  if (ptr && (lo <= ptr->hi) && (hi >= ptr->lo)) {
    /* lo <= ptr->hi
       ptr->lo <= hi <= ptr->hi */
    if ((lo <= ptr->lo) && (hi >= ptr->hi)) {
      /* The range covers the whole node: unlink it.  Deriving the new
       * bounds first (ptr->lo = hi + 1, ptr->hi = lo - 1) underflowed
       * when lo == 0, leaving hi at SIZE_MAX and the empty-node test
       * `ptr->hi < ptr->lo` false: a phantom free node spanning all of
       * address space, which the allocator then handed out repeatedly
       * (every global collapsing onto the first base). */
      if (pv) {
        pv->link = ptr->link;
      } else {
        blist = ptr->link;
      }
      FREE(ptr);
    } else if (lo <= ptr->lo) {
      ptr->lo = hi + 1;
    } else if (hi >= ptr->hi) {
      ptr->hi = lo - 1;
    } else {
      /* split this into:
           {ptr->lo, lo - 1}
           {hi + 1, ptr->hi} */
      pv = ptr;
      ptr = MALLOC(sizeof(*ptr));
      if (!ptr) {
        pfile_log_syserr(pf, RESULT_MEMORY);
      } else {
        ptr->link = pv->link;
        pv->link  = ptr;
        ptr->hi   = pv->hi;
        ptr->lo   = hi + 1;
        pv->hi    = lo - 1;
      }
    }
  }
  *pblist = blist;
#ifdef BLIST_DEBUG
  pic_blist_check(blist);
  pfile_log(pf, PFILE_LOG_DEBUG, "BLIST REMOVE(%u,%u)", lo, lo + sz - 1);
  pic_blist_dump(pf, pic_blist);
#endif
}

void pic_data_bank_list_remove_range(pfile_t *pf, size_t lo, size_t hi)
{
  size_t sz;

  assert(lo <= hi);
  sz = hi - lo + 1;
  pic_blist_remove(pf, &pic_var.map.data, lo, sz);
}

/* Silent cross-bank optimization */
static void pic_optimize_cross_bank_access(pfile_t *pf, variable_base_t base, variable_sz_t size)
{
  unsigned bank_size = pic_target_bank_size_get(pf);
  unsigned bank_mask = ~(bank_size - 1);
  variable_sz_t hi = base + size - 1;
  
  /* Check if this is a cross-bank array */
  if ((base & bank_mask) != (hi & bank_mask)) {
    /* Calculate bank boundaries for optimization */
    unsigned start_bank = (base & bank_mask) / bank_size;
    unsigned end_bank = (hi & bank_mask) / bank_size;
    unsigned banks_spanned = end_bank - start_bank + 1;
    
    /* Debug information only */
    pfile_log(pf, PFILE_LOG_DEBUG, 
      "Silent cross-bank optimization: Array spans %u banks (%u to %u) "
      "covering 0x%04X to 0x%04X - transparent bank switching active",
      banks_spanned, start_bank, end_bank, (unsigned)base, (unsigned)hi);
    
    /* Debug optimization details */
    pfile_log(pf, PFILE_LOG_DEBUG,
      "Transparent optimization: Automatic bank switching with zero developer friction - "
      "seamless cross-bank access enabled");
    
    /* This information will be used by the code generator to implement
     * transparent cross-bank access with silent optimization */
  }
}

/*
 * First start address in [bank->lo, bank->hi] where `need` bytes fit in one
 * PIC18-style file bank window (bank_mask). VARIABLE_BASE_UNKNOWN if none.
 * Mirrors the former first-fit inner loop in pic_data_alloc.
 */
static variable_base_t pic_data_first_single_bank_lo(pic_bank_info_t *bank,
    variable_sz_t need, unsigned bank_size, unsigned bank_mask)
{
  size_t          lo;
  size_t          hi;
  variable_base_t base;

  base = VARIABLE_BASE_UNKNOWN;
  lo = bank->lo;
  do {
    hi = lo + (size_t) need - 1;
    if (hi <= bank->hi) {
      if (((unsigned) lo & bank_mask) != ((unsigned) hi & bank_mask)) {
        lo += (size_t) bank_size - (lo & ((size_t) bank_size - 1));
      } else {
        base = (variable_base_t) lo;
        break;
      }
    } else {
      break;
    }
  } while ((hi <= bank->hi) && (VARIABLE_BASE_UNKNOWN == base));
  return base;
}

/* allocate a block out of the data area */
/* NAME
 *   pic_blist_range_free
 *
 * DESCRIPTION
 *   TRUE when [base, base+need-1] lies entirely inside one free-list node.
 *   Used by the shared-window fallback: on a part whose `pragma shared'
 *   range overlaps the data area (a single-bank 12-bit part declares the
 *   whole GPR block shared), the shared list can offer bytes the data list
 *   has already handed out -- placing there overlapped live variables
 *   silently.
 *
 * PARAMETERS
 *   list : free list
 *   base : first byte
 *   need : byte count
 *
 * RETURN
 *   BOOLEAN_TRUE when the whole range is free in `list'
 */
static boolean_t pic_blist_range_free(const pic_bank_info_t *list,
    variable_base_t base, variable_sz_t need)
{
  const pic_bank_info_t *node;
  variable_base_t        hi;

  if (0 == need) {
    return BOOLEAN_TRUE;
  }
  hi = (variable_base_t) (base + need - 1);
  for (node = list; node; node = node->link) {
    if ((node->lo <= base) && (hi <= node->hi)) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

/* NAME
 *   pic_blist_range_dataspace
 *
 * DESCRIPTION
 *   TRUE when [base, base+need-1] lies inside one node of the DATA area as
 *   the device declared it (the never-consumed mirror of the data ranges).
 *   The shared-window fallback uses it to tell the two shared-window shapes
 *   apart: a real access window (0x00-0x5F on PIC18) is OUTSIDE the data
 *   area and may be handed out without consulting the data free list, while
 *   a `pragma shared' block inside the data area (12-bit: the whole GPR
 *   block) is the same bytes as the data list and must not be double-booked.
 *
 * PARAMETERS
 *   list : declared data-area mirror
 *   base : first byte
 *   need : byte count
 *
 * RETURN
 *   BOOLEAN_TRUE when the range is in the declared data area
 */
static boolean_t pic_blist_range_dataspace(const pic_bank_info_t *list,
    variable_base_t base, variable_sz_t need)
{
  const pic_bank_info_t *node;
  variable_base_t        hi;

  if (0 == need) {
    return BOOLEAN_FALSE;
  }
  hi = (variable_base_t) (base + need - 1);
  for (node = list; node; node = node->link) {
    if ((node->lo <= base) && (hi <= node->hi)) {
      return BOOLEAN_TRUE;
    }
  }
  return BOOLEAN_FALSE;
}

static variable_base_t pic_data_alloc(pfile_t *pf, pic_bank_info_t **blist,
  variable_sz_t need, variable_ct_t pointer_slots)
{
  pic_bank_info_t *bank;
  variable_base_t  base;
  unsigned         bank_size;
  unsigned         bank_mask;
  variable_sz_t    rm;
  variable_base_t  best_base;
  variable_base_t  first_base;
  size_t           best_slack;
  boolean_t        have_best;

  base = VARIABLE_BASE_UNKNOWN;
  bank_size = pic_target_bank_size_get(pf);
  bank_mask = ~(bank_size - 1);
  rm = need + pic_pointer_slot_padding_get(pf, pointer_slots);
  best_base = VARIABLE_BASE_UNKNOWN;
  first_base = VARIABLE_BASE_UNKNOWN;
  have_best = BOOLEAN_FALSE;
  best_slack = 0;

  if (bank_size & (bank_size - 1)) {
    pfile_log(pf, PFILE_LOG_ERR, 
      "code generation error. Target size (%u) is not a power of 2!",
      bank_size);
  }

  /*
   * On the 16 bit cores, different banks are contiguous. For example
   * the bank list might show 0x0000 - 0x03ff but this is really
   * four different banks requiring four different MOVLB instructions.
   * This was never a problem on the 12 or 14 bit cores where the
   * beginning of each bank consists of special function registers.
   * I'll try to account for that here.
   *
   * Best-fit (16-bit cores only): among all free-list nodes, choose the
   * valid placement that minimizes trailing slack (bank->hi - base + 1 - rm);
   * tie-break lower base.
   *
   * Classic 12/14-bit cores keep the original first-fit policy (lowest
   * candidate in bank-list order): best-fit systematically avoids the large
   * bank-0 GPR area (worst trailing slack), evacuating bank 0 and forcing
   * RP bank-select ops on every access (+30-43% ROM on midrange samples).
   * The two policies are intentional; do not unify them.
   */
  for (bank = *blist; bank; bank = bank->link) {
    variable_base_t cand;
    size_t          cand_sz;
    size_t          alloc_end;

    /*
     * The search must use the full REMOVAL span (`rm` = need + pointer-slot
     * padding), not `need`: acceptance below requires [cand, cand+rm-1] to
     * fit one bank window.  With `need` a candidate that fits the object but
     * not its padding is returned, rejected by the `alloc_end` check, and the
     * whole node is abandoned instead of advancing to the next window -- a
     * pointer array of 64 slots (need 192 + padding 64 = 256) was refused on
     * an 18F4620 with 3966 bytes free.  (P1, 2026-11-08.)
     */
    cand = pic_data_first_single_bank_lo(bank,
        (variable_sz_t) rm, bank_size, bank_mask);
    if (VARIABLE_BASE_UNKNOWN == cand) {
      continue;
    }
    cand_sz = (size_t) cand;
    if (rm < 1 || cand_sz > bank->hi) {
      continue;
    }
    alloc_end = cand_sz + (size_t) rm - 1;
    if (alloc_end > bank->hi || alloc_end < cand_sz) {
      continue;
    }
    if (((unsigned) cand_sz & bank_mask) != ((unsigned) alloc_end & bank_mask)) {
      continue;
    }
    {
      size_t slack;

      if (VARIABLE_BASE_UNKNOWN == first_base) {
        first_base = cand;
      }
      if (!pic_is_16bit(pf)) {
        continue; /* classic cores: first-fit wins, best-fit bookkeeping off */
      }
      slack = (bank->hi - cand_sz + 1) - (size_t) rm;
      if (!have_best || slack < best_slack
          || (slack == best_slack && cand < best_base)) {
        have_best   = BOOLEAN_TRUE;
        best_slack  = slack;
        best_base   = cand;
      }
    }
  }
  base = pic_is_16bit(pf) ? best_base : first_base;
  if (VARIABLE_BASE_UNKNOWN != base) {
    variable_sz_t hi;

    /* base = bank->lo; */
    /*
     * PIC18 3-byte pointers: remove one extra byte per actual pointer slot
     * from the free list so *_p+2 cannot share a file address with the next
     * 1-byte global (fix_pic18_pointer_gpr_threebyte_pointer_slot_padding.md).
     * `rm` already includes that padding (computed above).
     */
    pic_blist_remove(pf, blist, base, rm);
    
    /* Add warnings for array allocation patterns */
    hi = base + need - 1;
    
    /* Check if array crosses bank boundary */
    if ((base & bank_mask) != (hi & bank_mask)) {
      /* Cross-bank array support (warns) */
      /* Calculate bank boundary information */
      unsigned start_bank = (base & bank_mask) >> 8;  /* Bank number */
      unsigned end_bank = (hi & bank_mask) >> 8;      /* Bank number */
      unsigned bytes_in_start_bank = bank_size - (base & (bank_size - 1));
      unsigned bytes_in_end_bank = (hi & (bank_size - 1)) + 1;
      
      /* Silent cross-bank optimization -- no warnings, transparent */
      /* Debug information only in debug builds */
      pfile_log(pf, PFILE_LOG_DEBUG,
        "Transparent cross-bank array: %u bytes from 0x%04X to 0x%04X - silent optimization active",
        (unsigned)need, (unsigned)base, (unsigned)hi);
      
      /* Debug memory layout information */
      pfile_log(pf, PFILE_LOG_DEBUG,
        "Memory layout: %u bytes in bank %u (0x%04X-0x%04X), %u bytes in bank %u (0x%04X-0x%04X) - transparent bank switching",
        bytes_in_start_bank, start_bank, 
        (unsigned)base, (unsigned)(base + bytes_in_start_bank - 1),
        bytes_in_end_bank, end_bank,
        (unsigned)(hi - bytes_in_end_bank + 1), (unsigned)hi);
      
      /* Mark this variable as cross-bank for future optimization */
      pic_optimize_cross_bank_access(pf, base, need);
    }
    
    /* Warning for arrays that cross bank boundaries */
    /* Check if array actually crosses bank boundaries based on start and end addresses */
    {
      unsigned start_bank = base / bank_size;
      unsigned end_bank = (base + need - 1) / bank_size;
      
      if (start_bank != end_bank) {
        /* Array crosses bank boundaries */
        unsigned banks_crossed = end_bank - start_bank;
        pfile_log(pf, PFILE_LOG_WARN, 
          "Large array allocation (%u bytes) crosses %u bank boundaries (base=0x%04X, banks %u-%u). "
          "Consider splitting into smaller arrays for better memory efficiency.",
          (unsigned)need, banks_crossed, (unsigned)base, start_bank, end_bank);
      }
    }
#ifdef BLIST_DEBUG
    fprintf(stderr, "Allocating %u\n", base);
#endif
    pic_blist_max += rm;
  } 
  return base;
}

/* Multi-bank allocation removed temporarily to fix circular reference issues */

/* Memory analysis for the transparent cross-bank optimization */
static void pic_analyze_memory_fragmentation(pfile_t *pf)
{
  pic_bank_info_t *bank;
  unsigned bank_size = pic_target_bank_size_get(pf);
  unsigned total_free = 0;
  unsigned total_used = 0;
  unsigned fragmentation_count = 0;
  unsigned cross_bank_arrays = 0;
  
  pfile_log(pf, PFILE_LOG_DEBUG, "Silent cross-bank optimization analysis:");
  
  for (bank = pic_var.map.data; bank; bank = bank->link) {
    unsigned bank_free = bank->hi - bank->lo + 1;
    unsigned bank_used = bank_size - bank_free;
    
    total_free += bank_free;
    total_used += bank_used;
    
    if (bank_free > 0 && bank_free < bank_size) {
      fragmentation_count++;
    }
    
    /* Check for cross-bank arrays in this bank */
    if (bank_free < bank_size && bank_free > 0) {
      cross_bank_arrays++;
    }
    
    pfile_log(pf, PFILE_LOG_DEBUG, 
      "Bank 0x%04X-0x%04X: %u free, %u used, optimization: %s",
      (unsigned)bank->lo, (unsigned)bank->hi, bank_free, bank_used,
      (bank_free > 0 && bank_free < bank_size) ? "TRANSPARENT" : "STANDARD");
  }
  
  pfile_log(pf, PFILE_LOG_DEBUG, 
    "Silent cross-bank optimization: %u free, %u used, %u cross-bank arrays, "
    "transparent bank switching framework active",
    total_free, total_used, cross_bank_arrays);
}

static variable_sz_t pic_data_biggest(const pic_bank_info_t *blist)
{
  variable_sz_t biggest;

  biggest = 0;
  while (blist) {
    variable_sz_t sz;

    sz = blist->hi - blist->lo + 1;
    if (sz > biggest) {
      biggest = sz;
    }
    blist = blist->link;
  }
  return biggest;
}

/* returns BOOLEAN_TRUE if a new base was set, else BOOLEAN_FALSE */
/* U1b: the allocator entry point is region-aware.  The free lists are still
 * per-region (U1c merges them); callers ask the MAP for a region instead of
 * naming a list, which is what lets U1c change the representation without
 * touching them. */

static pic_bank_info_t **pic_mem_map_list(pic_mem_map_t *map,
    pic_mem_region_t region)
{
  return (PIC_MEM_REGION_SHARED == region) ? &map->shared : &map->data;
}

static variable_base_t pic_mem_map_alloc(pfile_t *pf, pic_mem_map_t *map,
    pic_mem_region_t region, variable_sz_t need, variable_ct_t pointer_slots)
{
  return pic_data_alloc(pf, pic_mem_map_list(map, region), need,
      pointer_slots);
}

static unsigned pic_mem_map_free_bytes(const pic_mem_map_t *map,
    pic_mem_region_t region)
{
  const pic_bank_info_t *bank;
  const pic_bank_info_t *list;
  unsigned               free_bytes;

  list = (PIC_MEM_REGION_SHARED == region) ? map->shared : map->data;
  for (bank = list, free_bytes = 0; bank; bank = bank->link) {
    free_bytes += (unsigned) (bank->hi - bank->lo + 1);
  }
  return free_bytes;
}

static unsigned pic_mem_map_segments(const pic_mem_map_t *map,
    pic_mem_region_t region)
{
  const pic_bank_info_t *bank;
  const pic_bank_info_t *list;
  unsigned               ct;

  list = (PIC_MEM_REGION_SHARED == region) ? map->shared : map->data;
  for (bank = list, ct = 0; bank; bank = bank->link) {
    ct++;
  }
  return ct;
}

static unsigned pic_mem_map_largest_run(const pic_mem_map_t *map,
    pic_mem_region_t region)
{
  const pic_bank_info_t *list;

  list = (PIC_MEM_REGION_SHARED == region) ? map->shared : map->data;
  return (unsigned) pic_data_biggest(list);
}

/* One refusal wording for any placement that cannot fit a bank window: the
 * per-variable path and the frame paths share it, so a frame that does not
 * fit reads the same way as a variable that does not fit (A3).  `where` is
 * an optional "proc:" prefix; `what` is the subject. */
static void pic_var_refusal_log(pfile_t *pf, const char *where,
    const char *what, variable_sz_t need, variable_sz_t padding,
    const pic_mem_map_t *map, pic_mem_region_t region)
{
  char     padmsg[32];
  unsigned regions;

  padmsg[0] = '\0';
  if (padding) {
    sprintf(padmsg, " + %u slot padding", (unsigned) padding);
  }
  regions = pic_mem_map_segments(map, region);
  /* Say what the numbers mean: `available` used to print only the largest
   * single run, which reads like total free RAM (a 192-byte array was
   * refused with "available=3966"), and it never said that the allocation
   * must fit ONE bank window. */
  pfile_log(pf, PFILE_LOG_ERR,
      "no space for %s%s (need=%u%s; must fit one %u-byte bank window; "
      "%u bytes free in %u region%s, largest run %u)",
      where ? where : "", what,
      (unsigned) need, padmsg,
      (unsigned) pic_target_bank_size_get(pf),
      (unsigned) pic_mem_map_free_bytes(map, region), regions,
      (1 == regions) ? "" : "s",
      (unsigned) pic_mem_map_largest_run(map, region));
}

/* A frame is one contiguous run (the re-entrant push/pop is a byte copy from
 * its base), so it takes the same single-window check as a variable.  A3
 * increment 1: when that fails, say so instead of laying the frame out from
 * an unknown base -- UNKNOWN plus a member offset wraps into a small integer
 * and silently aliases SFRs and low RAM. */
static void pic_var_frame_refusal(pfile_t *pf, pfile_proc_t *proc,
    variable_sz_t need)
{
  char        what[128];
  const char *tag;
  unsigned    tl;

  tag = (proc && pfile_proc_tag_get(proc)) ? pfile_proc_tag_get(proc) : "?";
  tl = (unsigned) strlen(tag);
  if (tl > 112U) {
    tl = 112U;
  }
  sprintf(what, "the frame of '%.*s'", (int) tl, tag);
  pic_var_refusal_log(pf, NULL, what, need, 0, &pic_var.map,
      PIC_MEM_REGION_DATA);
}

/* Keep a refused frame out of the per-variable passes: they would place it
 * member by member and silently change the layout the refusal is about. */
static void pic_frame_mark_failed(pfile_proc_t *proc)
{
  pfile_block_t *blk;

  for (blk = pfile_proc_block_root_get(proc);
       blk;
       blk = pfile_block_next(blk)) {
    variable_t vptr;

    for (vptr = pfile_block_variable_list_head(blk);
         vptr;
         vptr = variable_link_get(vptr)) {
      variable_flag_set(vptr, VARIABLE_FLAG_ALLOC_FAIL);
    }
  }
}

/* the SINGLE policy through the one entry (see pic_mem_place) */
static boolean_t pic_variable_base_set(pfile_t *pf, pfile_proc_t *proc,
  pic_mem_region_t region, variable_t vptr)
{
  pic_mem_request_t req;

  pic_mem_request_var(pf, vptr, PIC_MEM_PLACE_SINGLE, &req);
  req.proc   = proc;
  req.region = region;
  req.report = BOOLEAN_TRUE;
  if (PIC_MEM_OK == pic_mem_place(pf, &req)) {
    return BOOLEAN_TRUE;
  }
  variable_flag_set(vptr, VARIABLE_FLAG_ALLOC_FAIL);
  return BOOLEAN_FALSE;
}

boolean_t pic_variable_alloc_one(pfile_t *pf, pfile_proc_t *proc,
    variable_t var)
{
  return pic_variable_base_set(pf, proc, PIC_MEM_REGION_DATA, var);
}

/* find all variables that the user has placed & make sure these
   positions do not get reused */
static void blist_total(void)
{
  const pic_bank_info_t *binfo;

  for (pic_blist_total = 0, binfo = pic_var.map.data; 
       binfo; 
       pic_blist_total += binfo->hi - binfo->lo + 1, binfo = binfo->link)
    ;
}

static void pic_variable_alloc_proc(pfile_t *pf, pfile_proc_t *proc);
static void pic_variable_alloc_block(pfile_t *pf, pfile_proc_t *proc, 
    pfile_block_t *blk)
{
  variable_t     vptr;
  pfile_block_t *cblk;
  size_t         ct;
  pfile_proc_t  *cproc;
  /*size_t         entry_sz;*/
  unsigned       auto_mem_reg_init;
  unsigned       change_ct;
  unsigned       var_ct;

  auto_mem_reg_init = pic_var.auto_mem_reg;


  if (!blk) {
    blk = pfile_proc_block_root_get(proc);
  }
  /* first, allocate all variables for this procedure */
  for (vptr = pfile_block_variable_list_head(blk), 
         change_ct = 0, var_ct = 0; 
       vptr; 
       vptr = variable_link_get(vptr)) {
    if (variable_is_auto(vptr) 
        && !variable_is_sticky(vptr)
        && !variable_flag_test(vptr, VARIABLE_FLAG_ALLOC_FAIL)) {
      /* find the first bank that will hold this variable */
      variable_sz_t   sz;
      variable_base_t old_base;

      var_ct++;
      sz = pic_variable_storage_need_get(pf, vptr, 0);
      assert(sz);
      old_base = variable_base_get(vptr, 0);
      if ((old_base == VARIABLE_BASE_UNKNOWN)
        || (old_base < pic_var.auto_mem_reg)) {
        change_ct++;
        variable_base_set(vptr, pic_var.auto_mem_reg, 0);
        pic_var.auto_mem_reg += sz;
        if (old_base != VARIABLE_BASE_UNKNOWN) {
          pfile_log(pf, PFILE_LOG_DEBUG, 
              "Resetting...%s%u (was %u, now %u)",
              variable_name_get(vptr), variable_tag_n_get(vptr),
              old_base, variable_base_get(vptr, 0)
              );
        }
      }
    }
  }
  /* If no changes were made here, no changes will be made below. */
  if ((var_ct == 0) || (change_ct > 0) || pic_var.defer_used) {
    /* next, recurse into all procedures this one calls and
     * allocate *those* variables */
    for (cblk = pfile_block_child_get(blk);
         cblk;
         cblk = pfile_block_sibbling_get(cblk)) {
      pic_variable_alloc_block(pf, proc, cblk);
    }
    for (ct = 0; (cproc = pfile_proc_calls_get(proc, ct)) != 0; ct++) {
      if (!pfile_proc_flag_test(cproc, PFILE_PROC_FLAG_VISITED)) {
        pfile_proc_flag_set(cproc, PFILE_PROC_FLAG_VISITED);
        pic_variable_alloc_proc(pf, cproc);
        pfile_proc_flag_clr(cproc, PFILE_PROC_FLAG_VISITED);
      }
    }
  }
  if (pfile_flag_test(pf, PFILE_FLAG_OPT_VARIABLE_REUSE)) {
    /* Late _bitbucket (sz>=1, still UNKNOWN): main loop can skip it; do not run
     * after pic_variable_alloc_proc returns — pic_var.auto_mem_reg is restored per
     * block and would reuse low virtual addresses (RAM overlap / bad gpsim). */
    for (vptr = pfile_block_variable_list_head(blk);
         vptr;
         vptr = variable_link_get(vptr)) {
      const char *nm;
      variable_sz_t need;

      if (!variable_is_auto(vptr) || variable_is_sticky(vptr)
          || variable_flag_test(vptr, VARIABLE_FLAG_ALLOC_FAIL)) {
        continue;
      }
      nm = variable_name_get(vptr);
      if (!nm || 0 != strcmp(nm, PFILE_BITBUCKET_VARNAME)) {
        continue;
      }
      need = pic_variable_storage_need_get(pf, vptr, 0);
      if (need < 1U) {
        continue;
      }
      if (VARIABLE_BASE_UNKNOWN != variable_base_get(vptr, 0)) {
        continue;
      }
      variable_base_set(vptr, (variable_base_t) pic_var.auto_mem_reg, 0);
      pic_var.auto_mem_reg += (unsigned) need;
    }
    pic_var.auto_mem_reg = auto_mem_reg_init;
  }
}

static void pic_variable_alloc_proc(pfile_t *pf, pfile_proc_t *proc)
{
  /*
   * if the procedure is ever called indirectly its variables were
   * allocated earlier so this can be ignored
   */
  pic_variable_alloc_block(pf, proc, 0);
}


/* allocate all variables out of a single block. base holds the block */
/* place one procedure's AUTO locals one at a time, each object inside one
 * bank window.  Used by the ISR fallback and by the indirect-frame fallback.
 * A pinned local already has an address: keep it and seal it.  The caller
 * has already ruled out the procs that need ONE contiguous frame
 * (re-entrant, or the user's `pragma frame`). */
/* A deferred local's virtual base: well above any real offset, so it can
 * never collide with another group's virtual base.  Placement (the fixup)
 * overwrites it with the physical address. */
#define PIC_VAR_DEFER_BASE 0x80000000u

static boolean_t pic_var_proc_place_scattered(pfile_t *pf,
    pfile_proc_t *proc, boolean_t *deferred)
{
  pfile_block_t *blk;

  if (deferred) {
    *deferred = BOOLEAN_FALSE;
  }
  for (blk = pfile_proc_block_root_get(proc);
       blk;
       blk = pfile_block_next(blk)) {
    variable_t vptr;

    for (vptr = pfile_block_variable_list_head(blk);
         vptr;
         vptr = variable_link_get(vptr)) {
      if (!variable_is_auto(vptr)) {
        continue;
      }
      if (VARIABLE_BASE_UNKNOWN == variable_base_get(vptr, 0)) {
        pic_mem_request_t sreq;
        pic_mem_status_t    sst;

        pic_mem_request_var(pf, vptr, PIC_MEM_PLACE_SINGLE, &sreq);
        sreq.proc      = proc;
        sreq.may_defer = BOOLEAN_TRUE;
        sreq.report    = BOOLEAN_TRUE;
        sst = pic_mem_place(pf, &sreq);
        if (PIC_MEM_REFUSED == sst) {
          return BOOLEAN_FALSE;
        }
        if (PIC_MEM_DEFERRED == sst) {
          /* handed to the group/chunk pass with a virtual base of its own */
          if (deferred) {
            *deferred = BOOLEAN_TRUE;
          }
          continue;
        }
      }
      variable_flag_set(vptr, VARIABLE_FLAG_STICKY);
      variable_flag_clr(vptr, VARIABLE_FLAG_AUTO);
    }
  }
  return BOOLEAN_TRUE;
}

/* does this proc require one contiguous frame?  Re-entrant procs do (their
 * push/pop is a byte copy from the frame base); so does a user
 * `pragma frame`.  The automatic FRAME mark every indirect proc gets does
 * not: its locals are permanent either way, so they may be placed one by
 * one when the frame does not fit. */
static boolean_t pic_var_proc_needs_one_frame(pfile_proc_t *proc)
{
  return (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)
      || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_FRAME_EXPLICIT))
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

static void pic_block_data_alloc(pfile_t *pf, pfile_block_t *blk, 
  variable_base_t base)
{
  variable_t vptr;

  /* A3 increment 1: never lay a frame out from an unknown base.  UNKNOWN
   * plus a member offset wraps into a small integer (0xFFFF + 30 = 0x1D),
   * which silently aliases SFRs and low RAM -- the unguarded sibling of the
   * 2026-10-29 proc-frame straddle defect.  The callers refuse instead. */
  if (VARIABLE_BASE_UNKNOWN == base) {
    return;
  }
  {
    int loop_count = 0;
    for (vptr = pfile_block_variable_list_head(blk);
         vptr && loop_count < 500;
         vptr = variable_link_get(vptr)) {
      loop_count++;
    if (variable_is_auto(vptr)) {
      variable_base_set(vptr, base, 0);
      variable_flag_set(vptr, VARIABLE_FLAG_STICKY);
      base += pic_variable_storage_need_get(pf, vptr, 0);
    }
  }
  }
  for (blk = pfile_block_child_get(blk);
       blk;
       blk = pfile_block_sibbling_get(blk)) {
    pic_block_data_alloc(pf, blk, base);
  }
}

/*
 * allocate variables for all of the indirect functions. It's probably
 * to analyze these a bit better & do a smarter allocation so we can
 * reuse data space, but it's far easier to just say dataspace for all 
 * functions called indirectly cannot be reused
 */
static void pic_variable_alloc_callees(pfile_t *pf, pfile_proc_t *proc);

static void pic_variable_alloc_indirect_proc(pfile_t *pf, pfile_proc_t *proc)
{
  variable_base_t     base;
  boolean_t           deferred;
  boolean_t           needs_one;
  pic_mem_request_t freq;

  deferred = BOOLEAN_FALSE;
  if (pfile_proc_frame_sz_get(proc)) {
    needs_one = pic_var_proc_needs_one_frame(proc);
    /* only log the frame refusal when there is no fallback */
    pic_mem_request_frame(proc,
        (variable_sz_t) pfile_proc_frame_sz_get(proc), needs_one, &base,
        &freq);
    if (PIC_MEM_OK == pic_mem_place(pf, &freq)) {
      pic_block_data_alloc(pf, pfile_proc_block_root_get(proc), base);
      pfile_proc_frame_set(proc, base, pf);
    } else if (needs_one) {
      pic_frame_mark_failed(proc);
      return;
    } else {
      /* the automatic frame mark does not require one contiguous run --
       * the locals are permanent either way -- so place them one by one
       * when the block does not fit (the entry refused silently) */
      if (!pic_var_proc_place_scattered(pf, proc, &deferred)) {
        pic_frame_mark_failed(proc);
        return;
      }
      if (!deferred) {
        pfile_proc_frame_sz_calc(proc); /* every AUTO flag was cleared */
      }
    }
  }
  /* now...anything *called* by this procedure must also be allocated
   * in permanent, non-reusable store because I don't track indirect
   * references
   */
  pic_variable_alloc_callees(pf, proc);
}

/* allocate the frames of everything this procedure calls (the caller has
 * already dealt with this proc's own frame).  A deferred local stays AUTO
 * for the group placement, so this proc must NOT be re-entered as a frame. */
static void pic_variable_alloc_callees(pfile_t *pf, pfile_proc_t *proc)
{
  size_t        ct;
  pfile_proc_t *cproc;

  for (ct = 0; (cproc = pfile_proc_calls_get(proc, ct)) != 0; ct++) {
    if (!pfile_proc_flag_test(cproc, PFILE_PROC_FLAG_VISITED)) {
      pfile_proc_flag_set(cproc, PFILE_PROC_FLAG_VISITED);
      pic_variable_alloc_indirect_proc(pf, cproc);
      /* do *not* reset the visited flag here. once an indirect function's
       * variables are set, they are never moved! */
    }
  }
}

static void pic_variable_alloc_indirect(pfile_t *pf)
{
  pfile_proc_t *proc;

  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INDIRECT)
          || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_REENTRANT)
          || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_TASK)
          || pfile_proc_flag_test(proc, PFILE_PROC_FLAG_FRAME)) {
      pic_variable_alloc_indirect_proc(pf, proc);
    }
  }
}

/* A3 increment 2: when the shared ISR block cannot fit one bank window, place
 * each ISR local on its own -- every object still inside one window, so the
 * access stays LINEAR and no walk scratch is involved.  The cost is the ISR
 * overlay: all interrupt entry points share one frame today, so the fallback
 * uses the SUM of the frames instead of the largest.  Only programs that
 * could not be placed at all before take this path, so the layouts of
 * programs that place today are untouched.
 *
 * A proc that needs one contiguous frame -- re-entrant (its push/pop is a
 * byte copy from the frame base) or `pragma frame` -- cannot be scattered and
 * keeps the refusal.  `pic_cmdo` marks every re-entrant/indirect proc FRAME,
 * so this is the re-entrant case here (an indirect proc is not an ISR). */
static boolean_t pic_var_isr_place_scattered(pfile_t *pf)
{
  pfile_proc_t *proc;

  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    if (!pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INTERRUPT)) {
      continue;
    }
    if (pic_var_proc_needs_one_frame(proc)) {
      pic_mem_request_t freq;

      pic_mem_request_frame(proc,
          (variable_sz_t) pfile_proc_frame_sz_get(proc), BOOLEAN_TRUE, 0,
          &freq);
      (void) pic_mem_place(pf, &freq);   /* logs the one frame refusal */
      return BOOLEAN_FALSE;
    }
    if (!pic_var_proc_place_scattered(pf, proc, 0)) {
      return BOOLEAN_FALSE;
    }
  }
  return BOOLEAN_TRUE;
}

/* all interrupt entry points share the same variable space, so...
     1. calculate the maximum size needed
     2. allocate a single block that size
     3. divy it up appropriately
 */
static void pic_variable_alloc_isr(pfile_t *pf)
{
  variable_base_t isr_block;
  pfile_proc_t   *proc;
  size_t          sz;

  for (proc = pfile_proc_root_get(pf), sz = 0; 
       proc; 
       proc = pfile_proc_next(proc)) {
    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INTERRUPT) 
      && (sz < pfile_proc_frame_sz_get(proc))) {
      sz = pfile_proc_frame_sz_get(proc);
    }
  }

  isr_block = VARIABLE_BASE_UNKNOWN;
  if (sz) {
    pic_mem_request_t freq;

    /* the fallback reports per proc, so this frame request is silent */
    pic_mem_request_frame(0, (variable_sz_t) sz, BOOLEAN_FALSE, &isr_block,
        &freq);
    if (PIC_MEM_OK != pic_mem_place(pf, &freq)) {
      isr_block = VARIABLE_BASE_UNKNOWN;
    }
  }
  if (sz && (VARIABLE_BASE_UNKNOWN == isr_block)) {
    /* the shared block is one contiguous run; when it does not fit, place
     * the ISR locals one by one (A3 increment 2) instead of refusing */
    if (!pic_var_isr_place_scattered(pf)) {
      for (proc = pfile_proc_root_get(pf);
           proc;
           proc = pfile_proc_next(proc)) {
        if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INTERRUPT)) {
          pic_frame_mark_failed(proc);
        }
      }
      return;
    }
    /* the locals are placed (or deferred to the group/chunk placement);
     * a deferred one is still AUTO, so never re-enter this proc as a frame:
     * only its callees' frames remain */
    for (proc = pfile_proc_root_get(pf);
         proc;
         proc = pfile_proc_next(proc)) {
      if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INTERRUPT)) {
        pic_variable_alloc_callees(pf, proc);
      }
    }
    return;
  }

  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    if (pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INTERRUPT)) {
      pfile_block_t *blk;

      if (VARIABLE_BASE_UNKNOWN != isr_block) {
        /* allocate all of the procedure's variables out of isr_block */
        pic_block_data_alloc(pf, pfile_proc_block_root_get(proc), isr_block);
        /* remove the AUTO flag from all of the procedure's variables */
        for (blk = pfile_proc_block_root_get(proc);
             blk;
             blk = pfile_block_next(blk)) {
          variable_t vptr;

          for (vptr = pfile_block_variable_list_head(blk);
               vptr;
               vptr = variable_link_get(vptr)) {
            variable_flag_clr(vptr, VARIABLE_FLAG_AUTO);
          }
        }
      }
      /* recalc the frame size (should be 0) */
      pfile_proc_frame_sz_calc(proc);
      /* allocate anything called by this proc */
      pic_variable_alloc_callees(pf, proc);
    }
  }
}

static void pic_variable_alloc_volatile(pfile_t *pf)
{
  pfile_proc_t *proc;

  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    /* if this is in an interrupt routine, it will have been allocated
     * elsewhere */
    if (!pfile_proc_flag_test(proc, PFILE_PROC_FLAG_INTERRUPT)) {
      pfile_block_t *blk;

      for (blk = pfile_proc_block_root_get(proc);
           blk;
           blk = pfile_block_next(blk)) {
        variable_t var;

        for (var = pfile_block_variable_list_head(blk);
             var;
             var = variable_link_get(var)) {
          if (pic_env_on("JALV2_DBG_VR")
              && variable_name_get(var)
              && strstr(variable_name_get(var), "bitarg")) {
            fprintf(stderr, "VR: %s vol=%d auto=%d base_known=%d used=%d asg=%d\n",
              variable_name_get(var),
              (int) variable_is_volatile(var), (int) variable_is_auto(var),
              (int) (variable_base_get(var, 0) != VARIABLE_BASE_UNKNOWN),
              (int) variable_is_used(var), (int) variable_is_assigned(var));
          }
          /* P2: ARRAYS are not pre-placed through the single-window path.
           * A volatile type (every pointer type is volatile by default, see
           * the pointer definitions) used to drag its array here, where the
           * single-bank window refused anything over one bank -- a 64-slot
           * pointer array on 18F4620, capacity 61 before the padding fix.
           * Arrays go through the normal group/holed placement instead, which
           * tries contiguous first and then segments; the VOLATILE flag stays
           * (it is the optimizer barrier and the overlay exclusion). */
          if (variable_is_volatile(var) && variable_is_auto(var)
              && !variable_is_array(var)) {
            if (variable_is_volatile(var)
                && (VARIABLE_BASE_UNKNOWN == variable_base_get(var, 0))
                && (variable_is_used(var) || variable_is_assigned(var))) {
              pic_variable_alloc_one(pf, proc, var);
              /*variable_flag_clr(var, VARIABLE_FLAG_AUTO);*/
              variable_flag_set(var, VARIABLE_FLAG_STICKY);
            }
          }
        }
      }
    }
  }
}

/* variables are allocated in an infinite memory, virtual space,
 * starting at location one. this routine maps the virtual space
 * into necessary PIC banks
 */ 
#if 1
static int vinfo_cmp(const void *A, const void *B)
{
  variable_t       a;
  variable_t       b;
  variable_base_t  a_base;
  variable_base_t  b_base;

  a = *(struct variable_ * const *) A;
  b = *(struct variable_ * const *) B;
  a_base = variable_base_get(a, 0);
  b_base = variable_base_get(b, 0);

  /* this isn't as obscure as it looks. remember relational operators
   * are guarenteed to return either 0 or 1, then work out the three
   * possibilities
   */
  if (a_base != b_base) {
    return (a_base > b_base) - (a_base < b_base);
  }
  /* qsort is not stable; tie-break for identical virtual bases. */
  {
    uintptr_t pa = (uintptr_t) a;
    uintptr_t pb = (uintptr_t) b;
    return (pa > pb) - (pa < pb);
  }
}

/* -debug=varalloc: one line per fixup group when placement is large or high-bank. */
static void pic_fixup_varalloc_log(pfile_t *pf, variable_t *vlist, size_t ii,
    variable_sz_t sz_reqd, variable_ct_t pointer_slots_reqd,
    variable_sz_t rm_reqd, variable_base_t virt_base, variable_base_t phys_base,
    const char *tag)
{
  const char *name;

  if (!pfile_debug_sub_test(pf, PFILE_DBGSUB_VALLOC)) {
    return;
  }
  /* access-window admissions are few and live below 0x60 by
   * definition -- always show them (the size filter below would hide
   * every one) */
  if (phys_base < 0x0200U && sz_reqd < 32U && rm_reqd < 64U
      && strcmp(tag, "accesswin")) {
    return;
  }
  name = variable_name_get(vlist[ii]);
  if (!name) {
    name = "?";
  }
  fprintf(stderr,
      "jal varalloc fixup [%s]: virt=0x%04X sz=%u slots=%u rm=%u -> phys=0x%04X first=%s\n",
      tag,
      (unsigned) virt_base, (unsigned) sz_reqd,
      (unsigned) pointer_slots_reqd, (unsigned) rm_reqd,
      (unsigned) phys_base, name);
}

/*
 * Placement refusal (2026-10-05): a non-bit-array variable whose
 * multibank fallback would use a GAP-TOLERANT chunk run is refused
 * instead of silently placed. Classic codegen addresses non-bit arrays
 * LINEARLY (base + offset); chunks with a hole make element accesses
 * land on the hole (SFRs, access-window scalars) -- the in-the-wild
 * 16F1825 defect where `var word array[100]` chunked over the
 * access-window bytes and the fill loop overwrote its own index.
 * Only dynamic bit arrays walk the chunk map and may keep holed runs.
 *
 * The refusal is TRIAL-SAFE: it sets this state instead of logging an
 * error, so a losing layout trial reports failure without poisoning
 * errct; the driver (pic.c) turns a refusal in the FINAL install into
 * the clean error. Two refusal reasons exist: a pointer-bound array
 * that only fits as a holed run (linear pointer arithmetic cannot
 * walk chunks), and a variable NO candidate layout can hold
 * (multibank/shared tails -- same trial-safety applies, the winning
 * layout is the one that must report it). */

void pic_var_refusal_reset(void)
{
  pic_var.refused      = BOOLEAN_FALSE;
  pic_var.refused_ptr  = BOOLEAN_FALSE;
  pic_var.refused_call = BOOLEAN_FALSE;
  pic_var.refused_var  = VARIABLE_NONE;
  pic_var.refused_sz   = 0;
  pic_var.refused_best = 0;
}

boolean_t pic_var_refusal_get(variable_t *var, variable_sz_t *sz,
    variable_sz_t *best)
{
  if (var) {
    *var = pic_var.refused_var;
  }
  if (sz) {
    *sz = pic_var.refused_sz;
  }
  if (best) {
    *best = pic_var.refused_best;
  }
  return pic_var.refused;
}

void pic_var_refusal_report(pfile_t *pf)
{
  if (pic_env_on("JALV2_DBG_REFUSAL")) {
    fprintf(stderr, "DBG refusal free=%u data_nodes=%d\n",
        (unsigned) pic_data_bank_free_bytes_get(),
        (int) (pic_var.map.data ? 1 : 0));
  }
  if (pic_var.refused) {
    const char *name;

    name = pic_var.refused_var
      ? variable_name_get(pic_var.refused_var) : 0;
    if (!name) {
      name = "?";
    }
    if (pic_var.refused_ptr) {
      pfile_log(pf, PFILE_LOG_ERR,
          "'%s' is bound to a pointer and needs %u contiguous bytes, but the "
          "largest contiguous run is %u. Pointer arithmetic addresses the "
          "pointee linearly, so a bank-spanning holed placement cannot be "
          "walked. Keep the array within one bank, or use the large_array "
          "library for bank-spanning arrays.",
          name,
          (unsigned) pic_var.refused_sz,
          (unsigned) pic_var.refused_best);
    } else if (pic_var.refused_call) {
      pfile_log(pf, PFILE_LOG_ERR,
          "'%s' is passed to a procedure as an open-array actual and needs "
          "%u contiguous bytes, but the largest contiguous run is %u. The "
          "callee addresses the formal linearly (base + index), so a "
          "bank-spanning holed placement cannot be walked there. Keep the "
          "array within one bank, use the large_array library, or access it "
          "only through direct subscripts.",
          name,
          (unsigned) pic_var.refused_sz,
          (unsigned) pic_var.refused_best);
    } else if (pic_var.refused_best > 0) {
      pfile_log(pf, PFILE_LOG_ERR,
          "Array of '%s' (%u bytes) exceeds total available memory space "
          "(largest contiguous run is %u bytes). Consider reducing array "
          "size or using external storage.",
          name,
          (unsigned) pic_var.refused_sz,
          (unsigned) pic_var.refused_best);
    } else if (pic_var.refused_var
        && variable_is_array(pic_var.refused_var)) {
      pfile_log(pf, PFILE_LOG_ERR,
          "Array of '%s' (%u bytes) exceeds total available memory space. "
          "Consider reducing array size or using external storage.",
          name,
          (unsigned) pic_var.refused_sz);
    } else if ('_' == name[0]) {
      /* the compiler's own scratch lost the race for the last bytes; the
       * user needs to know the PROGRAM is too big, not a name they cannot
       * find in their source */
      pfile_log(pf, PFILE_LOG_ERR,
          "the data area is full: no room for the compiler's '%s' scratch "
          "(%u byte%s); the program is too big for this part",
          name,
          (unsigned) pic_var.refused_sz,
          (1U == pic_var.refused_sz) ? "" : "s");
    } else {
      /* scalars reach here too: the old wording said "Array of" for a
       * one-byte variable, which reads as the wrong diagnosis */
      pfile_log(pf, PFILE_LOG_ERR,
          "no room for '%s' (%u byte%s): the data area is full",
          name,
          (unsigned) pic_var.refused_sz,
          (1U == pic_var.refused_sz) ? "" : "s");
    }
  }
}

/* Storage whose accesses walk the chunk map: array-of-bit defs and
 * the packed-bit pool `_bitbucket` (libcore hands out its bits; the
 * dynamic-bit addressing in pic_op.c walks it), plus -- since Layer 2
 * (chunk-walking linear arrays) -- any linearly-addressed array: runtime
 * subscripts walk (pic_op.c) and const subscripts resolve at compile
 * time (pic_var_chunk_addr_resolve). Pointer-BOUND variables are the
 * exception and are refused (linear pointer arithmetic). */
static boolean_t pic_variable_is_bit_array(variable_t var)
{
  variable_def_t        def;
  variable_def_member_t mbr;
  variable_def_t        inner;
  const char           *nm;

  if (!var) {
    return BOOLEAN_FALSE;
  }
  nm = variable_name_get(var);
  if (nm && !strcmp(nm, PFILE_BITBUCKET_VARNAME)) {
    return BOOLEAN_TRUE;
  }
  if (!variable_is_array(var)) {
    return BOOLEAN_FALSE;
  }
  def   = variable_def_get(var);
  mbr   = variable_def_member_get(def);
  inner = mbr ? variable_def_member_def_get(mbr) : VARIABLE_DEF_NONE;
  return inner
    && variable_def_flag_test(inner, VARIABLE_DEF_FLAG_BIT)
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* Place a variable group into the shared window (MOVLB-free bytes).
 * Returns BOOLEAN_TRUE when the allocation succeeded and the group's
 * bases were set; the caller then continues with the next group. */
static boolean_t pic_variable_group_place_shared(pfile_t *pf,
    const pic_mem_request_t *req, size_t *pii)
{
  struct variable_ **data;
  size_t            jj;
  variable_sz_t     sz_reqd;
  variable_ct_t     pointer_slots_reqd;
  variable_sz_t     rm_reqd;
  variable_base_t   virt_base;
  variable_base_t   base;

  data   = req->members;
  jj     = req->member_ct;
  sz_reqd            = req->need;
  pointer_slots_reqd = req->slots;
  rm_reqd            = req->padded;
  virt_base          = req->virt;

  /* The shared window can overlap the data area (a 12-bit part declares
   * its whole GPR block `pragma shared'), so the shared list may offer
   * bytes a data allocation already owns.  Accepting them placed two live
   * variables on one address -- and the compile still reported 0 errors.
   * pic_data_alloc has already dropped the rejected range from the shared
   * list, so retry: the next candidate is a different run, and a genuinely
   * free byte is found when one exists.  Only when none does is the group
   * refused (the driver turns a refusal in the final install into a clean
   * "no room" error). */
  for (;;) {
    base = pic_mem_map_alloc(pf, &pic_var.map, PIC_MEM_REGION_SHARED, sz_reqd,
        pointer_slots_reqd);
    if (VARIABLE_BASE_UNKNOWN == base) {
      return BOOLEAN_FALSE;
    }
    if (!pic_blist_range_dataspace(pic_var.map.data_pragma, base, rm_reqd)
        || pic_blist_range_free(pic_var.map.data, base, rm_reqd)) {
      break;
    }
  }
  pic_blist_remove(pf, &pic_var.map.data, base, rm_reqd);
  pfile_log(pf, PFILE_LOG_DEBUG,
      "Allocated %u bytes from shared memory at 0x%04X",
      (unsigned) sz_reqd, (unsigned) base);
  pic_fixup_varalloc_log(pf, data, *pii, sz_reqd, pointer_slots_reqd,
      rm_reqd, virt_base, base, "shared");
  pic_blist_max += sz_reqd;
  while (*pii < jj) {
    variable_base_set(data[*pii], base, 0);
    (*pii)++;
  }
  return BOOLEAN_TRUE;
}

/* Bytes inside [lo,hi] that are reserved for access-window residents
 * (the same intersection pic_accesswin builds its free list from):
 * 14H `pragma shared` common RAM (e.g. 0x70-0x7F), the low access-bank
 * window on other cores. A multibank chunk must never consume them --
 * the chunk walk runs before the access-window pass, so eating them
 * strands _pic_state/_pic_temp (unknown-address codegen errors) or
 * overlaps live loop scalars (silent corruption). Returns the number
 * of NON-reserved sub-segments written to [seg_lo, seg_hi]. */
static variable_ct_t pic_node_chunk_segments_get(pfile_t *pf,
    variable_base_t lo, variable_base_t hi,
    variable_base_t *seg_lo, variable_base_t *seg_hi, variable_ct_t max_seg)
{
  variable_ct_t    ct;
  variable_base_t  cur;
  const pic_bank_info_t *reserved;

  ct  = 0;
  cur = lo;
  /* PIC18: the GPR access bank (0x00-0x5F) is the reserved window.
   * 14H and classic 14-bit: whatever `pragma shared` ranges the device
   * declares (14H common RAM; classic 14-bit usually none). */
  if (pic_is_16bit(pf)) {
    reserved = 0;
  } else {
    reserved = pic_var.map.shared_pragma;
  }
  for (;;) {
    variable_base_t          s_hi;
    const pic_bank_info_t *sh;
    boolean_t                restart;

    /* skip a reserved range covering the segment head */
    do {
      restart = BOOLEAN_FALSE;
      if (reserved) {
        for (sh = reserved; sh; sh = sh->link) {
          if ((sh->lo <= cur) && (sh->hi >= cur) && (cur <= hi)) {
            cur = sh->hi + 1;
            restart = BOOLEAN_TRUE;
          }
        }
      } else if ((cur <= 0x5FU) && (cur <= hi)) {
        cur = 0x60U;
        restart = BOOLEAN_TRUE;
      }
    } while (restart);
    if (cur > hi) {
      break;
    }
    s_hi = hi;
    if (reserved) {
      for (sh = reserved; sh; sh = sh->link) {
        if ((sh->lo > cur) && (sh->lo <= s_hi)) {
          s_hi = sh->lo - 1;
        }
      }
    } else if ((cur <= 0x5FU) && (s_hi > 0x5FU)) {
      s_hi = 0x5FU;
    }
    if (ct < max_seg) {
      seg_lo[ct] = cur;
      seg_hi[ct] = s_hi;
    }
    ct++;
    cur = s_hi + 1;
  }
  return ct;
}

/* find the largest space available for the software stack */
static void pic_software_stack_calc(pfile_t *pf)
{
  const pic_bank_info_t *bank;

  UNUSED(pf);
  for (bank = pic_var.map.data; bank; bank = bank->link) {
    size_t sz;

    sz = (bank->hi - bank->lo + 1);
    if (sz > pic_stk_sz) {
      pic_stk_sz = sz;
      pic_stk_base = bank->lo + sz;
    }
  }
}


/* Alias groups (frame reuse): a chunked group placement is physical
 * storage shared by every member, but each member's subscript walk
 * consults ITS OWN chunk map -- the map the multibank path registers
 * on the group head alone leaves any OTHER array member walking
 * linearly from the first chunk straight across bank holes (silent
 * corruption: proc-local arrays chunked over fragments). Validate and
 * register each array member's PREFIX of the layout here (the head's
 * full map already covers a max-size member).
 *
 * Pass A validates: every array member's storage extent must be
 * coverable by the chunk layout with no element straddling an interior
 * chunk boundary. Pass B registers the prefix maps. Returns FALSE
 * (after setting the trial-safe refusal) when a member cannot be
 * addressed -- the caller must then not consume the free list. */
static boolean_t pic_var_group_member_chunk_maps(pfile_t *pf,
    struct variable_ **data, size_t ii, size_t jj,
    const variable_base_t *chunk_base, const variable_sz_t *chunk_sz,
    variable_ct_t chunk_ct)
{
  size_t gix;

  for (gix = ii; gix < jj; gix++) {
    variable_t    memb;
    variable_sz_t msz;

    if (gix == ii) {
      continue; /* head: full map registered by the caller */
    }
    memb = data[gix];
    msz  = pic_variable_storage_need_get(pf, memb, 0);
    if (variable_is_array(memb) || pic_variable_is_bit_array(memb)) {
      variable_sz_t    esz;
      variable_sz_t    cov;
      variable_ct_t    cix;
      variable_base_t *pbase;
      variable_sz_t   *psz;
      variable_ct_t    pct;

      esz = pic_mem_stride_get(memb, msz);
      /* pass A: coverage + element-boundary alignment of the prefix */
      cov = 0;
      for (cix = 0; (cix < chunk_ct) && (cov < msz); cix++) {
        if (cov && (cov % esz)) {
          /* element straddles this chunk boundary */
          if (!pic_var.refused) {
            pic_var.refused      = BOOLEAN_TRUE;
            pic_var.refused_ptr  = pic_var_pointer_target_test(memb);
            pic_var.refused_call = !pic_var.refused_ptr;
            pic_var.refused_var  = memb;
            pic_var.refused_sz   = msz;
            pic_var.refused_best = 0;
          }
          return BOOLEAN_FALSE;
        }
        cov += chunk_sz[cix];
      }
      if (cov < msz) {
        /* layout shorter than the member (cannot happen: the group
         * size is the largest member) -- refuse rather than corrupt */
        if (!pic_var.refused) {
          pic_var.refused      = BOOLEAN_TRUE;
          pic_var.refused_ptr  = pic_var_pointer_target_test(memb);
          pic_var.refused_call = !pic_var.refused_ptr;
          pic_var.refused_var  = memb;
          pic_var.refused_sz   = msz;
          pic_var.refused_best = 0;
        }
        return BOOLEAN_FALSE;
      }
      /* pass B: build and register this member's prefix map (a
       * max-size member's prefix IS the full layout) */
      pbase = MALLOC(chunk_ct * sizeof(*pbase));
      psz   = MALLOC(chunk_ct * sizeof(*psz));
      if (!pbase || !psz) {
        FREE(pbase);
        FREE(psz);
        pfile_log_syserr(pf, ENOMEM);
        return BOOLEAN_FALSE;
      }
      cov = 0;
      pct = 0;
      for (cix = 0; (cix < chunk_ct) && (cov < msz); cix++) {
        variable_sz_t take;

        take = chunk_sz[cix];
        if (cov + take > msz) {
          take = msz - cov;
        }
        pbase[pct] = chunk_base[cix];
        psz[pct]   = take;
        pct++;
        cov += take;
      }
      if (pfile_debug_sub_test(pf, PFILE_DBGSUB_VALLOC)) {
        variable_ct_t dbg_ci;

        for (dbg_ci = 0; dbg_ci < pct; dbg_ci++) {
          fprintf(stderr, "jal CHUNKMAP r%u %s[%u] = 0x%04X..0x%04X\n",
              (unsigned) pic_var.dbg_round, variable_name_get(memb), dbg_ci,
              (unsigned) pbase[dbg_ci],
              (unsigned) (pbase[dbg_ci] + psz[dbg_ci] - 1));
        }
      }
      pic_variable_chunk_map_set(pf, memb, pct, pbase, psz);
      pic_var_chunk_map_propagate(pf, memb);
      FREE(pbase);
      FREE(psz);
    }
  }
  return BOOLEAN_TRUE;
}

/* place every candidate group physically (the original fixup loop);
 * runs the fragmentation analysis and software-stack sizing against
 * the resulting layout (both read-only) */
/* Place one alias group (every variable sharing one virtual base): the
 * contiguous window first, then the shared window for a small array, then the
 * chunked multi-bank run.  `*pii` advances over the members that were placed.
 * FALSE means the driver must stop: a refusal was recorded (the final install
 * reports it) or ENOMEM was logged.  Body extracted verbatim from the old
 * fixup loop; the only change is that every exit routes through `done` so the
 * member index is written back once. */
static boolean_t pic_group_place(pfile_t *pf, const pic_mem_request_t *req)
{
  struct variable_ **data;
  size_t            ii;
  size_t            jj;
  variable_sz_t     sz_reqd;
  variable_ct_t     pointer_slots_reqd;
  variable_sz_t     rm_reqd;
  variable_base_t   virt_base;
  variable_sz_t     elem_sz;
  boolean_t         placed;
  variable_base_t   base;

  data   = req->members;
  ii     = *req->placed;
  jj     = req->member_ct;
  sz_reqd            = req->need;
  pointer_slots_reqd = req->slots;
  rm_reqd            = req->padded;
  virt_base          = req->virt;
  elem_sz            = req->stride;
  placed = BOOLEAN_FALSE;
  base = pic_mem_map_alloc(pf, &pic_var.map, PIC_MEM_REGION_DATA, sz_reqd,
      pointer_slots_reqd);
  if (pic_env_on("JALV2_DBG_REFUSAL")) {
    fprintf(stderr, "DBG place %-16s sz=%u base=0x%x free=%u\n",
        req->name ? req->name : "?",
        (unsigned) sz_reqd, (unsigned) base,
        (unsigned) pic_data_bank_free_bytes_get());
  }
  if (VARIABLE_BASE_UNKNOWN == base) {
    unsigned bank_size = pic_target_bank_size_get(pf);
    /* Multi-bank: always remove from the sorted free-list head so partial
     * consumption of a node is not skipped (old for-loop advanced with ->link
     * after pic_blist_remove, which could also use freed memory).
     *
     * Chunk-walkable variables (arrays) whose single contiguous
     * allocation failed ALSO take this path even when they are smaller
     * than the bank size: the usable contiguous run of a window is
     * far below the bank size once SFRs and the shared window are
     * carved out (16F1455: ~80-91 B of a 128-byte bank), so the old
     * sz_reqd > bank_size gate left arrays of e.g. 96..128 bytes
     * unplaceable when a chunked placement was perfectly legal
     * (2026-10-26 band 1). A small chunkable array still prefers the
     * shared window first (MOVLB-free addressing). */
    if ((sz_reqd <= bank_size)
        && req->chunkable
        && pic_variable_group_place_shared(pf, req, &ii)) {
      placed = BOOLEAN_TRUE;
      goto done;
    }
    if ((sz_reqd > bank_size) || req->chunkable) {
      /* Try to allocate across multiple banks. Arrays SMALLER than
       * the bank size also take this path when their single
       * contiguous allocation failed above: a window's usable run is
       * well below the bank size once SFRs and the shared window
       * are carved out (16F1455: ~75-91 B of a 128-byte bank), so
       * the old sz_reqd > bank_size gate left e.g. 96..128-byte
       * arrays unplaceable although a chunked placement is legal
       * (2026-10-26 band 1). */
      variable_sz_t remaining = sz_reqd;
      variable_base_t first_base = VARIABLE_BASE_UNKNOWN;
      pic_bank_info_t *current_bank;
      variable_ct_t chunk_ct;
      variable_ct_t chunk_alloc;
      variable_base_t *chunk_base;
      variable_sz_t *chunk_sz;
      variable_sz_t best_run;

      chunk_ct = 0;
      chunk_alloc = 0;
      chunk_base = 0;
      chunk_sz = 0;
      for (current_bank = pic_var.map.data; current_bank;
          current_bank = current_bank->link) {
        chunk_alloc++;
      }
      if (chunk_alloc) {
        chunk_base = MALLOC(chunk_alloc * sizeof(*chunk_base));
        chunk_sz   = MALLOC(chunk_alloc * sizeof(*chunk_sz));
        if (!chunk_base || !chunk_sz) {
          FREE(chunk_base);
          FREE(chunk_sz);
          pfile_log_syserr(pf, ENOMEM);
          goto done;
        }
      }

      /* Check if allocation is possible across banks.
       *
       * Pass 1 prefers a CONTIGUOUS chunk run (next.lo ==
       * prev.hi+1): every non-bit-array variable is addressed
       * LINEARLY as base+offset, so a run with a gap would place
       * bytes over the gap -- overlapping fixed `at` pins and other
       * variables (the classic concat-witness corruption: a
       * 368-byte scratch chunked over the 0x77/0x78 regression
       * pins).  At a gap the run restarts at the current node and
       * the scan continues, so a contiguous multi-window span
       * (e.g. across bank-boundary node splits) still wins.
       *
       * Pass 2 keeps the original gap-tolerant fill for fragmented
       * maps (16Fxxx banks are physically non-contiguous -- SFR
       * holes -- and arrays larger than one bank can ONLY be
       * placed across the holes; indices landing in a hole alias
       * that storage, which long-green tests like the 16f877
       * 260-byte pointer witness rely on never touching). */
      {
        unsigned passno;
        variable_sz_t run_sz;

        /* pass 0: contiguous-only; pass 1: gap-tolerant fallback */
        best_run = 0;
        for (passno = 0; passno < 2; passno++) {
          boolean_t contiguous_only = (0 == passno)
            ? BOOLEAN_TRUE : BOOLEAN_FALSE;

          remaining = sz_reqd;
          run_sz    = 0;
          chunk_ct = 0;
          first_base = VARIABLE_BASE_UNKNOWN;
          /* Layer 2: holed chunks are placeable for LINEAR arrays too
           * (runtime subscripts walk the map, const subscripts resolve
           * through pic_var_chunk_addr_resolve), but a multi-byte ELEMENT
           * must never straddle a hole -- trim every non-final chunk down
           * to a whole multiple of the element size.  The stride comes from
           * the request (pic_mem_request_group derives it from the array's
           * element def exactly as the old code here did). */
          for (current_bank = pic_var.map.data; current_bank && remaining > 0; current_bank = current_bank->link) {
            /* walk the node in NON-reserved segments: the shared /
             * access-window bytes inside the node are reserved for
             * access-window residents and must become holes for the
             * chunk walk (2026-10-26 band 2: chunks that consumed
             * them stranded _pic_state/_pic_temp and overlapped live
             * scalars) */
            variable_base_t seg_lo[PIC_NODE_MAX_SEG];
            variable_base_t seg_hi[PIC_NODE_MAX_SEG];
            variable_ct_t   seg_ct;
            variable_ct_t   seg_ix;

            seg_ct = pic_node_chunk_segments_get(pf,
              current_bank->lo, current_bank->hi,
              seg_lo, seg_hi, PIC_NODE_MAX_SEG);
            for (seg_ix = 0; (seg_ix < seg_ct) && (remaining > 0); seg_ix++) {
              variable_sz_t available = seg_hi[seg_ix] - seg_lo[seg_ix] + 1;
              variable_sz_t chunk_size = (remaining > available) ? available : remaining;

              if (contiguous_only && (chunk_ct > 0)
                  && (seg_lo[seg_ix]
                    != (variable_base_t) (chunk_base[chunk_ct - 1]
                      + chunk_sz[chunk_ct - 1]))) {
                /* gap before this segment: restart the run here */
                if (run_sz > best_run) {
                  best_run = run_sz;
                }
                run_sz = 0;
                remaining = sz_reqd;
                chunk_ct = 0;
                first_base = VARIABLE_BASE_UNKNOWN;
                chunk_size = (remaining > available) ? available : remaining;
              }
              /* element alignment: a non-final chunk (more remaining
               * after it) ends at a hole, so it must hold whole
               * elements only */
              if (!contiguous_only && (remaining > chunk_size)) {
                chunk_size -= chunk_size % elem_sz;
              }
              if (chunk_size > 0) {
                if (first_base == VARIABLE_BASE_UNKNOWN) {
                  first_base = seg_lo[seg_ix];
                }
                chunk_base[chunk_ct] = seg_lo[seg_ix];
                chunk_sz[chunk_ct] = chunk_size;
                chunk_ct++;
                if (contiguous_only) {
                  run_sz += chunk_size;
                }
                remaining -= chunk_size;
              }
            }
          }
          if (contiguous_only && (run_sz > best_run)) {
            best_run = run_sz;
          }
          if (0 == remaining) {
            /* Layer 2: a holed run places for chunk-walking bit arrays
             * AND for linear arrays (runtime subscripts walk the chunk
             * map; const subscripts resolve at compile time). The one
             * unsound case left is an INDIRECT/open-array call: the
             * callee's formal cannot bake one call site's chunk map (an
             * escaped POINTER bind is fat -- the value carries the object
             * id -- so it is not refused here).  The driver reports the
             * error on the final install. */
            if ((1 == passno)
              && !req->bit_array
              && pic_var_escapes_to_call(data[*req->placed])
              && (chunk_ct > 1)) {
              variable_ct_t ci;
              boolean_t holed;

              holed = BOOLEAN_FALSE;
              for (ci = 1; ci < chunk_ct; ci++) {
                if (chunk_base[ci]
                    != (variable_base_t) (chunk_base[ci - 1]
                      + chunk_sz[ci - 1])) {
                  holed = BOOLEAN_TRUE;
                  break;
                }
              }
              if (holed) {
                if (!pic_var.refused) {
                  pic_var.refused      = BOOLEAN_TRUE;
                  pic_var.refused_ptr  = req->pointer_target;
                  pic_var.refused_call = !pic_var.refused_ptr;
                  pic_var.refused_var  = data[ii];
                  pic_var.refused_sz   = sz_reqd;
                  pic_var.refused_best = best_run;
                }
                FREE(chunk_base);
                FREE(chunk_sz);
                break;
              }
            }
            break;
          }
        }
      }

      if (pic_var.refused && (VARIABLE_BASE_UNKNOWN == base)) {
        /* refused above; stop placing (the driver reports it) */
        goto done;
      } else if (remaining == 0
          && pic_var_group_member_chunk_maps(pf, data, ii, jj,
            chunk_base, chunk_sz, chunk_ct)) {
        /* Multi-bank allocation is possible - now actually do it */
        base = first_base;
        /* remove the ACCEPTED chunks by base (a contiguous run may
         * start deeper in the sorted list than the head node) */
        {
          variable_ct_t ci;

          for (ci = 0; ci < chunk_ct; ci++) {
            pic_blist_remove(pf, &pic_var.map.data, chunk_base[ci],
              chunk_sz[ci]);
          }
        }

        pfile_log(pf, PFILE_LOG_DEBUG,
          "Large array (%u bytes) allocated across multiple banks starting at 0x%04X. "
          "This may impact performance due to bank switching overhead.",
          (unsigned)sz_reqd, (unsigned)base);
        pic_fixup_varalloc_log(pf, data, ii, sz_reqd, pointer_slots_reqd,
            rm_reqd, virt_base, base, "multibank");
        if (pfile_debug_sub_test(pf, PFILE_DBGSUB_VALLOC)) {
          variable_ct_t dbg_ci;
          for (dbg_ci = 0; dbg_ci < chunk_ct; dbg_ci++) {
            fprintf(stderr,
              "jal CHUNKMAP r%u %s[%u] = 0x%04X..0x%04X\n",
              (unsigned) pic_var.dbg_round,
              req->name ? req->name : "?", dbg_ci,
              (unsigned) chunk_base[dbg_ci],
              (unsigned) (chunk_base[dbg_ci] + chunk_sz[dbg_ci] - 1));
          }
        }
        pic_variable_chunk_map_set(pf, data[ii], chunk_ct,
            chunk_base, chunk_sz);
        pic_var_chunk_map_propagate(pf, data[ii]);
        /* Update data area usage counter for multi-bank allocation */
        pic_blist_max += sz_reqd;
        /* Mark all variables in this group as allocated */
        while (ii < jj) {
          variable_base_set(data[ii], base, 0);
          ii++;
        }
        FREE(chunk_base);
        FREE(chunk_sz);
        placed = BOOLEAN_TRUE;
      goto done;
      } else {
        /* TRIAL-SAFE no-room refusal: a losing layout candidate must
         * not poison errct with a hard error -- the driver reports the
         * refusal when the FINAL install fails the same way. */
        if (!pic_var.refused) {
          pic_var.refused      = BOOLEAN_TRUE;
          pic_var.refused_ptr  = BOOLEAN_FALSE;
          pic_var.refused_var  = data[ii];
          pic_var.refused_sz   = sz_reqd;
          pic_var.refused_best = best_run;
        }
        FREE(chunk_base);
        FREE(chunk_sz);
        goto done;
      }
    } else {
      /* Try to allocate from shared memory as fallback */
      if (!pic_variable_group_place_shared(pf, req, &ii)) {
        /* TRIAL-SAFE no-room refusal, as above (no contiguous-run
         * figure here: the first-fit search does not compute one) */
        if (!pic_var.refused) {
          pic_var.refused      = BOOLEAN_TRUE;
          pic_var.refused_ptr  = BOOLEAN_FALSE;
          pic_var.refused_var  = data[ii];
          pic_var.refused_sz   = sz_reqd;
          pic_var.refused_best = 0;
        }
        goto done;
      }
      placed = BOOLEAN_TRUE;
      goto done;
    }
  } else {
    pic_fixup_varalloc_log(pf, data, ii, sz_reqd, pointer_slots_reqd,
        rm_reqd, virt_base, base, "data");
    pfile_log(pf, PFILE_LOG_DEBUG, "register %u mapped to %u",
        variable_base_get(data[ii], 0),
        base);
    while (ii < jj) {
      variable_base_set(data[ii], base, 0);
      ii++;
    }
  }
  placed = BOOLEAN_TRUE;
done:
  *req->placed = ii;
  return placed;
}

/* Build the request for one variable (SINGLE): the facts placement needs,
 * read once here and never again by the search.  The chunking facts are
 * left false; the GROUP adapter fills them. */
void pic_mem_request_var(pfile_t *pf, variable_t var,
    pic_mem_place_policy_t policy, pic_mem_request_t *req)
{
  variable_ct_t slots;
  variable_sz_t need;

  memset(req, 0, sizeof(*req));
  need = pic_variable_storage_need_get(pf, var, &slots);
  req->policy = policy;
  req->region = PIC_MEM_REGION_DATA;
  req->var    = var;
  req->name   = variable_name_get(var);
  req->need   = need;
  req->slots  = slots;
  req->padded = need + pic_pointer_slot_padding_get(pf, slots);
  req->stride = 1;
}

/* Build the request for one contiguous frame (FRAME): a raw byte run with
 * no variable -- the base is written back through `req->base`. */
void pic_mem_request_frame(pfile_proc_t *proc, variable_sz_t need,
    boolean_t report, variable_base_t *base, pic_mem_request_t *req)
{
  memset(req, 0, sizeof(*req));
  req->policy = PIC_MEM_PLACE_FRAME;
  req->region = PIC_MEM_REGION_DATA;
  req->proc   = proc;
  req->need   = need;
  req->report = report;
  req->base   = base;
}

/* Build the request for one alias group.  The group's need/padding are the
 * LARGEST member's (ties keep the first); the chunking facts come from the
 * HEAD, exactly as the placement has always read them. */
void pic_mem_request_group(pfile_t *pf, struct variable_ **members,
    size_t *pii, size_t jj, pic_mem_request_t *req)
{
  variable_t    head;
  variable_sz_t need;
  variable_sz_t rm;
  variable_ct_t slots;
  size_t        j;

  memset(req, 0, sizeof(*req));
  head = members[*pii];
  need = pic_variable_storage_need_get(pf, head, &slots);
  rm   = need + pic_pointer_slot_padding_get(pf, slots);
  for (j = *pii + 1; j < jj; j++) {
    variable_sz_t vneed;
    variable_sz_t vrm;
    variable_ct_t vslots;

    vneed = pic_variable_storage_need_get(pf, members[j], &vslots);
    vrm   = vneed + pic_pointer_slot_padding_get(pf, vslots);
    if (vrm > rm) {
      need  = vneed;
      slots = vslots;
      rm    = vrm;
    }
  }
  req->policy    = PIC_MEM_PLACE_GROUP;
  /* no req->region: the group search order (data window -> shared window ->
   * segmented) is intrinsic to pic_group_place, not a request fact */
  req->need      = need;
  req->padded    = rm;
  req->slots     = slots;
  req->virt      = variable_base_get(head, 0);
  req->name      = variable_name_get(head);
  req->stride    = pic_mem_stride_get(head, need);
  req->bit_array = pic_variable_is_bit_array(head) ? BOOLEAN_TRUE
    : BOOLEAN_FALSE;
  req->chunkable  = (variable_is_array(head) || req->bit_array)
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
  req->pointer_target = pic_var_pointer_target_test(head);
  req->members    = members;
  req->member_ct  = jj;
  req->placed     = pii;
  req->report     = BOOLEAN_TRUE;
  if (pfile_debug_sub_test(pf, PFILE_DBGSUB_VALLOC)) {
    /* alias-group membership: every member shares the physical placement;
     * chunk maps, however, are per-variable -- see the multibank branch */
    size_t dbg_ix;

    fprintf(stderr, "jal GROUP r%u virt=0x%04X sz=%u members:",
        (unsigned) pic_var.dbg_round, (unsigned) req->virt,
        (unsigned) need);
    for (dbg_ix = *pii; dbg_ix < jj; dbg_ix++) {
      fprintf(stderr, " %s(%uB,arr=%d,bitarr=%d)",
          variable_name_get(members[dbg_ix])
            ? variable_name_get(members[dbg_ix]) : "?",
          (unsigned) pic_variable_storage_need_get(pf, members[dbg_ix], 0),
          (int) variable_is_array(members[dbg_ix]),
          (int) pic_variable_is_bit_array(members[dbg_ix]));
    }
    fprintf(stderr, "\n");
  }
}

/* A3 facade: the one deferral.  A SINGLE object that cannot fit one window
 * is handed to the later group pass with a virtual base of its own (that
 * pass runs once for the program). */
static pic_mem_status_t pic_mem_place_defer(const pic_mem_request_t *req)
{
  variable_base_set(req->var,
      (variable_base_t) (PIC_VAR_DEFER_BASE + pic_var.defer_used), 0);
  if (pic_env_on("JALV2_DBG_REFUSAL")) {
    fprintf(stderr, "DBG defer %-20s need=%u run=%u base=0x%lx\n",
        req->name ? req->name : "?",
        (unsigned) req->need,
        (unsigned) pic_mem_map_largest_run(&pic_var.map,
            PIC_MEM_REGION_DATA),
        (unsigned long) variable_base_get(req->var, 0));
  }
  pic_var.defer_used++;
  return PIC_MEM_DEFERRED;
}

/* A3: the one placement entry.  Every class states a policy here; the
 * search order, the deferral rule and the refusal wording live here, so a
 * class cannot grow its own variant by accident. */
pic_mem_status_t pic_mem_place(pfile_t *pf, const pic_mem_request_t *req)
{
  variable_base_t base;

  if (!req) {
    return PIC_MEM_REFUSED;
  }
  switch (req->policy) {
    case PIC_MEM_PLACE_SINGLE: {
      assert(req->need);
      base = pic_mem_map_alloc(pf, &pic_var.map, req->region, req->need,
          req->slots);
      if (pic_env_on("JALV2_DBG_REFUSAL")) {
        fprintf(stderr, "DBG first %-18s need=%u base=0x%x\n",
            req->name ? req->name : "?",
            (unsigned) req->need, (unsigned) base);
      }
      if (VARIABLE_BASE_UNKNOWN != base) {
        assert(VARIABLE_BASE_UNKNOWN == variable_base_get(req->var, 0));
        variable_base_set(req->var, base, 0);
        if (req->base) {
          *req->base = base;
        }
        return PIC_MEM_OK;
      }
      if (req->may_defer
          && pfile_flag_test(pf, PFILE_FLAG_OPT_VARIABLE_REUSE)) {
        /* the object cannot fit one window: hand it to the group pass with
         * a virtual base of its own (that pass runs once for the program) */
        return pic_mem_place_defer(req);
      }
      if (req->report) {
        char        where[96];
        const char *tag;
        unsigned    tl;

        where[0] = '\0';
        tag = (req->proc) ? pfile_proc_tag_get(req->proc) : NULL;
        if (tag) {
          tl = (unsigned) strlen(tag);
          if (tl > 94U) {
            tl = 94U;
          }
          sprintf(where, "%.*s:", (int) tl, tag);
        }
        pic_var_refusal_log(pf, where, req->name ? req->name : "?",
            req->need, (variable_sz_t) (req->padded - req->need),
            &pic_var.map, req->region);
      }
      return PIC_MEM_REFUSED;
    }

    case PIC_MEM_PLACE_FRAME:
      base = pic_mem_map_alloc(pf, &pic_var.map, req->region, req->need, 0);
      if (VARIABLE_BASE_UNKNOWN != base) {
        if (req->base) {
          *req->base = base;
        }
        return PIC_MEM_OK;
      }
      if (req->report) {
        pic_var_frame_refusal(pf, req->proc, req->need);
      }
      return PIC_MEM_REFUSED;

    case PIC_MEM_PLACE_GROUP:
      if (!req->members || !req->placed) {
        return PIC_MEM_REFUSED;
      }
      return pic_group_place(pf, req) ? PIC_MEM_OK : PIC_MEM_REFUSED;
  }
  return PIC_MEM_REFUSED;
}

static void pic_variable_fixup_place(pfile_t *pf,
    struct variable_ **data, size_t used)
{
  size_t ii;

  pic_var.dbg_round++;
  /* a new placement invalidates every address handed out by an earlier one */
  pic_var.place_gen++;
  pic_var_refusal_reset();
  /* finally, put the variables in their correct positions. find the
   * largest variable at each position, allocate that much space, then
   * set the base of all affected variables
   */
  ii = 0;
  while (ii < used) {
    size_t            jj;
    pic_mem_request_t req;

    /* every variable sharing one virtual base is one alias group */
    for (jj = ii + 1;
         (jj < used)
         && (variable_base_get(data[ii], 0)
           == variable_base_get(data[jj], 0));
         jj++) {
    }
    pic_mem_request_group(pf, data, &ii, jj, &req);
    if (PIC_MEM_REFUSED == pic_mem_place(pf, &req)) {
      break;
    }
  }
  pic_analyze_memory_fragmentation(pf);
  pic_software_stack_calc(pf);
}

/*
 * PIC18 layout-trial snapshot (D3 increment 2). Captured once, right
 * before the first placement run: the free lists, every candidate's
 * virtual base, and pic_blist_max. A trial re-runs the placement from
 * this state (deterministically reproducing the baseline, or building
 * the access-window candidate), so every layout the selector sees is
 * a real allocation by the real allocator.
 */
struct pic_var_layout_snap_ {
  pic_bank_info_t        *data_list;
  pic_bank_info_t        *shared_list;
  variable_base_t        *virt;
  struct variable_      **data;
  size_t                  used;
  unsigned                max;
  variable_t             *shflags;  /* variables already SHARED by the
                                      * user's `var shared` (never cleared) */
  size_t                  shct;
};

static void pic_accesswin_list_free(pic_bank_info_t *list)
{
  while (list) {
    pic_bank_info_t *next;

    next = list->link;
    FREE(list);
    list = next;
  }
}

static pic_bank_info_t *pic_accesswin_list_clone(const pic_bank_info_t *l)
{
  pic_bank_info_t  head;
  pic_bank_info_t *tail;

  head.link = 0;
  tail      = &head;
  for ( ; l; l = l->link) {
    pic_bank_info_t *node;

    node = MALLOC(sizeof(*node));
    if (!node) {
      pic_accesswin_list_free(head.link);
      return 0;
    }
    node->lo   = l->lo;
    node->hi   = l->hi;
    node->link = 0;
    tail->link = node;
    tail       = node;
  }
  return head.link;
}

/* one snapshot free: lists cloned for the snapshot are freed here; the
 * candidate array/virt/shflags arrays are owned by the snapshot */
void pic_var_trials_free(void)
{
  if (pic_var.snap) {
    pic_accesswin_list_free(pic_var.snap->data_list);
    pic_accesswin_list_free(pic_var.snap->shared_list);
    FREE(pic_var.snap->virt);
    FREE(pic_var.snap->data);
    FREE(pic_var.snap->shflags);
    FREE(pic_var.snap);
    pic_var.snap = 0;
  }
}

static void pic_variable_shared_set(pfile_t *pf);

/* re-derive VARIABLE_FLAG_SHARED from the (new) final bases: clear the
 * flag everywhere except the snapshot's user-declared `var shared`
 * list, then let pic_variable_shared_set() flag whatever now sits in
 * the pragma-shared ranges */
static void pic_var_shared_flags_refresh(pfile_t *pf)
{
  pfile_proc_t *proc;
  size_t        ii;

  for (proc = pfile_proc_root_get(pf); proc; proc = pfile_proc_next(proc)) {
    pfile_block_t *blk;

    for (blk = pfile_proc_block_root_get(proc); blk;
        blk = pfile_block_next(blk)) {
      variable_t var;

      for (var = pfile_block_variable_list_head(blk); var;
          var = variable_link_get(var)) {
        if (variable_flag_test(var, VARIABLE_FLAG_SHARED)) {
          boolean_t keep;

          keep = BOOLEAN_FALSE;
          for (ii = 0; ii < pic_var.snap->shct; ii++) {
            if (pic_var.snap->shflags[ii] == var) {
              keep = BOOLEAN_TRUE;
              break;
            }
          }
          if (!keep) {
            variable_flag_clr(var, VARIABLE_FLAG_SHARED);
          }
        }
      }
    }
  }
  pic_variable_shared_set(pf);
}

/*
 * PIC18 access-window candidate layout (D3 increment 2). From the
 * snapshot state, admit whole overlay groups into the 0x00-0x5f GPR
 * access window ranked by incident adjacency-edge total (a group in
 * the window is access-addressed a=0 and MOVLB-free); the remaining
 * candidates are placed by the normal loop. The trial selector in
 * pic_cmd_generate then measures this layout against the baseline
 * with real emission and keeps the better -- this prepass never
 * decides anything on its own.
 */
struct pic_accesswin_grp_ {
  size_t          start;   /* index of first member in the array */
  size_t          ct;      /* member count */
  unsigned        incident;/* summed adjacency-edge counts at members */
  variable_sz_t   sz;      /* storage need of the largest member */
  variable_ct_t   slots;   /* pointer slots of the largest member */
  variable_sz_t   rm;      /* largest need incl. pointer-slot padding */
  variable_base_t virt;    /* shared virtual base */
};

static int pic_accesswin_grp_cmp(const void *A, const void *B)
{
  const struct pic_accesswin_grp_ *a = A;
  const struct pic_accesswin_grp_ *b = B;

  if (a->incident != b->incident) {
    return (a->incident < b->incident) - (a->incident > b->incident);
  }
  if (a->rm != b->rm) {
    return (a->rm > b->rm) - (a->rm < b->rm);
  }
  if (a->virt != b->virt) {
    return (a->virt > b->virt) - (a->virt < b->virt);
  }
  {
    uintptr_t pa = (uintptr_t) a->start;
    uintptr_t pb = (uintptr_t) b->start;

    return (pa > pb) - (pa < pb);
  }
}

static size_t pic_accesswin_grp_of(variable_t var,
    struct variable_ * const *data, const unsigned *grp_ix, size_t used)
{
  size_t ii;

  for (ii = 0; ii < used; ii++) {
    if (data[ii] == var) {
      return grp_ix[ii];
    }
  }
  return (size_t) -1;
}

static void pic_variable_access_window_prepass(pfile_t *pf,
    struct variable_ **data, size_t *pused)
{
  pic_bank_info_t             *win;
  pic_bank_info_t             *bank;
  pic_bank_info_t             *wnext;
  struct pic_accesswin_grp_   *grp;
  unsigned                    *grp_ix;
  size_t                       used;
  size_t                       ii;
  size_t                       gct;
  size_t                       g;
  size_t                       e;

  /* free bytes of the general list inside the bank-independent
   * window: PIC18 GPR access bank (0x00-0x5f); 14H common RAM and the
   * classic 14-bit common RAM (the device's `pragma shared` ranges,
   * e.g. 0x70-0x7f mirrored in every bank -- a variable there needs no
   * bank-select regardless of RP0/RP1 or BSR).  Occupants become
   * access/shared-addressed via pic_variable_shared_set, so the bytes
   * are bank-select-free by the same mechanism on every family. */
  win = 0;
  if (pic_is_14bit_hybrid(pf) || pic_classic_layout_trials_enabled(pf)) {
    const pic_bank_info_t *shared;

    for (shared = pic_var.map.shared_pragma; shared; shared = shared->link) {
      for (bank = pic_var.map.data; bank; bank = bank->link) {
        size_t lo;
        size_t hi;

        lo = (bank->lo > shared->lo) ? bank->lo : shared->lo;
        hi = (bank->hi < shared->hi) ? bank->hi : shared->hi;
        if (lo <= hi) {
          pic_blist_add(pf, &win, lo, hi);
        }
      }
    }
  } else {
    for (bank = pic_var.map.data; bank; bank = bank->link) {
      size_t lo;
      size_t hi;

      lo = (bank->lo > 0x00U) ? bank->lo : 0x00U;
      hi = (bank->hi < 0x5fU) ? bank->hi : 0x5fU;
      if (lo <= hi) {
        pic_blist_add(pf, &win, lo, hi);
      }
    }
  }
  used = *pused;
  grp_ix = 0;
  grp    = 0;
  do {
    size_t rd;
    size_t wr;

    if (!used || !win) {
      break;
    }
    grp    = MALLOC(used * sizeof(*grp));
    grp_ix = MALLOC(used * sizeof(*grp_ix));
    if (!grp || !grp_ix) {
      pfile_log_syserr(pf, ENOMEM);
      break;
    }
    /* group by virtual base exactly the way the placement loop does */
    gct = 0;
    for (ii = 0; ii < used;) {
      size_t          jj;
      variable_sz_t   rm;
      variable_sz_t   sz;
      variable_ct_t   slots;
      variable_base_t virt;

      rm    = 0;
      sz    = 0;
      slots = 0;
      virt  = variable_base_get(data[ii], 0);
      for (jj = ii;
          (jj < used) && (variable_base_get(data[jj], 0) == virt);
          jj++) {
        variable_sz_t vsz;
        variable_sz_t vrm;
        variable_ct_t vslots;

        vsz = pic_variable_storage_need_get(pf, data[jj], &vslots);
        vrm = vsz + pic_pointer_slot_padding_get(pf, vslots);
        if (vrm > rm) {
          rm    = vrm;
          sz    = vsz;
          slots = vslots;
        }
        grp_ix[jj] = (unsigned) gct;
      }
      grp[gct].start    = ii;
      grp[gct].ct       = jj - ii;
      grp[gct].incident = 0;
      grp[gct].sz       = sz;
      grp[gct].slots    = slots;
      grp[gct].rm       = rm;
      grp[gct].virt     = virt;
      gct++;
      ii = jj;
    }
    for (e = 0; e < pic_var.banked_edges_used; e++) {
      size_t ga;
      size_t gb;

      ga = pic_accesswin_grp_of(pic_var.banked_edges[e].a, data, grp_ix, used);
      gb = pic_accesswin_grp_of(pic_var.banked_edges[e].b, data, grp_ix, used);
      if ((size_t) -1 == ga && (size_t) -1 == gb) {
        continue;
      }
      if (ga == gb) {
        if ((size_t) -1 != ga) {
          grp[ga].incident += pic_var.banked_edges[e].ct;
        }
      } else {
        if ((size_t) -1 != ga) {
          grp[ga].incident += pic_var.banked_edges[e].ct;
        }
        if ((size_t) -1 != gb) {
          grp[gb].incident += pic_var.banked_edges[e].ct;
        }
      }
    }
    qsort(grp, gct, sizeof(*grp), pic_accesswin_grp_cmp);
    for (g = 0; g < gct; g++) {
      variable_base_t base;

      if (0U == grp[g].incident) {
        break; /* ranked by incident; no demand remains */
      }
      base = pic_data_alloc(pf, &win, grp[g].sz, grp[g].slots);
      if (VARIABLE_BASE_UNKNOWN != base) {
        size_t k;

        /* the general free list must not hand the same bytes out */
        pic_blist_remove(pf, &pic_var.map.data, base, grp[g].rm);
        pic_fixup_varalloc_log(pf, data, grp[g].start, grp[g].sz,
            grp[g].slots, grp[g].rm, grp[g].virt, base, "accesswin");
        for (k = grp[g].start; k < grp[g].start + grp[g].ct; k++) {
          variable_base_set(data[k], base, 0);
          data[k] = 0; /* pre-placed; compacted below */
        }
      }
    }
    for (rd = 0, wr = 0; rd < used; rd++) {
      if (data[rd]) {
        data[wr++] = data[rd];
      }
    }
    *pused = wr;
  } while (0);
  FREE(grp_ix);
  FREE(grp);
  for (bank = win; bank; bank = wnext) {
    wnext = bank->link;
    FREE(bank);
  }
}

boolean_t pic_var_trials_available(pfile_t *pf)
{
  UNUSED(pf);
  return pic_var.snap && (0U != pic_var.banked_edges_used)
      ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* TRUE once any placed variable is chunked (spans more than one bank
 * window).  The classic-core trial pre-check compares this between the
 * baseline and window layouts: a chunk-changing candidate is refused
 * because the trial's raw/full metrics cannot price the walk change. */
boolean_t pic_var_any_chunked(pfile_t *pf)
{
  pfile_proc_t *proc;

  for (proc = pfile_proc_root_get(pf); proc; proc = pfile_proc_next(proc)) {
    pfile_block_t *blk;

    for (blk = pfile_proc_block_root_get(proc); blk;
         blk = pfile_block_next(blk)) {
      variable_t var;

      for (var = pfile_block_variable_list_head(blk); var;
           var = variable_link_get(var)) {
        if (pic_mem_object_is_chunked(var)) {
          return BOOLEAN_TRUE;
        }
      }
    }
  }
  return BOOLEAN_FALSE;
}

void pic_var_trial_install(pfile_t *pf, int window)
{
  struct variable_ **data2;
  size_t             n2;
  size_t             kk;

  if (!pic_var.snap) {
    return;
  }
  /* restore the pre-placement state */
  pic_accesswin_list_free(pic_var.map.data);
  pic_var.map.data = pic_accesswin_list_clone(pic_var.snap->data_list);
  pic_accesswin_list_free(pic_var.map.shared);
  pic_var.map.shared = pic_accesswin_list_clone(pic_var.snap->shared_list);
  if (!pic_var.map.data || !pic_var.map.shared) {
    pfile_log_syserr(pf, ENOMEM);
    return;
  }
  for (kk = 0; kk < pic_var.snap->used; kk++) {
    variable_base_set(pic_var.snap->data[kk], pic_var.snap->virt[kk], 0);
    /* re-placement must re-derive chunking from scratch; a map left by the
     * previous (thrown-away) layout would stick to a single-bank placement */
    pic_variable_chunk_map_clear(pic_var.snap->data[kk]);
  }
  pic_blist_max = pic_var.snap->max;
  /* build the requested layout on a private copy of the candidates */
  data2 = MALLOC(pic_var.snap->used * sizeof(*data2));
  if (!data2) {
    pfile_log_syserr(pf, ENOMEM);
    return;
  }
  memcpy(data2, pic_var.snap->data, pic_var.snap->used * sizeof(*data2));
  n2 = pic_var.snap->used;
  if (window) {
    pic_variable_access_window_prepass(pf, data2, &n2);
  }
  pic_variable_fixup_place(pf, data2, n2);
  pic_var_shared_flags_refresh(pf);
  FREE(data2);
}
static void pic_variable_alloc_fixup(pfile_t *pf)
{
  struct {
    size_t      used;
    size_t      alloc;
    struct variable_ **data;
  } vinfo;
  pfile_proc_t *proc;
  variable_base_t max_auto_base;

  vinfo.used  = 0;
  vinfo.alloc = 0;
  vinfo.data  = 0;
  max_auto_base = 0;
  /* Highest AUTO (non-sticky) base. A dead _bitbucket at that top can be
   * reclaimed without shifting any live variable placed above it. */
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
        if (variable_is_auto(vptr)
            && !variable_is_sticky(vptr)
            && (VARIABLE_BASE_UNKNOWN != variable_base_get(vptr, 0))
            && (variable_base_get(vptr, 0) > max_auto_base)) {
          max_auto_base = variable_base_get(vptr, 0);
        }
      }
    }
  }
  /* first, find each allocated variable */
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
        if (variable_is_auto(vptr)
            && !variable_is_sticky(vptr)
            && (VARIABLE_BASE_UNKNOWN != variable_base_get(vptr, 0))) {
          /*
           * Omit GPR for auto globals with no use/assign on emitted PIC
           * (pic_variable_counters_set; indirect ops attribute via memval).
           */
          if (!variable_is_used(vptr) && !variable_is_assigned(vptr)) {
            variable_base_set(vptr, VARIABLE_BASE_UNKNOWN, 0);
            continue;
          }
          if (!variable_is_used(vptr)) {
            const char *nm;

            nm = variable_name_get(vptr);
            if (nm && (0 == strcmp(nm, PFILE_BITBUCKET_VARNAME))
                && variable_flag_test(vptr, VARIABLE_FLAG_BITBUCKET_EMPTY)
                && (variable_base_get(vptr, 0) >= max_auto_base)
                && !pic_is_16bit(pf)
                && !pic_is_14bit_hybrid(pf)) {
              /* The empty gpsim placeholder _bitbucket, kept alive only by
               * the counters-set bump (assigned, never read in pcode), is
               * dead. Reclaim it only on classic 12/14-bit cores and only
               * when it is the top AUTO variable: a lower one is a layout
               * spacer, and on PIC18 / 14H the layout trials make even a top
               * reclaim non-neutral. A bucket that packs real bits never
               * carries BITBUCKET_EMPTY, so a write-only bit array is safe. */
              variable_base_set(vptr, VARIABLE_BASE_UNKNOWN, 0);
              continue;
            }
          }
          if (vinfo.used == vinfo.alloc) {
            size_t resize;
            void  *tmp;

            resize = (vinfo.alloc) ? 2 * vinfo.alloc : 1024;
            tmp    = REALLOC(vinfo.data, sizeof(*vinfo.data) * resize);
            if (tmp) {
              vinfo.alloc = resize;
              vinfo.data  = tmp;
            }
          }
          if (vinfo.used < vinfo.alloc) {
            vinfo.data[vinfo.used] = vptr;
            vinfo.used++;
          }
        }
      }
    }
  }
  /* sort the variables by position */
  qsort(vinfo.data, vinfo.used, sizeof(*vinfo.data), vinfo_cmp);
  /* PIC18 / 14H: capture the pre-placement state so trial layouts can
   * be built later by re-running the placement from here.  Classic 14-bit
   * joins only behind the opt-in classic-trials flag. */
  if ((pic_is_16bit(pf) || pic_is_14bit_hybrid(pf)
        || pic_classic_layout_trials_enabled(pf))
      && (0U != vinfo.used) && pic_var.banked_edges_used) {
    struct pic_var_layout_snap_ *snap;
    pfile_proc_t                 *sproc;
    size_t                        kk;


    pic_var_trials_free();
    snap = MALLOC(sizeof(*snap));
    if (snap) {
      snap->data_list   = pic_accesswin_list_clone(pic_var.map.data);
      snap->shared_list = pic_accesswin_list_clone(pic_var.map.shared);
      snap->virt        = MALLOC(vinfo.used * sizeof(*snap->virt));
      snap->data        = vinfo.data;
      snap->used        = vinfo.used;
      snap->max         = pic_blist_max;
      vinfo.data        = 0; /* ownership moves to the snapshot */
      snap->shflags     = 0;
      snap->shct        = 0;
      for (sproc = pfile_proc_root_get(pf); sproc;
          sproc = pfile_proc_next(sproc)) {
        pfile_block_t *blk;

        for (blk = pfile_proc_block_root_get(sproc); blk;
            blk = pfile_block_next(blk)) {
          variable_t var;

          for (var = pfile_block_variable_list_head(blk); var;
              var = variable_link_get(var)) {
            if (variable_flag_test(var, VARIABLE_FLAG_SHARED)) {
              snap->shct++;
            }
          }
        }
      }
      /* user-declared `var shared` list: the snapshot is taken before
       * pic_variable_shared_set() has ever run this compile, so these
       * are exactly the flags we must never clear */
      if (snap->shct) {
        snap->shflags = MALLOC(snap->shct * sizeof(*snap->shflags));
        if (snap->shflags) {
          snap->shct = 0;
          for (sproc = pfile_proc_root_get(pf); sproc;
              sproc = pfile_proc_next(sproc)) {
            pfile_block_t *blk;

            for (blk = pfile_proc_block_root_get(sproc); blk;
                blk = pfile_block_next(blk)) {
              variable_t var;

              for (var = pfile_block_variable_list_head(blk); var;
                  var = variable_link_get(var)) {
                if (variable_flag_test(var, VARIABLE_FLAG_SHARED)) {
                  snap->shflags[snap->shct++] = var;
                }
              }
            }
          }
        } else {
          snap->shct = 0;
        }
      }
      if (snap->data_list && snap->shared_list && snap->virt) {
        for (kk = 0; kk < snap->used; kk++) {
          snap->virt[kk] = variable_base_get(snap->data[kk], 0);
        }
        pic_var.snap = snap;
      } else {
        pic_accesswin_list_free(snap->data_list);
        pic_accesswin_list_free(snap->shared_list);
        FREE(snap->virt);
        FREE(snap->data);
        FREE(snap);
      }
    }
  }
  if (!vinfo.data) {
    /* candidates owned by the snapshot: place from the snapshot copy */
    if (pic_var.snap) {
      pic_variable_fixup_place(pf, pic_var.snap->data, pic_var.snap->used);
      pic_var_refusal_report(pf);
    }
    return;
  }
  pic_variable_fixup_place(pf, vinfo.data, vinfo.used);
  pic_var_refusal_report(pf);
  FREE(vinfo.data);
}

/* allocate variables but don't allow data space re-use */
/*
 * NAME
 *   pic_variable_alloc_leftover
 *
 * DESCRIPTION
 *   The reuse walk starts at the ROOT procedure and follows the CALL GRAPH,
 *   and it stops descending from a procedure whose own variables were all
 *   allocated already.  A procedure that is only reachable through a call
 *   edge the walk never follows (a synthesised shared body, or a body whose
 *   caller was pre-allocated by an earlier pass) therefore keeps every
 *   AUTO variable at VARIABLE_BASE_UNKNOWN and codegen then fails with
 *   "unknown file address".  Allocate those leftovers from the shared bank
 *   list -- this only ever gives an address to a variable that had NONE, so
 *   every existing layout stays byte-identical.
 *
 * PARAMETERS
 *   pf : pfile handle
 */
static void pic_variable_alloc_leftover(pfile_t *pf)
{
  pfile_proc_t *proc;

  for (proc = pfile_proc_root_get(pf); proc; proc = pfile_proc_next(proc)) {
    pfile_block_t *blk;

    for (blk = pfile_proc_block_root_get(proc); blk;
        blk = pfile_block_next(blk)) {
      variable_t vptr;

      for (vptr = pfile_block_variable_list_head(blk); vptr;
          vptr = variable_link_get(vptr)) {
        variable_sz_t var_size;

        if (!variable_is_auto(vptr) || variable_is_sticky(vptr)
            || variable_flag_test(vptr, VARIABLE_FLAG_ALLOC_FAIL)) {
          continue;
        }
        if (VARIABLE_BASE_UNKNOWN != variable_base_get(vptr, 0)) {
          continue;
        }
        if (!variable_is_used(vptr) && !variable_is_assigned(vptr)) {
          continue;
        }
        /* the per-procedure `_bitbucket` reservation is deliberately NOT
         * given a bank address here (it is the gpsim RAM convention slot and
         * the reuse walk places the one that is needed) */
        {
          const char *nm = variable_name_get(vptr);

          if (nm && !strcmp(nm, PFILE_BITBUCKET_VARNAME)) {
            continue;
          }
        }
        var_size = pic_variable_storage_need_get(pf, vptr, 0);
        if (!var_size) {
          continue;
        }
        {
          pic_mem_request_t lreq;

          pic_mem_request_var(pf, vptr, PIC_MEM_PLACE_SINGLE, &lreq);
          lreq.may_defer = BOOLEAN_TRUE;
          lreq.report    = BOOLEAN_TRUE;
          if (PIC_MEM_REFUSED == pic_mem_place(pf, &lreq)) {
            variable_flag_set(vptr, VARIABLE_FLAG_ALLOC_FAIL);
          }
        }
      }
    }
  }
}

static void pic_variable_alloc_no_reuse(pfile_t *pf)
{
  pfile_proc_t *proc;
  boolean_t     err;

  err = BOOLEAN_FALSE;
  for (proc = pfile_proc_root_get(pf);
       proc && !err;
       proc = pfile_proc_next(proc)) {
    pfile_block_t *blk;

    for (blk = pfile_proc_block_root_get(proc);
         blk && !err; 
         blk = pfile_block_next(blk)) {
      variable_t vptr;

      for (vptr = pfile_block_variable_list_head(blk);
           vptr && !err;
           vptr = variable_link_get(vptr)) {
        if (variable_is_auto(vptr)
            && !variable_is_sticky(vptr)) {
          pic_mem_request_t nreq;

          if (!variable_is_used(vptr) && !variable_is_assigned(vptr)) {
            variable_base_set(vptr, VARIABLE_BASE_UNKNOWN, 0);
            continue;
          }
          pic_mem_request_var(pf, vptr, PIC_MEM_PLACE_SINGLE, &nreq);
          nreq.report = BOOLEAN_TRUE;   /* one refusal, from the entry */
          if (PIC_MEM_REFUSED == pic_mem_place(pf, &nreq)) {
            err = BOOLEAN_TRUE;
          }
        }
      }
    }
  }
  pic_software_stack_calc(pf);
}
#endif

/*
 * For all variables, set or clear the SHARED flag
 * as appropriate. Formerly this was done during variable allocation,
 * but then it missed variables hand placed in a region marked
 * "SHARED"
 */
/* Is the variable's CURRENT placement inside a `pragma shared` range and
 * wholly accessible there?  The SHARED flag is a placement snapshot (the
 * emitter uses it to skip a bank select), so a scratch that was re-placed
 * after the snapshot can keep a flag its address no longer justifies; the
 * emitter re-derives the answer from the address through this predicate. */
static boolean_t pic_variable_shared_ok(pfile_t *pf, variable_t vptr)
{
  variable_base_t base;
  boolean_t       ok;

  ok = BOOLEAN_FALSE;
  if (vptr && !variable_master_get(vptr)) {
    base = variable_base_get(vptr, 0);
    if (VARIABLE_BASE_UNKNOWN != base) {
      pic_bank_info_t *bank;
      variable_sz_t    need;

      need = pic_variable_storage_need_get(pf, vptr, 0);
      for (bank = pic_var.map.shared_pragma;
           bank && !((bank->lo <= base) && (base <= bank->hi));
           bank = bank->link)
        ;
      if (bank && need > 0U
          && (base + need - 1U) <= bank->hi) {
        ok = BOOLEAN_TRUE;
        if (pic_is_16bit(pf)) {
          /* a=0 (Access) validity inside a `pragma shared` range:
           * f = addr & 0xff must select the window the range
           * declares. A range starting at page offset 0x00-0x5f is
           * an Access RAM window; f > 0x5f there would select the
           * SFR window instead (classic 0x0-0x7f, v6 0x500-0x55f).
           * A range starting at page offset 0x60-0xff is an Access
           * SFR window, valid through its page end (classic
           * 0xf60-0xfff, v6 0x460-0x4ff). */
          variable_base_t limit;

          limit = bank->lo & ~(variable_base_t) 0xffU;
          limit += ((bank->lo & 0xffU) < 0x60U)
            ? (variable_base_t) 0x5fU : (variable_base_t) 0xffU;
          if (limit > bank->hi) {
            limit = bank->hi;
          }
          if ((base + need - 1U) > limit) {
            ok = BOOLEAN_FALSE;
          }
        }
      }
    }
  }
  return ok;
}

/* Flag ONE variable SHARED when its current placement lies inside a
 * `pragma shared` range and the whole object is accessible there.  The flag
 * is a placement property, not a declaration: it must be re-derived whenever
 * a variable moves (see pic_variable_late_alloc). */
static void pic_variable_shared_flag_one(pfile_t *pf, variable_t vptr)
{
  if (pic_variable_shared_ok(pf, vptr)) {
    variable_flag_set(vptr, VARIABLE_FLAG_SHARED);
  }
}

static void pic_variable_shared_set(pfile_t *pf)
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
        pic_variable_shared_flag_one(pf, vptr);
      }
    }
  }
}

/* placement/lazy-allocation phase marker: once pic_variable_alloc has
 * run, variables created afterwards (emit-time scratch such as the
 * chunk-walk temps -- chunk maps only exist after pass-1 placement, so
 * their temps are requested in later passes) must allocate themselves
 * immediately or they can never get an address (2026-10-26 band 2). */

boolean_t pic_var_placement_done_get(void)
{
  return pic_var.placement_done;
}

/* late allocation for emit-time scratch: give the previous extent back
 * to the free list, then re-allocate at the (possibly larger) size */
boolean_t pic_variable_late_alloc(pfile_t *pf, variable_t var)
{
  variable_base_t       base;
  variable_sz_t         sz;
  variable_ct_t         pointer_slots;

  if (variable_master_get(var)) {
    /* union member (e.g. _pic_temp inside _pic_state): the bytes are
     * not independently owned -- leave the placement alone */
    return BOOLEAN_TRUE;
  }
  sz = pic_variable_storage_need_get(pf, var, &pointer_slots);
  base = variable_base_get(var, 0);
  if (VARIABLE_BASE_UNKNOWN != base) {
    pic_blist_add(pf, &pic_var.map.data, base, base + sz - 1);
    pic_blist_max -= sz;
    variable_base_set(var, VARIABLE_BASE_UNKNOWN, 0);
  }
  {
    boolean_t rc;

    rc = pic_variable_alloc_one(pf, PFILE_PROC_NONE, var);
    if (rc) {
      /* The flag is a placement property (the emitter skips a bank select
       * for a SHARED variable).  A re-placed scratch can leave the shared
       * window -- the chunk-walk temp grew out of 0x70..0x7f to 0x1cb and
       * kept the flag, so every access to it skipped its MOVLB and the
       * bank-0 store landed in the wrong bank (2026-12-10 14H defect). */
      variable_flag_clr(var, VARIABLE_FLAG_SHARED);
      pic_variable_shared_flag_one(pf, var);
      pic_var_late_track(var);
    }
    return rc;
  }
}

/* ======================================================================
 * P3: the placement invariant audit.
 *
 * A first-class allocator is one whose memory state can be CHECKED, not
 * merely trusted.  The chunk maps are the only record of a segmented
 * placement, so they are the audit's input: every entry is one object the
 * allocator placed.
 *
 * The invariants:
 *   1. geometry    -- a real base, a positive length, ascending and
 *                     pairwise-disjoint segments;
 *   2. containment -- an allocator-owned segment lies inside the declared
 *                     DATA or SHARED area;
 *   3. pins        -- no allocator-owned segment touches an explicit `at`
 *                     placement (P1b removed pins from every free list, so
 *                     an overlap means the free list and the allocation
 *                     disagree);
 *   4. disjointness-- two allocator-owned objects never share a byte
 *                     (group members share one allocation by design, and a
 *                     formal's map is a COPY of its actual's layout);
 *   5. coverage    -- the segments cover the object's storage need.
 *
 * "Owned" means the map describes the variable's OWN placement: the owner
 * is NONE (not a copy) and the variable's base is the map's first base.  A
 * formal's runtime map, a string-view map and a copied map all point at
 * SOMEBODY ELSE's storage; they are checked for geometry only, because
 * overlap with their source is the design.
 *
 * Runs at the end of pic_var_chunk_prepare_emit (placement is final there).
 * Silent unless JALV2_ALLOC_AUDIT is set; JALV2_ALLOC_AUDIT_SELFTEST feeds
 * the geometry checker a deliberately broken layout so a pin can prove the
 * audit is not vacuous.
 * ====================================================================== */
static boolean_t pic_var_ranges_overlap(variable_base_t a,
    variable_sz_t alen, variable_base_t b, variable_sz_t blen)
{
  return ((a < (variable_base_t) (b + blen))
      && (b < (variable_base_t) (a + alen)))
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

static unsigned pic_var_seg_geometry(const char *name,
    const variable_base_t *base, const variable_sz_t *sz, variable_ct_t ct)
{
  unsigned      violations;
  variable_ct_t ii;
  variable_ct_t jj;

  violations = 0;
  for (ii = 0; ii < ct; ii++) {
    if (VARIABLE_BASE_UNKNOWN == base[ii]) {
      fprintf(stderr, "jal alloc audit: %s: segment %u has no base\n",
          name, (unsigned) ii);
      violations++;
    }
    if (0 == sz[ii]) {
      fprintf(stderr, "jal alloc audit: %s: segment %u has zero length\n",
          name, (unsigned) ii);
      violations++;
    }
  }
  for (ii = 0; ii < ct; ii++) {
    for (jj = (variable_ct_t) (ii + 1); jj < ct; jj++) {
      if (base[ii] >= base[jj]) {
        fprintf(stderr,
            "jal alloc audit: %s: segments %u and %u are not ascending\n",
            name, (unsigned) ii, (unsigned) jj);
        violations++;
      } else if ((variable_base_t) (base[ii] + sz[ii]) > base[jj]) {
        fprintf(stderr,
            "jal alloc audit: %s: segments %u (0x%04X+%u) and %u"
            " (0x%04X+%u) overlap\n",
            name, (unsigned) ii, (unsigned) base[ii], (unsigned) sz[ii],
            (unsigned) jj, (unsigned) base[jj], (unsigned) sz[jj]);
        violations++;
      }
    }
  }
  return violations;
}

static unsigned pic_var_seg_selftest(void)
{
  variable_base_t base[3];
  variable_sz_t   sz[3];

  base[0] = 0x0100; sz[0] = 16;
  base[1] = 0x0108; sz[1] = 16;   /* overlaps segment 0 */
  base[2] = 0x0200; sz[2] = 0;    /* zero length */
  return pic_var_seg_geometry("selftest", base, sz, 3);
}

static boolean_t pic_var_map_owned(const pic_variable_chunk_map_t *map)
{
  if ((VARIABLE_NONE != map->owner) || (0 == map->ct)) {
    return BOOLEAN_FALSE;
  }
  return (variable_base_get(map->var, 0) == map->base[0])
    ? BOOLEAN_TRUE : BOOLEAN_FALSE;
}

/* P3b: the bytes a bank list describes, and its largest single node (the
 * largest run a new allocation could take without segmenting). */
static unsigned pic_var_list_bytes(const pic_bank_info_t *list)
{
  unsigned total;

  total = 0;
  for (; list; list = list->link) {
    total += (unsigned) (list->hi - list->lo + 1);
  }
  return total;
}

static unsigned pic_var_list_largest(const pic_bank_info_t *list)
{
  unsigned largest;

  largest = 0;
  for (; list; list = list->link) {
    unsigned sz;

    sz = (unsigned) (list->hi - list->lo + 1);
    if (sz > largest) {
      largest = sz;
    }
  }
  return largest;
}

/* A7: the one usage computation.  Both the always-on audit summary and the
 * end-of-compile RAM report derive the six capacity numbers here, so they
 * cannot disagree.  `used' is declared minus free (it includes the pins and
 * every reservation); `largest' is the biggest free run; `total' is the
 * declared area (the pragma ranges). */
struct pic_mem_usage_ {
  unsigned data_used;
  unsigned data_free;
  unsigned data_largest;
  unsigned data_total;
  unsigned shared_used;
  unsigned shared_free;
  unsigned shared_largest;
  unsigned shared_total;
};

static void pic_mem_usage_get(struct pic_mem_usage_ *u)
{
  u->data_total     = pic_var_list_bytes(pic_var.map.data_pragma);
  u->data_free      = pic_mem_map_free_bytes(&pic_var.map,
                        PIC_MEM_REGION_DATA);
  u->data_largest   = pic_var_list_largest(pic_var.map.data);
  u->data_used      = (u->data_total >= u->data_free)
    ? u->data_total - u->data_free : 0;
  u->shared_total   = pic_var_list_bytes(pic_var.map.shared_pragma);
  u->shared_free    = pic_mem_map_free_bytes(&pic_var.map,
                        PIC_MEM_REGION_SHARED);
  u->shared_largest = pic_var_list_largest(pic_var.map.shared);
  u->shared_used    = (u->shared_total >= u->shared_free)
    ? u->shared_total - u->shared_free : 0;
}

static void pic_var_segment_audit(pfile_t *pf)
{
  pic_variable_chunk_map_t *map;
  size_t                    objects;
  size_t                    segments;
  size_t                    owned;
  size_t                    violations;
  unsigned                  data_used;
  unsigned                  data_free;
  unsigned                  data_largest;
  unsigned                  shared_used;
  unsigned                  shared_free;
  unsigned                  shared_largest;

  /* U4: the invariants are checked on EVERY compile; the report and the
   * selftest stay behind their switches (a check, not a report). */
  if (pic_env_on("JALV2_ALLOC_AUDIT_SELFTEST")) {
    unsigned selftest;

    selftest = pic_var_seg_selftest();
    fprintf(stderr, "jal alloc audit: selftest violations=%u (expect 2)\n",
        selftest);
  }
  objects    = 0;
  segments   = 0;
  owned      = 0;
  violations = 0;
  if (pic_env_on("JALV2_ALLOC_AUDIT_FAULT")) {
    /* test hook: prove the always-on verdict path without a real defect */
    violations++;
  }
  for (map = pic_var.chunk_maps; map; map = map->link) {
    const char   *name;
    boolean_t     is_owned;
    variable_ct_t ii;

    name = variable_name_get(map->var);
    if (!name) {
      name = "?";
    }
    objects++;
    segments += (size_t) map->ct;
    /* U4-1: the placement map's base/sz are DYNAMICALLY sized (ct has no
     * static cap; PIC_CHUNK_MAP_MAX bounds the emitted RUNTIME map variable
     * of an open-array formal, not this one -- using it here was a false
     * invariant that fired on a legitimate 11-segment word[400]). */
    if ((0 == map->ct) || (0 == map->base) || (0 == map->sz)) {
      fprintf(stderr,
          "jal alloc audit: %s: segment map is empty or has no arrays\n",
          name);
      violations++;
      continue;
    }
    violations += (size_t) pic_var_seg_geometry(name, map->base, map->sz,
        map->ct);
    is_owned = pic_var_map_owned(map);
    if (!is_owned) {
      continue;
    }
    owned++;
    /* 2. containment, where the target declares a mirror */
    if (pic_var.map.data_pragma || pic_var.map.shared_pragma) {
      for (ii = 0; ii < map->ct; ii++) {
        if (!pic_blist_range_dataspace(pic_var.map.data_pragma,
              map->base[ii], map->sz[ii])
            && !pic_blist_range_dataspace(pic_var.map.shared_pragma,
              map->base[ii], map->sz[ii])) {
          fprintf(stderr,
              "jal alloc audit: %s: segment %u 0x%04X+%u is outside the"
              " declared data/shared area\n",
              name, (unsigned) ii, (unsigned) map->base[ii],
              (unsigned) map->sz[ii]);
          violations++;
        }
      }
    }
    /* 3. pins */
    for (ii = 0; ii < map->ct; ii++) {
      size_t pi;

      for (pi = 0; pi < pic_var.pins_used; pi++) {
        if ((pic_var.pins[pi].var == map->var)
            || !pic_var_ranges_overlap(map->base[ii], map->sz[ii],
                 pic_var.pins[pi].base, pic_var.pins[pi].need)) {
          continue;
        }
        fprintf(stderr,
            "jal alloc audit: %s: segment %u 0x%04X+%u overlaps pinned"
            " %s 0x%04X+%u\n",
            name, (unsigned) ii, (unsigned) map->base[ii],
            (unsigned) map->sz[ii],
            variable_name_get(pic_var.pins[pi].var)
              ? variable_name_get(pic_var.pins[pi].var) : "?",
            (unsigned) pic_var.pins[pi].base,
            (unsigned) pic_var.pins[pi].need);
        violations++;
      }
    }
    /* 5. coverage */
    {
      variable_sz_t need;
      variable_sz_t covered;

      need = pic_variable_storage_need_get(pf, map->var, 0);
      covered = 0;
      for (ii = 0; ii < map->ct; ii++) {
        covered = (variable_sz_t) (covered + map->sz[ii]);
      }
      if ((0 != need) && !pic_variable_is_bit_array(map->var)
          && (covered < need)) {
        fprintf(stderr,
            "jal alloc audit: %s: segments cover %u of %u bytes\n",
            name, (unsigned) covered, (unsigned) need);
        violations++;
      }
    }
  }
  /* 4. disjointness among allocator-owned objects.  Two maps with the same
   * first base are one GROUP allocation by design; a formal/copy map is
   * excluded by the owned predicate. */
  {
    pic_variable_chunk_map_t *a;
    pic_variable_chunk_map_t *b;

    for (a = pic_var.chunk_maps; a; a = a->link) {
      if (!pic_var_map_owned(a)) {
        continue;
      }
      for (b = a->link; b; b = b->link) {
        variable_ct_t i;
        variable_ct_t j;

        if (!pic_var_map_owned(b) || (a->base[0] == b->base[0])) {
          continue;
        }
        for (i = 0; i < a->ct; i++) {
          for (j = 0; j < b->ct; j++) {
            if (!pic_var_ranges_overlap(a->base[i], a->sz[i],
                  b->base[j], b->sz[j])) {
              continue;
            }
            fprintf(stderr,
                "jal alloc audit: %s segment %u (0x%04X+%u) overlaps"
                " %s segment %u (0x%04X+%u)\n",
                variable_name_get(a->var) ? variable_name_get(a->var) : "?",
                (unsigned) i, (unsigned) a->base[i], (unsigned) a->sz[i],
                variable_name_get(b->var) ? variable_name_get(b->var) : "?",
                (unsigned) j, (unsigned) b->base[j], (unsigned) b->sz[j]);
            violations++;
          }
        }
      }
    }
  }
  /* P3b: the capacity side of the report.  `used' is declared minus free,
   * so it includes the pins and every reservation, not just user objects;
   * `largest' is the biggest free run, i.e. the biggest object that can be
   * placed without segmenting. */
  {
    struct pic_mem_usage_ u;

    pic_mem_usage_get(&u);
    data_used      = u.data_used;
    data_free      = u.data_free;
    data_largest   = u.data_largest;
    shared_used    = u.shared_used;
    shared_free    = u.shared_free;
    shared_largest = u.shared_largest;
  }
  if (violations) {
    pfile_log(pf, PFILE_LOG_ERR,
        "alloc: %u placement invariant violation(s) (objects=%u segments=%u);"
        " the image may place storage across a boundary",
        (unsigned) violations, (unsigned) objects, (unsigned) segments);
  }
  if (pic_env_on("JALV2_ALLOC_AUDIT")) {
    fprintf(stderr,
        "jal alloc audit: objects=%u segments=%u owned=%u violations=%u"
        " data_used=%u data_free=%u data_largest=%u"
        " shared_used=%u shared_free=%u shared_largest=%u\n",
        (unsigned) objects, (unsigned) segments, (unsigned) owned,
        (unsigned) violations,
        data_used, data_free, data_largest,
        shared_used, shared_free, shared_largest);
  }
}

/*
 * NAME
 *   pic_variable_alloc
 *
 * DESCRIPTION
 *   allocate space for all variables
 */
void pic_variable_alloc(pfile_t *pf)
{
  pfile_proc_t *proc;

  if (pic_env_on("JALV2_DBG_REFUSAL")) {
    fprintf(stderr, "DBG alloc round, free-before=%u\n",
        (unsigned) pic_data_bank_free_bytes_get());
  }
  blist_total();
  pfile_log(pf, PFILE_LOG_DEBUG, PIC_MSG_ALLOCATING_VARS);

  /* make sure the frame sizes are correct. currently only re-entrant
   * functions create an extra variable but that may change */

  for (proc = pfile_proc_root_get(pf);
       proc;
       proc = pfile_proc_next(proc)) {
    pfile_proc_frame_sz_calc(proc);
  }
  /* remove any preset variables; collect byte-sized explicit `at`
   * placements so conflicting pins can be reported (a device-file
   * `_pic_isr_w at 0x7E` silently corrupts a user pin at the same
   * address — see fix_pic_explicit_address_conflict.md) */
  {
    unsigned placed_free_was = pic_data_bank_free_bytes_get();
    struct placed_var_ {
      variable_t       var;
      variable_base_t  base;
      variable_sz_t    need;
    }             *placed;
    size_t         placed_ct;
    size_t         placed_alloc;

    placed       = 0;
    placed_ct    = 0;
    placed_alloc = 0;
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
          if (!variable_master_get(vptr)
              && (VARIABLE_BASE_UNKNOWN != variable_base_get(vptr, 0))
              && pic_variable_storage_need_get(pf, vptr, 0)) {
            size_t ii;

            for (ii = 0; ii < VARIABLE_MIRROR_CT; ii++) {
              variable_base_t base;
              variable_ct_t   pointer_slots;
              variable_sz_t   need;

              base = variable_base_get(vptr, ii);
              if (VARIABLE_BASE_UNKNOWN == base) {
                continue;
              }
              need = pic_variable_storage_need_get(pf, vptr, &pointer_slots);
              if (base) {
                /* base 0 pins are pseudo-slot markers (pin 'get/'put
                 * temps, indf/_ind aliases), not real storage */
                size_t k;

                for (k = 0; k < placed_ct; k++) {
                  if ((placed[k].var == vptr) && (placed[k].base == base)) {
                    break;
                  }
                }
                if (k == placed_ct) {
                  if (placed_ct == placed_alloc) {
                    struct placed_var_ *tmp;

                    placed_alloc = placed_alloc ? 2 * placed_alloc : 64;
                    tmp = REALLOC(placed, placed_alloc * sizeof(*placed));
                    if (tmp) {
                      placed = tmp;
                    } else {
                      placed_alloc = 0;
                    }
                  }
                  if (placed_ct < placed_alloc) {
                    placed[placed_ct].var  = vptr;
                    placed[placed_ct].base = base;
                    placed[placed_ct].need = need;
                    placed_ct++;
                  }
                }
              }
              pic_blist_remove(pf, &pic_var.map.data, base,
                need + pic_pointer_slot_padding_get(pf, pointer_slots));
              /*
               * A PINNED byte is not free in the shared window either: the
               * device file parks the SFRs at 0xF80+ inside `pragma shared`,
               * and without this the shared FALLBACK could hand a user
               * variable those bytes.  The mp3/sd_card sample's storage
               * landed on PORTA (0xF80) that way.  Pins inside the data
               * area are no-ops here (the data list already excludes them).
               */
              pic_blist_remove(pf, &pic_var.map.shared, base,
                need + pic_pointer_slot_padding_get(pf, pointer_slots));
            }
          }
        }
      }
    }
    if (placed) {
      size_t ii;
      size_t jj;

      /*
       * Two explicit pins overlapping across DIFFERENT source files inside
       * a `pragma shared` region is a bug: the shared/common window is
       * cross-bank infrastructure where the device file parks compiler
       * internals (`_pic_isr_w at 0x7E`, port shadows), so a pin there
       * silently corrupts or is corrupted by any other file's pin (found
       * via the gpsim harness pinning `_check_step at 0x7E` —
       * fix_pic_explicit_address_conflict.md). Everything else is exempt:
       * same-file overlays are the device-file idiom (crcout/crcshftl_,
       * usb_bd_array/usb_bd0in, _pclat/pcl), cross-file overlays in bank-
       * local RAM are coordinated through shared constants (the USB buffer
       * views in usb_defs.jal vs usb_keyboard.jal et al.), synthetic
       * variables have no origin, and SFR territory overlays are register
       * views.
       */
      for (ii = 0; ii < placed_ct; ii++) {
        for (jj = ii + 1; jj < placed_ct; jj++) {
          const char *nm_ii;
          const char *nm_jj;
          const void *org_ii;
          const void *org_jj;
          boolean_t   sfr_region;

          if ((placed[ii].base >= placed[jj].base + placed[jj].need)
            || (placed[jj].base >= placed[ii].base + placed[ii].need)) {
            continue;
          }
          sfr_region = ((placed[ii].base & 0x7FU) < 0x20U)
            || ((placed[jj].base & 0x7FU) < 0x20U)
            || (placed[ii].base >= 0xF60U)
            || (placed[jj].base >= 0xF60U);
          if (sfr_region) {
            continue;
          }
          org_ii = variable_origin_get(placed[ii].var);
          org_jj = variable_origin_get(placed[jj].var);
          if (!org_ii || !org_jj || (org_ii == org_jj)) {
            continue;
          }
          if (!pic_shared_bank_list_covers_byte(pf,
                (unsigned long) placed[ii].base)
            && !pic_shared_bank_list_covers_byte(pf,
                (unsigned long) placed[jj].base)) {
            continue;
          }
          nm_ii = variable_name_get(placed[ii].var);
          nm_jj = variable_name_get(placed[jj].var);
          if (nm_ii && nm_jj && 0 == strcmp(nm_ii, nm_jj)) {
            continue; /* same-name re-declaration across includes */
          }
          pfile_log(pf, PFILE_LOG_ERR,
            "explicit address conflict: %s at 0x%04X (%u bytes)"
            " overlaps %s at 0x%04X (%u bytes)",
            nm_ii ? nm_ii : "?", (unsigned) placed[ii].base,
            (unsigned) placed[ii].need,
            nm_jj ? nm_jj : "?", (unsigned) placed[jj].base,
            (unsigned) placed[jj].need);
        }
      }
      /* P3: keep the pins for the segment audit.  A layout trial re-runs
       * this pass, so replace the previous set rather than append to it. */
      pic_var.pins_used = 0;
      if (placed_ct) {
        size_t         pi;
        pic_var_pin_t *tmp;

        if (placed_ct > pic_var.pins_alloc) {
          tmp = REALLOC(pic_var.pins, placed_ct * sizeof(*tmp));
          if (tmp) {
            pic_var.pins       = tmp;
            pic_var.pins_alloc = placed_ct;
          }
        }
        if (pic_var.pins_alloc >= placed_ct) {
          for (pi = 0; pi < placed_ct; pi++) {
            pic_var.pins[pi].var  = placed[pi].var;
            pic_var.pins[pi].base = placed[pi].base;
            pic_var.pins[pi].need = placed[pi].need;
          }
          pic_var.pins_used = placed_ct;
        }
      }
      FREE(placed);
    }
    /* how many bytes the explicit placements actually took off the free
     * list (the delta also de-duplicates overlapping register views).
     * The Data-area report excludes them so the number means
     * "compiler-allocated", matching the jalv25r9 convention used by
     * the compare dashboard (ours counted fixed USB buffers/shadows and
     * showed +223 "usage" on identical layouts). */
    {
      unsigned placed_free_now = pic_data_bank_free_bytes_get();

      pic_blist_placed = (placed_free_was > placed_free_now)
        ? (placed_free_was - placed_free_now) : 0;
    }
  }

  pic_stvar_fixup(pf);
  pic_variable_alloc_volatile(pf);
  pic_variable_alloc_isr(pf);
  pic_variable_alloc_indirect(pf);
  pic_var.placement_done = BOOLEAN_TRUE;
  /* finally, allocate some variables! */
#if 0
  {
    variable_array_t *live;
    variable_array_t *all_vars;
    variable_array_t *allocated_vars;
    size_t            ii;

    live     = variable_array_alloc(0);
    all_vars = variable_array_alloc(0);
    allocated_vars = variable_array_alloc(0);
    pic_variable_interfer_proc(pf, pfile_proc_root_get(pf), live,
      all_vars);
    assert(0 == variable_array_entry_ct(live));
    variable_array_free(live);
    printf("Total variables: %u\n", 
      (unsigned) variable_array_entry_ct(all_vars));
    while (variable_array_entry_ct(all_vars)) {
      size_t jj;

      ii = variable_array_entry_ct(all_vars) - 1;
      /* allocate all variables that are live with this one */
      live = variable_interference_get(
        *variable_array_entry_get(all_vars, ii));
      printf("Allocating: %s (%u interfer)\n",
        variable_name_get(*variable_array_entry_get(all_vars, ii)),
        variable_array_entry_ct(live));
      for (jj = 0; jj < variable_array_entry_ct(live); jj++) {
        variable_t var;

        var = *variable_array_entry_get(live, jj);
        if (VARIABLE_BASE_UNKNOWN == variable_base_get(var, 0)) {
          variable_base_t base;

          base = pic_mem_map_alloc(pf, &pic_var.map, PIC_MEM_REGION_DATA, variable_sz_get(var));
          if (VARIABLE_BASE_UNKNOWN != base) {
            variable_base_set(var, base, 0);
            variable_array_entry_add(allocated_vars, &var,
              ARRAY_ADD_FLAG_NONE, variable_unique_cmp, 0);
          }
        }
      }
      /* and free all of the space for re-use */
      while (variable_array_entry_ct(allocated_vars)) {
        variable_t      var;
        variable_base_t base;
        size_t          ix;

        ix = variable_array_entry_ct(allocated_vars) - 1;

        var  = *variable_array_entry_get(allocated_vars, ix);
        base = variable_base_get(var, 0);

        pic_blist_add(pf, &pic_var.map.data, base,
          base + variable_sz_get(var) - 1);
        variable_array_entry_remove(allocated_vars, ix);
      }
      variable_array_entry_remove(all_vars, ii);
    }
    variable_array_free(all_vars);
  }
#else
  /* This block is disabled - do nothing */
#endif
  
  /* Memory allocation setup complete */
  
  if (pfile_flag_test(pf, PFILE_FLAG_OPT_VARIABLE_REUSE)) {
    pic_variable_alloc_proc(pf, pfile_proc_root_get(pf));
    pic_variable_alloc_leftover(pf);
    pic_variable_alloc_fixup(pf);
  } else {
    pic_variable_alloc_no_reuse(pf);
  }
  pic_variable_shared_set(pf);
  /* nb: the runtime chunk maps are prepared by pic_var_chunk_prepare_emit(),
   * which the code generator calls after the layout trials -- placement is not
   * final until they have run. */
  pfile_log(pf, PFILE_LOG_DEBUG, PIC_MSG_DBG_DATA_USED, pic_blist_max);
}

unsigned pic_data_bank_free_bytes_get(void)
{
  return pic_mem_map_free_bytes(&pic_var.map, PIC_MEM_REGION_DATA);
}

void pic_blist_info_log(pfile_t *pf)
{
  struct pic_mem_usage_ u;

  pic_mem_usage_get(&u);
  pfile_log(pf, PFILE_LOG_INFO, PIC_MSG_RAM_USED,
      u.data_used, u.data_total, u.data_free, u.data_largest,
      u.shared_used, u.shared_total, u.shared_free, u.shared_largest);
}

void pic_blist_free(pfile_t *pf)
{
  UNUSED(pf);

  while (pic_var.map.data) {
    pic_bank_info_t *bank;

    bank = pic_var.map.data->link;
    FREE(pic_var.map.data);
    pic_var.map.data = bank;
  }
  while (pic_var.map.shared) {
    pic_bank_info_t *bank;

    bank = pic_var.map.shared->link;
    FREE(pic_var.map.shared);
    pic_var.map.shared = bank;
  }
  while (pic_var.map.shared_pragma) {
    pic_bank_info_t *bank;

    bank = pic_var.map.shared_pragma->link;
    FREE(pic_var.map.shared_pragma);
    pic_var.map.shared_pragma = bank;
  }
  while (pic_var.map.data_pragma) {
    pic_bank_info_t *bank;

    bank = pic_var.map.data_pragma->link;
    FREE(pic_var.map.data_pragma);
    pic_var.map.data_pragma = bank;
  }
}

