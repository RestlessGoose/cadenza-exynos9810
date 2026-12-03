// SPDX-License-Identifier: BSD-2-Clause OR GPL-2.0-only
#ifndef STATIC
#include <linux/module.h>
#else
/* unlz4 only uses the bounded, independent block decoder. */
#define LZ4_PREBOOT
#endif
#include "lz4_kernel.h"

#define LZ4_DECOMPRESS_ONLY
#include "upstream/lz4.c"

#ifndef STATIC
EXPORT_SYMBOL(LZ4_decompress_safe);
EXPORT_SYMBOL(LZ4_decompress_safe_partial);
EXPORT_SYMBOL(LZ4_decompress_fast);
EXPORT_SYMBOL(LZ4_setStreamDecode);
EXPORT_SYMBOL(LZ4_decompress_safe_continue);
EXPORT_SYMBOL(LZ4_decompress_fast_continue);
EXPORT_SYMBOL(LZ4_decompress_safe_usingDict);
EXPORT_SYMBOL(LZ4_decompress_fast_usingDict);

MODULE_LICENSE("Dual BSD/GPL");
MODULE_DESCRIPTION("LZ4 decompressor");
#endif
