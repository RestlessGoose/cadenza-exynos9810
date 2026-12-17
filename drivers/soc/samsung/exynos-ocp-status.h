/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2017 Samsung Electronics Co., Ltd. */
#ifndef __EXYNOS_OCP_STATUS_H
#define __EXYNOS_OCP_STATUS_H

#include <linux/exynos-ss.h>

#define OCPTHROTTCTL			"S3_0_C15_C12_7"	/* 0x3F0C7000 */
#define OCPTHROTTERRA_MASK		(0x1)
#define OCPTHROTTERRA_SHIFT		(27)
#define SYS_READ(reg, val)	asm volatile("mrs %0, " reg : "=r" (val) :: "memory")
#define SYS_WRITE(reg, val)	asm volatile("msr " reg ", %0" :: "r" (val) : "memory")

static int check_ocp_interrupt(void)
{
	u64 val;

	exynos_ss_ocp_mark(ESS_OCP_ACK, ESS_OCP_STATUS_READ);
	SYS_READ(OCPTHROTTCTL, val);
	val = (val >> OCPTHROTTERRA_SHIFT) & OCPTHROTTERRA_MASK;

	return val;
}

static void clear_ocp_interrupt(void)
{
	u64 val;

	exynos_ss_ocp_mark(ESS_OCP_ACK, ESS_OCP_CLEAR_READ);
	SYS_READ(OCPTHROTTCTL, val);
	val &= ~((u64)OCPTHROTTERRA_MASK << OCPTHROTTERRA_SHIFT);
	exynos_ss_ocp_mark(ESS_OCP_ACK, ESS_OCP_CLEAR_WRITE);
	SYS_WRITE(OCPTHROTTCTL, val);
}

#endif
