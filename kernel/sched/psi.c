// SPDX-License-Identifier: GPL-2.0
/*
 * Pressure stall information for CPU, memory and IO
 *
 * Copyright (c) 2018 Facebook, Inc.
 * Author: Johannes Weiner <hannes@cmpxchg.org>
 *
 * Polling support by Suren Baghdasaryan <surenb@google.com>
 * Copyright (c) 2018 Google, Inc.
 *
 * When CPU, memory and IO are contended, tasks experience delays that
 * reduce throughput and introduce latencies into the workload. Memory
 * and IO contention, in addition, can cause a full loss of forward
 * progress in which the CPU goes idle.
 *
 * This code aggregates individual task delays into resource pressure
 * metrics that indicate problems with both workload health and
 * resource utilization.
 *
 *			Model
 *
 * The time in which a task can execute on a CPU is our baseline for
 * productivity. Pressure expresses the amount of time in which this
 * potential cannot be realized due to resource contention.
 *
 * This concept of productivity has two components: the workload and
 * the CPU. To measure the impact of pressure on both, we define two
 * contention states for a resource: SOME and FULL.
 *
 * In the SOME state of a given resource, one or more tasks are
 * delayed on that resource. This affects the workload's ability to
 * perform work, but the CPU may still be executing other tasks.
 *
 * In the FULL state of a given resource, all non-idle tasks are
 * delayed on that resource such that nobody is advancing and the CPU
 * goes idle. This leaves both workload and CPU unproductive.
 *
 * CPU FULL is defined for cgroups: runnable work exists, but none of
 * the group's tasks can run on that CPU.
 *
 *	SOME = nr_delayed_tasks != 0
 *	FULL = nr_delayed_tasks != 0 && nr_running_tasks == 0
 *
 * The percentage of wallclock time spent in those compound stall
 * states gives pressure numbers between 0 and 100 for each resource,
 * where the SOME percentage indicates workload slowdowns and the FULL
 * percentage indicates reduced CPU utilization:
 *
 *	%SOME = time(SOME) / period
 *	%FULL = time(FULL) / period
 *
 *			Multiple CPUs
 *
 * The more tasks and available CPUs there are, the more work can be
 * performed concurrently. This means that the potential that can go
 * unrealized due to resource contention *also* scales with non-idle
 * tasks and CPUs.
 *
 * Consider a scenario where 257 number crunching tasks are trying to
 * run concurrently on 256 CPUs. If we simply aggregated the task
 * states, we would have to conclude a CPU SOME pressure number of
 * 100%, since *somebody* is waiting on a runqueue at all
 * times. However, that is clearly not the amount of contention the
 * workload is experiencing: only one out of 256 possible exceution
 * threads will be contended at any given time, or about 0.4%.
 *
 * Conversely, consider a scenario of 4 tasks and 4 CPUs where at any
 * given time *one* of the tasks is delayed due to a lack of memory.
 * Again, looking purely at the task state would yield a memory FULL
 * pressure number of 0%, since *somebody* is always making forward
 * progress. But again this wouldn't capture the amount of execution
 * potential lost, which is 1 out of 4 CPUs, or 25%.
 *
 * To calculate wasted potential (pressure) with multiple processors,
 * we have to base our calculation on the number of non-idle tasks in
 * conjunction with the number of available CPUs, which is the number
 * of potential execution threads. SOME becomes then the proportion of
 * delayed tasks to possibe threads, and FULL is the share of possible
 * threads that are unproductive due to delays:
 *
 *	threads = min(nr_nonidle_tasks, nr_cpus)
 *	   SOME = min(nr_delayed_tasks / threads, 1)
 *	   FULL = (threads - min(nr_running_tasks, threads)) / threads
 *
 * For the 257 number crunchers on 256 CPUs, this yields:
 *
 *	threads = min(257, 256)
 *	   SOME = min(1 / 256, 1)             = 0.4%
 *	   FULL = (256 - min(257, 256)) / 256 = 0%
 *
 * For the 1 out of 4 memory-delayed tasks, this yields:
 *
 *	threads = min(4, 4)
 *	   SOME = min(1 / 4, 1)               = 25%
 *	   FULL = (4 - min(3, 4)) / 4         = 25%
 *
 * [ Substitute nr_cpus with 1, and you can see that it's a natural
 *   extension of the single-CPU model. ]
 *
 *			Implementation
 *
 * To assess the precise time spent in each such state, we would have
 * to freeze the system on task changes and start/stop the state
 * clocks accordingly. Obviously that doesn't scale in practice.
 *
 * Because the scheduler aims to distribute the compute load evenly
 * among the available CPUs, we can track task state locally to each
 * CPU and, at much lower frequency, extrapolate the global state for
 * the cumulative stall times and the running averages.
 *
 * For each runqueue, we track:
 *
 *	   tSOME[cpu] = time(nr_delayed_tasks[cpu] != 0)
 *	   tFULL[cpu] = time(nr_delayed_tasks[cpu] && !nr_running_tasks[cpu])
 *	tNONIDLE[cpu] = time(nr_nonidle_tasks[cpu] != 0)
 *
 * and then periodically aggregate:
 *
 *	tNONIDLE = sum(tNONIDLE[i])
 *
 *	   tSOME = sum(tSOME[i] * tNONIDLE[i]) / tNONIDLE
 *	   tFULL = sum(tFULL[i] * tNONIDLE[i]) / tNONIDLE
 *
 *	   %SOME = tSOME / period
 *	   %FULL = tFULL / period
 *
 * This gives us an approximation of pressure that is practical
 * cost-wise, yet way more sensitive and accurate than periodic
 * sampling of the aggregate task states would be.
 */

