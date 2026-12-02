/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PSI_H
#define _LINUX_PSI_H

struct cgroup;
struct css_set;
struct file;
struct kernfs_open_file;
struct poll_table_struct;
struct rq;
struct seq_file;
struct task_struct;

#ifdef CONFIG_PSI
#include <linux/jump_label.h>
#include <linux/psi_types.h>

DECLARE_STATIC_KEY_FALSE(psi_disabled);

void psi_init(void);
void psi_task_change(struct rq *rq, struct task_struct *task, int clear, int set);
void psi_memstall_tick(struct rq *rq);
void psi_memstall_enter(unsigned long *flags);
void psi_memstall_leave(unsigned long *flags);

#ifdef CONFIG_CGROUPS
int psi_cgroup_alloc(struct cgroup *cgrp, struct cgroup *parent);
void psi_cgroup_free(struct cgroup *cgrp);
void psi_cgroup_move_task(struct task_struct *task, struct css_set *to);
struct psi_group *psi_cgroup(struct cgroup *cgrp);
#endif

int psi_show(struct seq_file *seq, struct psi_group *group, enum psi_res res);
struct psi_trigger *psi_trigger_create(struct psi_group *group, char *buf,
				       size_t count, enum psi_res res,
				       struct kernfs_open_file *of);
void psi_trigger_destroy(struct psi_trigger *t);
unsigned int psi_trigger_poll(struct psi_trigger *t, struct file *file,
			      struct poll_table_struct *wait);
#else
static inline void psi_init(void) {}
static inline void psi_memstall_enter(unsigned long *flags) {}
static inline void psi_memstall_leave(unsigned long *flags) {}
static inline int psi_cgroup_alloc(struct cgroup *cgrp, struct cgroup *parent)
{
	return 0;
}
static inline void psi_cgroup_free(struct cgroup *cgrp) {}
#endif

#endif /* _LINUX_PSI_H */
