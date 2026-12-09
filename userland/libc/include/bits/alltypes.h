// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef BITS_ALLTYPES_H
#define BITS_ALLTYPES_H
#ifdef __cplusplus
extern "C" {
#endif
// Guarded because this defines types unconditionally rather than
// honouring musl's per-type __NEED_* protocol, so a second include
// would redefine max_align_t's struct.

#define _Addr long
#define _Int64 long
#define _Reg long

#ifndef __BYTE_ORDER // endian.h is the proper home; whichever lands first wins
#define __BYTE_ORDER 1234
#endif
#define __LONG_MAX 0x7fffffffffffffffL

#ifndef __cplusplus
typedef int wchar_t;
#endif

#if defined(__FLT_EVAL_METHOD__) && __FLT_EVAL_METHOD__ == 2
typedef long double float_t;
typedef long double double_t;
#else
typedef float float_t;
typedef double double_t;
#endif

// max_align_t deliberately absent: the compiler's own <stddef.h>
// defines it, and two definitions of the same name conflict.

#ifdef __cplusplus
}
#endif
#endif // BITS_ALLTYPES_H