#include "../workqueue_internal.h"
#include <linux/capability.h>
#include <linux/cgroup.h>
#include <linux/kernfs.h>
#include <linux/kthread.h>
#include <linux/poll.h>
#include <linux/seq_file.h>
#include <linux/proc_fs.h>
#include <linux/seqlock.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/psi.h>
#include <linux/psi_types.h>
#include "sched.h"

static int psi_bug __read_mostly;

DEFINE_STATIC_KEY_FALSE(psi_disabled);

static bool psi_enable = !IS_ENABLED(CONFIG_PSI_DEFAULT_DISABLED);
static int __init setup_psi(char *str)
{
	return kstrtobool(str, &psi_enable) == 0;
}
__setup("psi=", setup_psi);

/* Running averages - we need to be higher-res than loadavg */
#define PSI_FREQ	(2*HZ+1)	/* 2 sec intervals */
#define EXP_10s		1677		/* 1/exp(2s/10s) as fixed-point */
#define EXP_60s		1981		/* 1/exp(2s/60s) */
#define EXP_300s	2034		/* 1/exp(2s/300s) */

#define WINDOW_MIN_US	500000
#define WINDOW_MAX_US	10000000
#define UPDATES_PER_WINDOW	10
#define PSI_TRIGGER_BUFSIZE	32

/* Sampling frequency in nanoseconds */
static u64 psi_period __read_mostly;

/* System-level pressure and stall tracking */
static DEFINE_PER_CPU(struct psi_group_cpu, system_group_pcpu);
static struct psi_group psi_system = {
	.pcpu = &system_group_pcpu,
};

static void psi_update_work(struct work_struct *work);
static void psi_poll_timer_fn(unsigned long data);

static void group_init(struct psi_group *group)
{
	int cpu;

	for_each_possible_cpu(cpu)
		seqcount_init(&per_cpu_ptr(group->pcpu, cpu)->seq);
	group->last_update = sched_clock();
	group->next_update = group->last_update + psi_period;
	INIT_DELAYED_WORK(&group->clock_work, psi_update_work);
	mutex_init(&group->stat_lock);
	mutex_init(&group->monitor_lock);
	mutex_init(&group->trigger_lock);
	INIT_LIST_HEAD(&group->triggers);
	group->poll_min_period = U64_MAX;
	atomic_set(&group->poll_scheduled, 0);
	atomic_set(&group->poll_wakeup, 0);
	setup_timer(&group->poll_timer, psi_poll_timer_fn, (unsigned long)group);
}

void __init psi_init(void)
{
	if (!psi_enable) {
		static_branch_enable(&psi_disabled);
		return;
	}

	psi_period = jiffies_to_nsecs(PSI_FREQ);
	group_init(&psi_system);
}

static bool test_state(unsigned int *tasks, enum psi_states state)
{
	switch (state) {
	case PSI_IO_SOME:
		return tasks[NR_IOWAIT];
	case PSI_IO_FULL:
		return tasks[NR_IOWAIT] && !tasks[NR_RUNNING];
	case PSI_MEM_SOME:
		return tasks[NR_MEMSTALL];
	case PSI_MEM_FULL:
		return tasks[NR_MEMSTALL] && !tasks[NR_RUNNING];
	case PSI_CPU_SOME:
		return tasks[NR_RUNNING] > tasks[NR_ONCPU];
	case PSI_CPU_FULL:
		return tasks[NR_RUNNING] && !tasks[NR_ONCPU];
	case PSI_NONIDLE:
		return tasks[NR_IOWAIT] || tasks[NR_MEMSTALL] ||
			tasks[NR_RUNNING];
	default:
		return false;
	}
}

