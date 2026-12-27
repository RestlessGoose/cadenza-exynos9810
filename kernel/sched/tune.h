
#ifndef _KERNEL_SCHED_TUNE_H
#define _KERNEL_SCHED_TUNE_H

struct schedtune_wake_hints {
	int boost;
	int prefer_perf;
	bool prefer_idle;
};

#ifdef CONFIG_SCHED_TUNE

#include <linux/reciprocal_div.h>

/*
 * System energy normalization constants
 */
struct target_nrg {
	unsigned long min_power;
	unsigned long max_power;
	struct reciprocal_value rdiv;
};

#ifdef CONFIG_CGROUP_SCHEDTUNE

int schedtune_cpu_boost(int cpu);
int schedtune_task_boost(struct task_struct *tsk);

void schedtune_group_util_update(void);
int schedtune_need_group_balance(struct task_struct *p);

int schedtune_perf_threshold(void);

int schedtune_prefer_idle(struct task_struct *tsk);
#ifdef CONFIG_SCHED_EMS
bool schedtune_process_band(struct task_struct *p);
bool schedtune_ontime_enabled(struct task_struct *p);
#endif
int schedtune_prefer_perf(struct task_struct *tsk);
int schedtune_prefer_perf_sources(struct task_struct *p, unsigned int *sources);
void schedtune_task_wake_hints(struct task_struct *p,
			       struct schedtune_wake_hints *hints,
			       unsigned int *perf_sources);

void schedtune_exit_task(struct task_struct *tsk);

void schedtune_enqueue_task(struct task_struct *p, int cpu);
void schedtune_dequeue_task(struct task_struct *p, int cpu);

#else /* CONFIG_CGROUP_SCHEDTUNE */

#define schedtune_cpu_boost(cpu)  get_sysctl_sched_cfs_boost()
#define schedtune_task_boost(tsk) get_sysctl_sched_cfs_boost()

#define schedtune_group_util_update() do { } while (0)
#define schedtune_need_group_balance(task) 0

#define schedtune_exit_task(task) do { } while (0)

#define schedtune_enqueue_task(task, cpu) do { } while (0)
#define schedtune_dequeue_task(task, cpu) do { } while (0)

#endif /* CONFIG_CGROUP_SCHEDTUNE */

int schedtune_normalize_energy(int energy);
int schedtune_accept_deltas(int nrg_delta, int cap_delta,
			    struct task_struct *task);

#else /* CONFIG_SCHED_TUNE */

#define schedtune_cpu_boost(cpu)  0
#define schedtune_task_boost(tsk) 0

#define schedtune_group_util_update() do { } while (0)
#define schedtune_need_group_balance(task) 0

#define schedtune_exit_task(task) do { } while (0)

#define schedtune_enqueue_task(task, cpu) do { } while (0)
#define schedtune_dequeue_task(task, cpu) do { } while (0)

#define schedtune_accept_deltas(nrg_delta, cap_delta, task) nrg_delta

#endif /* CONFIG_SCHED_TUNE */

#ifndef CONFIG_CGROUP_SCHEDTUNE
static inline bool schedtune_ontime_enabled(struct task_struct *p) { return true; }
static inline int schedtune_prefer_perf(struct task_struct *p) { return 0; }
static inline void schedtune_task_wake_hints(struct task_struct *p,
					     struct schedtune_wake_hints *hints,
					     unsigned int *perf_sources)
{
	hints->boost = schedtune_task_boost(p);
	hints->prefer_perf = 0;
	hints->prefer_idle = false;
	if (perf_sources)
		*perf_sources = 0;
}
#endif

#endif /* _KERNEL_SCHED_TUNE_H */
