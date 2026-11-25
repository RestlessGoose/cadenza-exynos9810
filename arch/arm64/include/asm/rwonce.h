/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2020 Google LLC.
 */
#ifndef __ASM_RWONCE_H
#define __ASM_RWONCE_H

/* LDAR requires natural alignment. Keep the existing access for packed data. */
#define __arm64_read_once_load(insn, reg, type, addr, result)		\
	asm volatile(insn " " reg ", %1"				\
		     : "=r" (*(type *)(result))				\
		     : "Q" (*(const volatile type *)(addr)) : "memory")

static __always_inline int __arm64_read_once_acquire(const volatile void *p,
						     void *res, unsigned int size)
{
	switch (size) {
	case 1:
		__arm64_read_once_load("ldarb", "%w0", __u8, p, res);
		return 1;
	case 2:
		if ((unsigned long)p & 1)
			return 0;
		__arm64_read_once_load("ldarh", "%w0", __u16, p, res);
		return 1;
	case 4:
		if ((unsigned long)p & 3)
			return 0;
		__arm64_read_once_load("ldar", "%w0", __u32, p, res);
		return 1;
	case 8:
		if ((unsigned long)p & 7)
			return 0;
		__arm64_read_once_load("ldar", "%0", __u64, p, res);
		return 1;
	default:
		return 0;
	}
}

/*
 * LTO can turn an address dependency into a control dependency. Give the
 * read acquire semantics using instructions available before alternatives
 * are applied. Keep the volatile qualification on the fallback pointee.
 */
#define __arm64_read_once(x, check)					\
({									\
	typeof(&(x)) __p = &(x);					\
	union { typeof(x) __val; char __c[1]; } __u;			\
	if (check)							\
		kasan_check_read((const void *)__p, sizeof(x));		\
	__arm64_read_once_acquire(__p, __u.__c, sizeof(x)) ? __u.__val : ({ \
		typeof(x) __fallback = (check) ?			\
			*(volatile typeof(x) *)__p : __READ_ONCE(*__p, 0); \
		asm volatile("dmb ishld" ::: "memory");			\
		__fallback;						\
	});								\
})

#endif /* __ASM_RWONCE_H */