static void get_recent_times(struct psi_group *group, int cpu,
			     enum psi_aggregator aggregator, u32 *times,
			     bool *active)
{
	struct psi_group_cpu *groupc = per_cpu_ptr(group->pcpu, cpu);
	unsigned int tasks[NR_PSI_TASK_COUNTS];
	u64 now, state_start;
	unsigned int seq;
	int s;

	/* Snapshot a coherent view of the CPU state */
	do {
		seq = read_seqcount_begin(&groupc->seq);
		now = cpu_clock(cpu);
		memcpy(times, groupc->times, sizeof(groupc->times));
		memcpy(tasks, groupc->tasks, sizeof(groupc->tasks));
		state_start = groupc->state_start;
	} while (read_seqcount_retry(&groupc->seq, seq));

	if (active) {
		/* The averaging worker itself only belongs to the system group. */
		*active |= tasks[NR_IOWAIT] || tasks[NR_MEMSTALL] ||
			   tasks[NR_RUNNING] > (group == &psi_system &&
					       cpu == smp_processor_id());
	}

	/* Calculate state time deltas against the previous snapshot */
	for (s = 0; s < NR_PSI_STATES; s++) {
		u32 delta;
		/*
		 * In addition to already concluded states, we also
		 * incorporate currently active states on the CPU,
		 * since states may last for many sampling periods.
		 *
		 * This way we keep our delta sampling buckets small
		 * (u32) and our reported pressure close to what's
		 * actually happening.
		 */
		if (test_state(tasks, s))
			times[s] += now - state_start;

		delta = times[s] - groupc->times_prev[aggregator][s];
		groupc->times_prev[aggregator][s] = times[s];

		times[s] = delta;
	}
}

static void calc_avgs(unsigned long avg[3], int missed_periods,
		      u64 time, u64 period)
{
	unsigned long pct;

	/* Fill in zeroes for periods of no activity */
	if (missed_periods) {
		avg[0] = calc_load_n(avg[0], EXP_10s, 0, missed_periods);
		avg[1] = calc_load_n(avg[1], EXP_60s, 0, missed_periods);
		avg[2] = calc_load_n(avg[2], EXP_300s, 0, missed_periods);
	}

	/* Sample the most recent active period */
	pct = div64_u64(time * 100 * FIXED_1, period);
	avg[0] = calc_load(avg[0], EXP_10s, pct);
	avg[1] = calc_load(avg[1], EXP_60s, pct);
	avg[2] = calc_load(avg[2], EXP_300s, pct);
}

/* Each consumer has its own cursor into the per-CPU time buckets. */
static bool collect_percpu_times(struct psi_group *group,
				 enum psi_aggregator aggregator, bool worker)
{
	u64 deltas[NR_PSI_STATES - 1] = { 0, };
	unsigned long nonidle_total = 0;
	bool active = false;
	int cpu, s;

	for_each_possible_cpu(cpu) {
		u32 times[NR_PSI_STATES];
		u32 nonidle;

		if (worker)
			preempt_disable();
		get_recent_times(group, cpu, aggregator, times,
				 worker ? &active : NULL);
		if (worker)
			preempt_enable();

		/* Weight by non-idle time. Poll samples can be sub-jiffy. */
		if (aggregator == PSI_POLL && times[PSI_NONIDLE])
			nonidle = max_t(u32, 1, times[PSI_NONIDLE] / NSEC_PER_USEC);
		else
			nonidle = nsecs_to_jiffies(times[PSI_NONIDLE]);
		nonidle_total += nonidle;

		for (s = 0; s < PSI_NONIDLE; s++)
			deltas[s] += (u64)times[s] * nonidle;
	}

	for (s = 0; s < PSI_NONIDLE; s++)
		group->total[aggregator][s] +=
			div64_u64(deltas[s], max(nonidle_total, 1UL));

	return active;
}

static bool update_stats(struct psi_group *group, bool worker)
{
	unsigned long missed_periods = 0;
	u64 now, expires, period;
	bool active;
	int s;

	lockdep_assert_held(&group->stat_lock);
	active = collect_percpu_times(group, PSI_AVGS, worker);

	/* avgX= */
	now = sched_clock();
	expires = group->next_update;
	if (now < expires)
		goto out;
	if (now - expires >= psi_period)
		missed_periods = div64_u64(now - expires, psi_period);

	/*
	 * The periodic clock tick can get delayed for various
	 * reasons, especially on loaded systems. To avoid clock
	 * drift, we schedule the clock in fixed psi_period intervals.
	 * But the deltas we sample out of the per-cpu buckets above
	 * are based on the actual time elapsing between clock ticks.
	 */
	group->next_update = expires + ((1 + missed_periods) * psi_period);
	period = now - (group->last_update + (missed_periods * psi_period));
	group->last_update = now;
	if (!period)
		goto out;

	for (s = 0; s < NR_PSI_STATES - 1; s++) {
		u32 sample;

		sample = group->total[PSI_AVGS][s] - group->total_prev[s];
		/*
		 * Due to the lockless sampling of the time buckets,
		 * recorded time deltas can slip into the next period,
		 * which under full pressure can result in samples in
		 * excess of the period length.
		 *
		 * We don't want to report non-sensical pressures in
		 * excess of 100%, nor do we want to drop such events
		 * on the floor. Instead we punt any overage into the
		 * future until pressure subsides. By doing this we
		 * don't underreport the occurring pressure curve, we
		 * just report it delayed by one period length.
		 *
		 * The error isn't cumulative. As soon as another
		 * delta slips from a period P to P+1, by definition
		 * it frees up its time T in P.
		 */
		if (sample > period)
			sample = period;
		group->total_prev[s] += sample;
		calc_avgs(group->avg[s], missed_periods, sample, period);
	}
out:
	return active;
}

