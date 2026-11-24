/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _CRYPTO_FIPS_MARKER_H
#define _CRYPTO_FIPS_MARKER_H

/* The post-link FIPS scripts find these uncalled boundary markers by name. */
#ifdef __clang__
#define FIPS_INIT_MARKER __attribute__((section(".init.text"), used, optnone))
#else
#define FIPS_INIT_MARKER __attribute__((section(".init.text"), used, optimize("-O0")))
#endif

#endif /* _CRYPTO_FIPS_MARKER_H */
