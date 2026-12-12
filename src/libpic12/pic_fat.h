/************************************************************
 **
 ** pic_fat.h : fat-pointer representation (F0)
 **
 ** Copyright (c) 2026, Matthew Schinkel
 ** All rights reserved
 **
 ** The tag rides in bits the pointer already has: the file address is
 ** 9/12 bits, so the unused high bits plus the existing ROM marker bit
 ** leave room for an object id without growing the pointer on PIC18 and
 ** classic 14-bit.  The 14H core uses a 3-byte pointer with the tag in
 ** byte 2.  Tag 0 is the legacy linear RAM form (the fast path,
 ** byte-identical); 1..max is an object id with an OBJECT-RELATIVE offset
 ** in the low bytes; bit 7 of the top byte stays the program-memory marker.
 **
 ** This header is self-contained (no library includes) so the encoding
 ** can be unit-tested directly.
 **
 ************************************************************/
#ifndef pic_fat_h__
#define pic_fat_h__

typedef enum pic_fat_target_ {
  PIC_FAT_TARGET_CLASSIC = 0, /* 14-bit: 2 bytes, tag = byte 1 bits 1..6 */
  PIC_FAT_TARGET_18      = 1, /* PIC18:  3 bytes, tag = byte 2 bits 0..6 */
  PIC_FAT_TARGET_FLAT    = 2, /* 32-bit: no tag bits                      */
  PIC_FAT_TARGET_14H3    = 3  /* 14H:    3 bytes, tag = byte 2 bits 0..6
                               * (127 ids); byte 1 is the offset's high half,
                               * so the tag byte carries no offset bits. */
} pic_fat_target_t;

#define PIC_FAT_ROM_BIT 0x80U

/* the most ids any target's tag can encode (PIC18: 7 bits) */
#define PIC_FAT_MAX_OBJECTS 128

/* 14H uses the 3-byte form only (14H3): the tag lives in byte 2 bits 0..6
 * (127 ids), away from every linear address bit.  The former 2-byte 14H
 * form -- tag in byte 1 bits 5..6, 3 ids -- was removed 2026-12-09; it
 * required all data below 0x2000 and capped a program at 3 fat objects. */
#define PIC_FAT_TAG_SHIFT(t) \
  (((PIC_FAT_TARGET_18) == (t)) || ((PIC_FAT_TARGET_14H3) == (t)) ? 0U \
   : ((PIC_FAT_TARGET_CLASSIC) == (t)) ? 1U : 0U)

#define PIC_FAT_TAG_BITS(t) \
  (((PIC_FAT_TARGET_18) == (t)) || ((PIC_FAT_TARGET_14H3) == (t)) ? 7U \
   : ((PIC_FAT_TARGET_CLASSIC) == (t)) ? 6U : 0U)

#define PIC_FAT_TAG_MAX(t) \
  ((0U == PIC_FAT_TAG_BITS(t)) ? 0U \
   : ((1U << PIC_FAT_TAG_BITS(t)) - 1U))

/* the byte carrying the tag/ROM bits: byte 2 on the 3-byte targets
 * (PIC18, 14H), byte 1 on classic 14-bit */
#define PIC_FAT_TOP_BYTE(t) \
  ((((PIC_FAT_TARGET_18) == (t)) || ((PIC_FAT_TARGET_14H3) == (t))) ? 2U : 1U)

#define PIC_FAT_TAG_GET(t, bytes) \
  ((unsigned) ((((unsigned) (bytes)[PIC_FAT_TOP_BYTE(t)]) \
    >> PIC_FAT_TAG_SHIFT(t)) & PIC_FAT_TAG_MAX(t)))

#define PIC_FAT_TAG_SET(t, bytes, tag) \
  do { \
    unsigned char *pic_fat_b_ = (unsigned char *) (bytes); \
    unsigned char  pic_fat_m_ = (unsigned char) \
      (PIC_FAT_TAG_MAX(t) << PIC_FAT_TAG_SHIFT(t)); \
    pic_fat_b_[PIC_FAT_TOP_BYTE(t)] = (unsigned char) \
      ((pic_fat_b_[PIC_FAT_TOP_BYTE(t)] & (unsigned char) ~pic_fat_m_) \
       | (unsigned char) (((tag) & PIC_FAT_TAG_MAX(t)) \
         << PIC_FAT_TAG_SHIFT(t))); \
  } while (0)

#define PIC_FAT_IS_ROM(t, bytes) \
  (((bytes)[PIC_FAT_TOP_BYTE(t)] & PIC_FAT_ROM_BIT) ? 1 : 0)

/* offset bits carried in the TOP byte; the low bytes carry 8 bits each. */
#define PIC_FAT_OFF_MASK_CLASSIC 0x01U  /* address bit 8 */

/* F1: value operations (pic_fat.c).  Kept free of compiler state so the
 * encoding, the offset arithmetic and the comparison rule are unit-tested
 * directly (unit-tests/test_fat_tags.c, pin fat_pointer_tags). */
unsigned      pic_fat_ptr_size(pic_fat_target_t t);
unsigned      pic_fat_off_mask(pic_fat_target_t t);
unsigned long pic_fat_offset_get(pic_fat_target_t t, const unsigned char *b);
void          pic_fat_value_decode(pic_fat_target_t t, const unsigned char *b,
                  unsigned *tag, unsigned long *offset, int *rom);
void          pic_fat_value_set(pic_fat_target_t t, unsigned char *b,
                  unsigned tag, unsigned long offset, int rom);
void          pic_fat_offset_add(pic_fat_target_t t, unsigned char *b, long k);
int           pic_fat_cmp(pic_fat_target_t t, const unsigned char *a,
                  const unsigned char *c);
int           pic_fat_same_object(pic_fat_target_t t, const unsigned char *a,
                  const unsigned char *c);

/* F2: the segment descriptor, in the [count][base lo,hi,span]... format the
 * runtime chunk walks already read, so `_seg_addr(desc, ofs)` is the same
 * loop with the map address taken from the pointer instead of a formal. */
unsigned      pic_fat_desc_size(unsigned seg_ct);
void          pic_fat_desc_build(unsigned seg_ct, const unsigned long *base,
                  const unsigned *len, unsigned char *desc);
unsigned long pic_fat_seg_addr(const unsigned char *desc, unsigned long ofs);

#endif /* pic_fat_h__ */