static void psi_update_work(struct work_struct *work)
{
	struct delayed_work *dwork;
	struct psi_group *group;
	bool nonidle;

	dwork = to_delayed_work(work);
	group = container_of(dwork, struct psi_group, clock_work);

	/*
	 * If there is task activity, periodically fold the per-cpu
	 * times and feed samples into the running averages. If things
	 * are idle and there is no data to process, stop the clock.
	 * Once restarted, we'll catch up the running averages in one
	 * go - see calc_avgs() and missed_periods.
	 */

	mutex_lock(&group->stat_lock);
	nonidle = update_stats(group, true);
	if (nonidle) {
		unsigned long delay = 0;
		u64 now;

		now = sched_clock();
		if (group->next_update > now)
			delay = nsecs_to_jiffies(group->next_update - now) + 1;
		schedule_delayed_work(dwork, delay);
	}
	mutex_unlock(&group->stat_lock);
}

/* The scheduler only arms a timer. Its callback wakes the monitor. */
static void psi_schedule_poll(struct psi_group *group, unsigned long delay,
			      bool force)
{
	rcu_read_lock();
	if (rcu_dereference(group->poll_task) &&
	    (!atomic_xchg(&group->poll_scheduled, 1) || force))
		mod_timer(&group->poll_timer, jiffies + delay);
	rcu_read_unlock();
}

static void psi_poll_timer_fn(unsigned long data)
{
	struct psi_group *group = (struct psi_group *)data;
	struct task_struct *task;

	rcu_read_lock();
	task = rcu_dereference(group->poll_task);
	if (task) {
		atomic_set(&group->poll_wakeup, 1);
		wake_up_process(task);
	}
	rcu_read_unlock();
}

static void window_reset(struct psi_window *win, u64 now, u64 value,
			 u64 prev_growth)
{
	win->start_time = now;
	win->start_value = value;
	win->prev_growth = prev_growth;
}

/* Approximate a sliding window by interpolating the previous interval. */
static u64 window_update(struct psi_window *win, u64 now, u64 value)
{
	u64 elapsed = now - win->start_time;
	u64 growth = value - win->start_value;

	if (elapsed >= win->size) {
		window_reset(win, now, value, min(growth, win->size));
	} else {
		/* Use microseconds for the ratio to bound the product. */
		u32 remaining_us = div_u64(win->size - elapsed, NSEC_PER_USEC);
		u32 size_us = div_u64(win->size, NSEC_PER_USEC);

		growth += div_u64(win->prev_growth * remaining_us, size_us);
	}
	return growth;
}

static void psi_update_triggers(struct psi_group *group, u64 now)
{
	struct psi_trigger *t;

	list_for_each_entry(t, &group->triggers, node) {
		u64 value = group->total[PSI_POLL][t->state];
		u64 deadline = t->last_event + t->win.size;

		if (value != t->last_value) {
			if (now - t->last_stall >= t->win.size)
				window_reset(&t->win, now, t->last_value, 0);
			t->last_value = value;
			t->last_stall = now;
			group->polling_until = max(group->polling_until,
					now + group->poll_min_period * UPDATES_PER_WINDOW);
			if (window_update(&t->win, now, value) >= t->threshold)
				t->pending_event = true;
		}

		if (!t->pending_event)
			continue;
		if (t->last_event && now < deadline) {
			group->polling_until = max(group->polling_until, deadline);
			continue;
		}

		t->pending_event = false;
		t->last_event = now;
		if (cmpxchg(&t->event, 0, 1) == 0) {
#ifdef CONFIG_CGROUPS
			if (t->of) {
				kernfs_notify(t->of->kn);
				continue;
			}
#endif
			wake_up_interruptible_poll(&t->event_wait, POLLPRI);
		}
	}
}

static void psi_poll_work(struct psi_group *group)
{
	u64 now;

	mutex_lock(&group->trigger_lock);
	if (list_empty(&group->triggers))
		goto out;

	now = sched_clock();
	if (now >= group->polling_until) {
		atomic_set(&group->poll_scheduled, 0);
		/*
		 * Pair with the scheduler's atomic_xchg() after state
		 * publication. It will rearm if this sample misses a change.
		 */
		smp_mb();
	}

	collect_percpu_times(group, PSI_POLL, false);
	psi_update_triggers(group, now);
	if (now < group->polling_until)
		psi_schedule_poll(group,
			nsecs_to_jiffies(group->poll_min_period) + 1, true);
out:
	mutex_unlock(&group->trigger_lock);
}

static int psi_poll_thread(void *data)
{
	struct psi_group *group = data;

	for (;;) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (!atomic_read(&group->poll_wakeup) && !kthread_should_stop())
			schedule();
		__set_current_state(TASK_RUNNING);

		if (kthread_should_stop())
			return 0;
		if (atomic_xchg(&group->poll_wakeup, 0))
			psi_poll_work(group);
	}
}

static bool psi_poll_stalled(unsigned int *tasks, unsigned int states)
{
	while (states) {
		unsigned int state = __ffs(states);

		if (test_state(tasks, state))
			return true;
		states &= states - 1;
	}
	return false;
}

