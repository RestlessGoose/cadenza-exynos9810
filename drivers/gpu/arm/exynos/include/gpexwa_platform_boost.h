// SPDX-License-Identifier: GPL-2.0

/*
 * (C) COPYRIGHT 2021 Samsung Electronics Inc. All rights reserved.
 *
 * This program is free software and is provided to you under the terms of the
 * GNU General Public License version 2 as published by the Free Software
 * Foundation, and any use by you of this program is subject to the terms
 * of such GNU licence.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, you can access it online at
 * http://www.gnu.org/licenses/gpl-2.0.html.
 */

#ifndef _GPEXWA_PLATFORM_BOOST_H_
#define _GPEXWA_PLATFORM_BOOST_H_

#if IS_ENABLED(CONFIG_MALI_EXYNOS_PLATFORM_BOOST)
#include <linux/types.h>

void gpexwa_platform_boost_set(void);
void gpexwa_platform_boost_unset(void);
bool gpexwa_platform_boost_skip_ifpo_power_down(void);
int gpexwa_platform_boost_init(void);
void gpexwa_platform_boost_term(void);
#else
#define gpexwa_platform_boost_set(...) (void)0
#define gpexwa_platform_boost_unset(...) (void)0
#define gpexwa_platform_boost_skip_ifpo_power_down(...) 0
#define gpexwa_platform_boost_init(...)
#define gpexwa_platform_boost_term(...) (void)0
#endif

#endif /* _GPEXWA_PLATFORM_BOOST_H_ */
