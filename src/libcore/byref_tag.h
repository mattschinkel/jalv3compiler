/************************************************************
 **
 ** byref_tag.h : byref hidden tag encoding
 **
 ** Copyright (c) 2026, Matthew Schinkel
 ** All rights reserved
 **
 ************************************************************/
#ifndef byref_tag_h__
#define byref_tag_h__

/* One hidden tag byte per byref formal.
 *   bits 0..2  size/type code
 *   bit  3     string
 *   bit  4     array
 *   bit  5     reserved
 *   bit  6     signed
 *   bit  7     reserved
 *
 * The tag describes the VIEW the formal holds.  An array carries its
 * ELEMENT code + ARRAY; a pointer carries its POINTEE code with no
 * separate pointer bit, because the formal aliases the pointee (a
 * pointer-to-byte is a byte view, a pointer-to-string a string).  The
 * unsigned scalar predicates ignore SIGNED, so `_is_byte(a)` stays true
 * for an sbyte; `_is_sbyte(a)` is the signed test. */
#define BYREF_TAG_CODE_MASK     0x07U
#define BYREF_TAG_BYTE          0x00U
#define BYREF_TAG_WORD          0x01U
#define BYREF_TAG_DWORD         0x02U
#define BYREF_TAG_QWORD         0x03U
#define BYREF_TAG_OWORD         0x04U
#define BYREF_TAG_FLOAT         0x05U

#define BYREF_TAG_STRING        0x08U
#define BYREF_TAG_ARRAY         0x10U
#define BYREF_TAG_SIGNED        0x40U

/* scalar (not string/array), signed ignored */
#define BYREF_TAG_SCALAR_MASK   (BYREF_TAG_CODE_MASK \
                                 | BYREF_TAG_STRING \
                                 | BYREF_TAG_ARRAY)
/* signed scalar / signed array */
#define BYREF_TAG_SIGNED_MASK   (BYREF_TAG_SCALAR_MASK | BYREF_TAG_SIGNED)
/* string, or not an array */
#define BYREF_TAG_STRING_MASK   (BYREF_TAG_STRING | BYREF_TAG_ARRAY)

#endif /* byref_tag_h__ */