static void record_times(struct psi_group_cpu *groupc, int cpu,
			 bool memstall_tick)
{
	u32 delta;
	u64 now;

	now = cpu_clock(cpu);
	delta = now - groupc->state_start;
	groupc->state_start = now;

	if (test_state(groupc->tasks, PSI_IO_SOME)) {
		groupc->times[PSI_IO_SOME] += delta;
		if (test_state(groupc->tasks, PSI_IO_FULL))
			groupc->times[PSI_IO_FULL] += delta;
	}

	if (test_state(groupc->tasks, PSI_MEM_SOME)) {
		groupc->times[PSI_MEM_SOME] += delta;
		if (test_state(groupc->tasks, PSI_MEM_FULL))
			groupc->times[PSI_MEM_FULL] += delta;
		else if (memstall_tick) {
			u32 sample;
			/*
			 * Since we care about lost potential, a
			 * memstall is FULL when there are no other
			 * working tasks, but also when the CPU is
			 * actively reclaiming and nothing productive
			 * could run even if it were runnable.
			 *
			 * When the timer tick sees a reclaiming CPU,
			 * regardless of runnable tasks, sample a FULL
			 * tick (or less if it hasn't been a full tick
			 * since the last state change).
			 */
			sample = min(delta, (u32)jiffies_to_nsecs(1));
			groupc->times[PSI_MEM_FULL] += sample;
		}
	}

	if (test_state(groupc->tasks, PSI_CPU_SOME))
		groupc->times[PSI_CPU_SOME] += delta;
	if (test_state(groupc->tasks, PSI_CPU_FULL))
		groupc->times[PSI_CPU_FULL] += delta;

	if (test_state(groupc->tasks, PSI_NONIDLE))
		groupc->times[PSI_NONIDLE] += delta;
}

static void psi_group_change(struct psi_group *group, int cpu,
			     unsigned int clear, unsigned int set,
			     bool wake_clock)
{
	struct psi_group_cpu *groupc;
	unsigned int t, m, poll_states;
	bool poll;

	groupc = per_cpu_ptr(group->pcpu, cpu);

	/*
	 * First we assess the aggregate resource states this CPU's
	 * tasks have been in since the last change, and account any
	 * SOME and FULL time these may have resulted in.
	 *
	 * Then we update the task counts according to the state
	 * change requested through the @clear and @set bits.
	 */
	write_seqcount_begin(&groupc->seq);

	poll_states = READ_ONCE(group->poll_states);
	poll = poll_states && psi_poll_stalled(groupc->tasks, poll_states);
	record_times(groupc, cpu, false);

	for (t = 0, m = clear; m; m &= ~(1 << t), t++) {
		if (!(m & (1 << t)))
			continue;
		if (!groupc->tasks[t]) {
			if (!psi_bug) {
				printk_deferred(KERN_ERR "psi: task underflow! cpu=%d t=%d tasks=[%u %u %u %u] clear=%x set=%x\n",
						cpu, t, groupc->tasks[0],
						groupc->tasks[1], groupc->tasks[2],
						groupc->tasks[3], clear, set);
				psi_bug = 1;
			}
			continue;
		}
		groupc->tasks[t]--;
	}

	for (t = 0; set; set &= ~(1 << t), t++)
		if (set & (1 << t))
			groupc->tasks[t]++;

	write_seqcount_end(&groupc->seq);

	if (poll || (poll_states && psi_poll_stalled(groupc->tasks, poll_states)))
		psi_schedule_poll(group, 1, false);

	/* Use a timer, since this path runs under the rq lock. */
	if (wake_clock && !delayed_work_pending(&group->clock_work))
		schedule_delayed_work(&group->clock_work, PSI_FREQ);
}

#ifdef CONFIG_CGROUPS
struct psi_group *psi_cgroup(struct cgroup *cgrp)
{
	return cgrp && cgrp->psi ? cgrp->psi : &psi_system;
}

static struct psi_group *psi_cset(struct css_set *cset)
{
	return psi_cgroup(cset ? READ_ONCE(cset->dfl_cgrp) : NULL);
}

static struct psi_group *psi_task_group(struct task_struct *task)
{
	return psi_cset(task_css_set(task));
}

static struct psi_group *psi_parent(struct psi_group *group)
{
	return group->parent;
}
#else
static struct psi_group *psi_task_group(struct task_struct *task)
{
	return &psi_system;
}

static struct psi_group *psi_parent(struct psi_group *group)
{
	return NULL;
}
#endif

void psi_task_change(struct rq *rq, struct task_struct *task, int clear, int set)
{
	struct psi_group *group;
	bool wake_clock = true;

	lockdep_assert_held(&rq->lock);
	if (!task->pid || !(clear | set))
		return;

	if (((task->psi_flags & set) ||
	     (task->psi_flags & clear) != clear) &&
	    !psi_bug) {
		printk_deferred(KERN_ERR "psi: inconsistent task state! task=%d:%s cpu=%d psi_flags=%x clear=%x set=%x\n",
				task->pid, task->comm, cpu_of(rq), task->psi_flags,
				clear, set);
		psi_bug = 1;
	}

	task->psi_flags &= ~clear;
	task->psi_flags |= set;

	/* The averaging worker going to sleep must not restart itself. */
	if (unlikely((clear & TSK_RUNNING) && task == current &&
		     (task->flags & PF_WQ_WORKER) &&
		     wq_worker_last_func(task) == psi_update_work))
		wake_clock = false;

	rcu_read_lock();
	for (group = psi_task_group(task); group; group = psi_parent(group))
		psi_group_change(group, cpu_of(rq), clear, set, wake_clock);
	rcu_read_unlock();
}

