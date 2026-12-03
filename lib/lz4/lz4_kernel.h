/* SPDX-License-Identifier: BSD-2-Clause OR GPL-2.0-only */
#ifndef LZ4_KERNEL_H
#define LZ4_KERNEL_H

/* Keep constant-size accesses inline in both the kernel and preboot build. */
#define LZ4_FREESTANDING 1
#define LZ4_memcpy __builtin_memcpy
#define LZ4_memmove __builtin_memmove
#define LZ4_memset __builtin_memset

/* The two translation units share helpers, some specific to one direction. */
#define LZ4_FORCE_INLINE static inline __attribute__((__always_inline__, __unused__))
#define LZ4_LOCAL static __attribute__((__unused__))

#endif
