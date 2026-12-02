/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PSI_H
#define _LINUX_PSI_H

struct rq;
struct task_struct;

#ifdef CONFIG_PSI
#include <linux/jump_label.h>

DECLARE_STATIC_KEY_FALSE(psi_disabled);

void psi_init(void);
void psi_task_change(struct rq *rq, struct task_struct *task, int clear, int set);
void psi_memstall_tick(struct rq *rq);
void psi_memstall_enter(unsigned long *flags);
void psi_memstall_leave(unsigned long *flags);
#else
static inline void psi_init(void) {}
static inline void psi_memstall_enter(unsigned long *flags) {}
static inline void psi_memstall_leave(unsigned long *flags) {}
#endif

#endif /* _LINUX_PSI_H */