void psi_memstall_tick(struct rq *rq)
{
	int cpu = cpu_of(rq);
	struct psi_group *group;

	lockdep_assert_held(&rq->lock);
	rcu_read_lock();
	for (group = psi_task_group(rq->curr); group; group = psi_parent(group)) {
		struct psi_group_cpu *groupc = per_cpu_ptr(group->pcpu, cpu);

		write_seqcount_begin(&groupc->seq);
		record_times(groupc, cpu, true);
		write_seqcount_end(&groupc->seq);

		if (READ_ONCE(group->poll_states) & BIT(PSI_MEM_FULL))
			psi_schedule_poll(group, 1, false);
	}
	rcu_read_unlock();
}

#ifdef CONFIG_CGROUPS
int psi_cgroup_alloc(struct cgroup *cgrp, struct cgroup *parent)
{
	struct psi_group *group;

	if (static_branch_likely(&psi_disabled))
		return 0;

	group = kzalloc(sizeof(*group), GFP_KERNEL);
	if (!group)
		return -ENOMEM;

	group->pcpu = alloc_percpu(struct psi_group_cpu);
	if (!group->pcpu) {
		kfree(group);
		return -ENOMEM;
	}
	group->parent = psi_cgroup(parent);
	group->depth = cgrp->level;
	group_init(group);
	cgrp->psi = group;
	return 0;
}

void psi_cgroup_free(struct cgroup *cgrp)
{
	struct psi_group *group = cgrp->psi;

	if (!group)
		return;

	/* Kernfs drain already destroyed the triggers and stopped the monitor. */
	WARN_ON_ONCE(!list_empty(&group->triggers));
	cancel_delayed_work_sync(&group->clock_work);
	free_percpu(group->pcpu);
	kfree(group);
}

void psi_cgroup_move_task(struct task_struct *task, struct css_set *to)
{
	struct psi_group *src, *dst;
	struct rq_flags rf;
	struct rq *rq;
	unsigned int flags;

	if (static_branch_likely(&psi_disabled))
		goto assign;

	/* The cgroup core serializes css_set changes with css_set_lock. */
	src = psi_cset(task_css_set(task));
	dst = psi_cset(to);
	if (src == dst)
		goto assign;

	rq = task_rq_lock(task, &rf);
	/* RUNNING and ONCPU need not agree with the scheduler during a switch. */
	flags = task->psi_flags;
	if (flags) {
		/* Leave shared ancestors untouched. */
		while (src != dst) {
			if (src->depth >= dst->depth) {
				psi_group_change(src, cpu_of(rq), flags, 0, true);
				src = src->parent;
			} else {
				psi_group_change(dst, cpu_of(rq), 0, flags, true);
				dst = dst->parent;
			}
		}
	}
	rcu_assign_pointer(task->cgroups, to);
	task_rq_unlock(rq, task, &rf);
	return;

assign:
	rcu_assign_pointer(task->cgroups, to);
}
#endif

/**
 * psi_memstall_enter - mark the beginning of a memory stall section
 * @flags: flags to handle nested sections
 *
 * Marks the calling task as being stalled due to a lack of memory,
 * such as waiting for a refault or performing reclaim.
 */
void psi_memstall_enter(unsigned long *flags)
{
	unsigned long irqflags;
	struct rq *rq;

	if (static_branch_likely(&psi_disabled))
		return;

	*flags = current->in_memstall;
	if (*flags || !current->pid)
		return;

	local_irq_save(irqflags);
	rq = this_rq();
	raw_spin_lock(&rq->lock);
	current->in_memstall = true;
	psi_task_change(rq, current, 0, TSK_MEMSTALL);
	raw_spin_unlock(&rq->lock);
	local_irq_restore(irqflags);
}

/**
 * psi_memstall_leave - mark the end of a memory stall section
 * @flags: flags to handle nested sections
 */
void psi_memstall_leave(unsigned long *flags)
{
	unsigned long irqflags;
	struct rq *rq;

	if (static_branch_likely(&psi_disabled) || *flags || !current->pid)
		return;

	local_irq_save(irqflags);
	rq = this_rq();
	raw_spin_lock(&rq->lock);
	current->in_memstall = false;
	psi_task_change(rq, current, TSK_MEMSTALL, 0);
	raw_spin_unlock(&rq->lock);
	local_irq_restore(irqflags);
}

