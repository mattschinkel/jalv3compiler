/************************************************************
 **
 ** pf_procd.h : pfile procedure declarations
 **
 ** Copyright (c) 2004-2005, Kyle A. York
 ** All rights reserved
 **
 ** Original Author: Kyle A. York
 ** Author: Matthew Schinkel, 2026
 ** Changes: minor fork edits
 **
 ************************************************************/
#ifndef pf_procd_h__
#define pf_procd_h__

#include "pf_proc.h"
#include "pf_proca.h"
#include "cmdarray.h"
/* a lazily created string-flavored clone of a procedure: the mask names the
 * open-array formals that are re-flavoured as dynamic-string handles or, for
 * a fixed clone, as direct fixed-width strings (bit n is member n of the
 * procedure definition), so one procedure can have one variant per flavour
 * signature it is actually called with */
typedef struct pfile_proc_strclone_ pfile_proc_strclone_t;
struct pfile_proc_strclone_ {
  pfile_proc_strclone_t *link;
  struct pfile_proc_    *proc;
  size_t                 mask;
  boolean_t              fixed; /* masked open-array formals are fixed-width
                                   strings (12-bit) rather than dynamic
                                   handles */
  variable_const_t      *caps;  /* fixed clone: capacity per definition member */
};

/* note: a procedure is simply something callable with
         an entry & exit point. it also contains its own
         local types and variables.
         when searching for definitions, a proc can see
         only itself and its parents.
         eventually pfile_proc_ should probably hold its
         own command list to facilitate inlining */
struct pfile_proc_ {
  struct pfile_proc_ *parent;
  struct pfile_proc_ *sibbling;
  struct pfile_proc_ *child;

  flag_t              flags;
  ctr_t               entered;
  label_t             label;        /* 0 for root proc */
  label_t             skip_label;
  label_t             exit_label;

  variable_t          temp;         /* procedure-wide temporary    */
  variable_t          btemp;        /* procedure-wide boolean temp */

  pfile_block_t      *block_root;   /* root block      */
  pfile_block_t      *block_active; /* active block    */
  unsigned            block_ct;     /* # of blocks     */

  variable_def_t      def;

  size_t              param_ct;
  value_t            *params;

  pfile_proc_array_t *calls;
  cmd_array_t        *successors;

  size_t              frame_sz; /* # of bytes needed for the frame */
  variable_t          frame;    /* the frame variable */
  unsigned            depth;    /* maximum depth at which we're called;
                                   -1 = recursive */
  variable_t          ret_ptr;  /* for no stack, this holds a pointer
                                   to the return label */
  const char         *name;
  int                 irq; /* PIC32 OFFx vector; -1 = unnumbered */
  /* string-flavored clone bookkeeping (docs/fixes/
   * string_clone_design_20261105.md): whether the body may be duplicated
   * at all (include, pragma or a nested routine inside it blocks that),
   * and the lazily created string clones.  The retired source re-parse's
   * body_pos/body_pos_valid marker is gone: the body block's existence is
   * the LABEL_FLAG_DEFINED predicate the clone already tests. */
  boolean_t           clone_blocked;
  pfile_proc_strclone_t *str_clones;
};


#endif /* pf_procd_h__ */