int psi_show(struct seq_file *m, struct psi_group *group, enum psi_res res)
{
	bool cpu_system = res == PSI_CPU && group == &psi_system;
	int full;

	if (static_branch_likely(&psi_disabled))
		return -EOPNOTSUPP;

	mutex_lock(&group->stat_lock);
	update_stats(group, false);

	for (full = 0; full < 2 - cpu_system; full++) {
		unsigned long avg[3];
		u64 total;
		int w;

		for (w = 0; w < 3; w++)
			avg[w] = group->avg[res * 2 + full][w];
		total = div_u64(group->total[PSI_AVGS][res * 2 + full], NSEC_PER_USEC);

		seq_printf(m, "%s avg10=%lu.%02lu avg60=%lu.%02lu avg300=%lu.%02lu total=%llu\n",
			   full ? "full" : "some",
			   LOAD_INT(avg[0]), LOAD_FRAC(avg[0]),
			   LOAD_INT(avg[1]), LOAD_FRAC(avg[1]),
			   LOAD_INT(avg[2]), LOAD_FRAC(avg[2]),
			   total);
	}

	mutex_unlock(&group->stat_lock);
	return 0;
}

static int psi_io_show(struct seq_file *m, void *v)
{
	return psi_show(m, &psi_system, PSI_IO);
}

static int psi_memory_show(struct seq_file *m, void *v)
{
	return psi_show(m, &psi_system, PSI_MEM);
}

static int psi_cpu_show(struct seq_file *m, void *v)
{
	return psi_show(m, &psi_system, PSI_CPU);
}

static int psi_open(struct file *file, int (*show)(struct seq_file *, void *))
{
	if ((file->f_mode & FMODE_WRITE) && !capable(CAP_SYS_RESOURCE))
		return -EPERM;

	return single_open(file, show, NULL);
}

static int psi_io_open(struct inode *inode, struct file *file)
{
	return psi_open(file, psi_io_show);
}

static int psi_memory_open(struct inode *inode, struct file *file)
{
	return psi_open(file, psi_memory_show);
}

static int psi_cpu_open(struct inode *inode, struct file *file)
{
	return psi_open(file, psi_cpu_show);
}

struct psi_trigger *psi_trigger_create(struct psi_group *group, char *buf,
				       size_t count, enum psi_res res,
				       struct kernfs_open_file *of)
{
	struct sched_param param = { .sched_priority = 1 };
	struct task_struct *task;
	struct psi_trigger *t;
	char *kind, *threshold;
	u32 threshold_us, window_us;
	int state = res * 2;

	if (static_branch_likely(&psi_disabled))
		return ERR_PTR(-EOPNOTSUPP);
	if (!count || count >= PSI_TRIGGER_BUFSIZE ||
	    strnlen(buf, count) < count - 1)
		return ERR_PTR(-EINVAL);

	buf = strim(buf);
	kind = strsep(&buf, " \t");
	if (!buf)
		return ERR_PTR(-EINVAL);
	if (!strcmp(kind, "full") && (res != PSI_CPU || group != &psi_system))
		state++;
	else if (strcmp(kind, "some"))
		return ERR_PTR(-EINVAL);

	buf = skip_spaces(buf);
	threshold = strsep(&buf, " \t");
	if (!buf || kstrtou32(threshold, 10, &threshold_us) ||
	    kstrtou32(skip_spaces(buf), 10, &window_us) ||
	    window_us < WINDOW_MIN_US || window_us > WINDOW_MAX_US ||
	    !threshold_us || threshold_us > window_us)
		return ERR_PTR(-EINVAL);

	t = kzalloc(sizeof(*t), GFP_KERNEL);
	if (!t)
		return ERR_PTR(-ENOMEM);
	t->group = group;
	t->of = of;
	t->state = state;
	t->threshold = (u64)threshold_us * NSEC_PER_USEC;
	t->win.size = (u64)window_us * NSEC_PER_USEC;
	if (!of)
		init_waitqueue_head(&t->event_wait);

	mutex_lock(&group->monitor_lock);
	mutex_lock(&group->trigger_lock);
	if (!rcu_access_pointer(group->poll_task)) {
		task = kthread_create(psi_poll_thread, group, "psimon");
		if (IS_ERR(task))
			goto err_unlock;

		sched_setscheduler_nocheck(task, SCHED_FIFO, &param);
		rcu_assign_pointer(group->poll_task, task);
	}

	/* Sample before publishing so a new trigger cannot inherit old stalls. */
	collect_percpu_times(group, PSI_POLL, false);
	t->last_stall = sched_clock();
	t->last_value = group->total[PSI_POLL][state];
	window_reset(&t->win, t->last_stall, t->last_value, 0);
	list_add(&t->node, &group->triggers);
	group->poll_min_period = min(group->poll_min_period,
				     div_u64(t->win.size, UPDATES_PER_WINDOW));
	WRITE_ONCE(group->poll_states, group->poll_states | BIT(state));
	psi_schedule_poll(group, 1, true);
	mutex_unlock(&group->trigger_lock);
	mutex_unlock(&group->monitor_lock);
	return t;

err_unlock:
	mutex_unlock(&group->trigger_lock);
	mutex_unlock(&group->monitor_lock);
	kfree(t);
	return ERR_CAST(task);
}

void psi_trigger_destroy(struct psi_trigger *t)
{
	struct psi_group *group = t->group;
	struct task_struct *task = NULL;
	struct psi_trigger *other;
	unsigned int states = 0;
	u64 period = U64_MAX;

	mutex_lock(&group->monitor_lock);
	mutex_lock(&group->trigger_lock);

	list_del(&t->node);
#ifdef CONFIG_CGROUPS
	/* Wake pollers draining an inactive file on its kernfs wait queue. */
	if (t->of)
		kernfs_notify(t->of->kn);
#endif
	list_for_each_entry(other, &group->triggers, node) {
		states |= BIT(other->state);
		period = min(period, div_u64(other->win.size, UPDATES_PER_WINDOW));
	}
	group->poll_min_period = period;
	WRITE_ONCE(group->poll_states, states);
	if (!states) {
		group->polling_until = 0;
		task = rcu_dereference_protected(group->poll_task,
					lockdep_is_held(&group->trigger_lock));
		rcu_assign_pointer(group->poll_task, NULL);
	}
	mutex_unlock(&group->trigger_lock);

	if (task) {
		/* Drain old scheduler arms before cancelling and stopping. */
		synchronize_rcu();
		del_timer_sync(&group->poll_timer);
		kthread_stop(task);
		atomic_set(&group->poll_wakeup, 0);
		atomic_set(&group->poll_scheduled, 0);
	}
	mutex_unlock(&group->monitor_lock);
	kfree(t);
}

static ssize_t psi_write(struct file *file, const char __user *user_buf,
			 size_t count, enum psi_res res)
{
	struct seq_file *seq = file->private_data;
	struct psi_trigger *t;
	char buf[PSI_TRIGGER_BUFSIZE];
	ssize_t ret;

	if (static_branch_likely(&psi_disabled))
		return -EOPNOTSUPP;
	if (!count || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, user_buf, count))
		return -EFAULT;
	buf[count] = '\0';

	mutex_lock(&seq->lock);
	if (seq->private) {
		ret = -EBUSY;
	} else {
		t = psi_trigger_create(&psi_system, buf, count, res, NULL);
		if (IS_ERR(t)) {
			ret = PTR_ERR(t);
		} else {
			smp_store_release(&seq->private, t);
			ret = count;
		}
	}
	mutex_unlock(&seq->lock);
	return ret;
}

static ssize_t psi_io_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *pos)
{
	return psi_write(file, buf, count, PSI_IO);
}

static ssize_t psi_memory_write(struct file *file, const char __user *buf,
				size_t count, loff_t *pos)
{
	return psi_write(file, buf, count, PSI_MEM);
}

static ssize_t psi_cpu_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *pos)
{
	return psi_write(file, buf, count, PSI_CPU);
}

unsigned int psi_trigger_poll(struct psi_trigger *t, struct file *file,
			      poll_table *wait)
{
	unsigned int mask = DEFAULT_POLLMASK;

	if (!t)
		return mask | POLLERR | POLLPRI;

#ifdef CONFIG_CGROUPS
	if (t->of)
		kernfs_generic_poll(t->of, wait);
	else
#endif
		poll_wait(file, &t->event_wait, wait);

	if (cmpxchg(&t->event, 1, 0) == 1)
		mask |= POLLPRI;
	return mask;
}

static unsigned int psi_fop_poll(struct file *file, poll_table *wait)
{
	struct seq_file *seq = file->private_data;

	return psi_trigger_poll(smp_load_acquire(&seq->private), file, wait);
}

static int psi_fop_release(struct inode *inode, struct file *file)
{
	struct seq_file *seq = file->private_data;

	/* VFS removes poll waiters before releasing the file. */
	if (seq->private)
		psi_trigger_destroy(seq->private);
	return single_release(inode, file);
}

static const struct file_operations psi_io_fops = {
	.open           = psi_io_open,
	.read           = seq_read,
	.llseek         = seq_lseek,
	.write          = psi_io_write,
	.poll           = psi_fop_poll,
	.release        = psi_fop_release,
};

static const struct file_operations psi_memory_fops = {
	.open           = psi_memory_open,
	.read           = seq_read,
	.llseek         = seq_lseek,
	.write          = psi_memory_write,
	.poll           = psi_fop_poll,
	.release        = psi_fop_release,
};

static const struct file_operations psi_cpu_fops = {
	.open           = psi_cpu_open,
	.read           = seq_read,
	.llseek         = seq_lseek,
	.write          = psi_cpu_write,
	.poll           = psi_fop_poll,
	.release        = psi_fop_release,
};

static int __init psi_proc_init(void)
{
	if (static_branch_likely(&psi_disabled))
		return 0;

	proc_mkdir("pressure", NULL);
	proc_create("pressure/io", 0666, NULL, &psi_io_fops);
	proc_create("pressure/memory", 0666, NULL, &psi_memory_fops);
	proc_create("pressure/cpu", 0666, NULL, &psi_cpu_fops);
	return 0;
}
module_init(psi_proc_init);
