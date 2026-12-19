// SPDX-License-Identifier: GPL-2.0
/* Energy Step CPUFreq integration for native Exynos 9810 EMS. */
#include <linux/cpufreq.h>
#include <linux/debugfs.h>
#include <linux/irq_work.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/uaccess.h>
#if defined(CONFIG_DEBUG_FS) && defined(CONFIG_ARM64)
#include <asm/cpu.h>
#include <asm/cputype.h>
#endif
#include <trace/events/power.h>

#include "../sched.h"
#include "../cpufreq_deferred.h"
#include "../tune.h"
#include "energy_step.h"
#include "energy.h"

#define ESG_IDLE_SAMPLE_NS (2 * PART_PERIOD_NS)

struct esg_demand {
	unsigned int measured, forecast, fork_floor;
	int boost;
	bool deadline;
};

struct esg_cpu {
	struct update_util_data hook;
	struct esg_policy *esg;
	struct ems_part_snapshot part;
	struct esg_step step;
	struct esg_io io;
	struct esg_rt rt;
	struct esg_demand demand;
	bool had_rt;
	unsigned int cpu;
};

struct esg_policy {
	struct cpufreq_policy *policy;
	struct cpufreq_deferred deferred;
	struct notifier_block max_qos_nb;
	unsigned int max_qos_class;
	raw_spinlock_t lock;
	struct mutex work_lock;
	struct irq_work model_irq_work;
	struct work_struct model_work;
	const struct ems_group *group;
	struct esg_opp *rates, *calibrated;
	struct esg_cpu *samples;
	unsigned int count, reference, io_floor, step_power;
	u64 last_decision, sampled_at, idle_recheck_at, sample_recheck_at;
	struct esg_range range;
	unsigned int min_freq, max_freq;
	unsigned int calibration[ESG_CALIBRATION_COUNT];
	bool have_range, have_samples, model_checked, range_checked;
};

static bool esg_refresh_range(struct esg_policy *esg)
{
	unsigned int min_freq, max_freq;
	struct esg_range range = {};
	bool boost = cpufreq_boost_enabled();
	bool valid, changed;

	/* ACME reads its policy, PM QoS and electrical limits without sleeping. */
	cpufreq_driver_get_freq_limits(esg->policy, &min_freq, &max_freq);
	if (esg->range_checked && min_freq == esg->min_freq &&
	    max_freq == esg->max_freq && boost == esg->range.boost)
		return false;

	esg->min_freq = min_freq;
	esg->max_freq = max_freq;
	esg->range_checked = true;
	valid = esg_range(esg->rates, esg->count, min_freq, max_freq, boost, &range);
	changed = valid != esg->have_range ||
		  (valid && !esg_same_range(&esg->range, &range));
	esg->have_range = valid;
	esg->range = range;
	return changed;
}

/*
 * One RT task rarely needs a whole OPP, but the burst must not start on the
 * frequency CFS left behind. Name an OPP index inside the live range so thermal
 * caps, PM QoS and OCP limits are honoured without converting calibrated
 * capacity into utilization and back. Returns zero when no row is available.
 */
static unsigned int esg_rt_opp_index(struct esg_policy *esg)
{
	const struct esg_opp *rows = esg->group ? esg->calibrated : esg->rates;

	if (!esg->have_range || esg->count <= ESG_RT_FLOOR_OPP_INDEX)
		return 0;
	/* Clamp the preferred row into the range esg_ceil() would walk. */
	if (ESG_RT_FLOOR_OPP_INDEX < esg->range.first)
		return esg->range.first;
	if (ESG_RT_FLOOR_OPP_INDEX > esg->range.last)
		return 0;
	if (rows[ESG_RT_FLOOR_OPP_INDEX].boost && !esg->range.boost)
		return esg->range.first;
	return ESG_RT_FLOOR_OPP_INDEX;
}

/* Frequency an OPP index denotes in the live table, or zero when unknown. */
static unsigned int esg_rt_target_freq(struct esg_policy *esg, unsigned int opp)
{
	const struct esg_opp *rows = esg->group ? esg->calibrated : esg->rates;

	if (!opp || opp >= esg->count)
		return 0;
	return rows[opp].freq;
}

static unsigned int esg_select(struct esg_policy *esg, u64 now, bool sample_io,
			       bool *urgent, u64 *recheck)
{
	const struct esg_opp *rows = esg->group ? esg->calibrated : esg->rates;
	unsigned int fref = rows[esg->count - 1].freq, cpu, index, demand = 0;
	unsigned int running_demand = 0;
	unsigned int patient = esg->calibration[ESG_PATIENT_WINDOWS];

	*urgent = false;
	*recheck = 0;
	if (!esg->have_range)
		return 0;

	for_each_cpu(cpu, esg->policy->cpus) {
		struct esg_cpu *sample = &esg->samples[cpu];
		const struct esg_demand *local = &sample->demand;
		unsigned int step = 0, io, util;
		u64 expires = sample->part.stamp + ESG_IDLE_SAMPLE_NS;

		/* Running samples are refreshed locally and retired on idle entry. */
		if (!sample->part.valid || (!sample->part.running && now >= expires))
			continue;
		if (local->deadline) {
			*urgent = true;
			*recheck = 0;
			return rows[esg->range.last].freq;
		}
		if (esg->group)
			step = esg_step_util(rows, &esg->range, &sample->step,
					     &sample->part, fref,
					     esg->reference, esg->step_power,
					     patient);

		io = esg_io_util(&sample->io, now, esg->io_floor, sample_io);
		util = esg_target_util(local->measured, max(local->forecast, local->fork_floor),
				       step, io, esg->reference, sample->part.running, local->boost,
				       esg->calibration[ESG_MEASURED_MARGIN]);
		trace_energy_step_sample(cpu, local->measured, local->forecast,
					 local->fork_floor, step, io, util, !!esg->group);
		if (sample->part.running)
			running_demand = max(running_demand, util);
		else if (util && (!*recheck || expires < *recheck))
			*recheck = expires;
		demand = max(demand, util);
	}

	if (running_demand == demand)
		*recheck = 0;
	index = esg_ceil(rows, &esg->range,
			 div_u64((u64)demand * fref, esg->reference));
	/*
	 * An RT grant names a row directly. It only lifts the selection and it
	 * publishes its own hold deadline, so running-demand equality above cannot
	 * discard it and expiry does not need an unrelated scheduler callback.
	 */
	for_each_cpu(cpu, esg->policy->cpus) {
		unsigned int grant = esg_rt_opp(&esg->samples[cpu].rt, now);

		if (!grant)
			continue;
		if (!*recheck || esg->samples[cpu].rt.stamp + ESG_RT_FLOOR_HOLD_NS < *recheck)
			*recheck = esg->samples[cpu].rt.stamp + ESG_RT_FLOOR_HOLD_NS;
		/* Re-clamp against the live range in case a cap moved. */
		index = max(index, min_t(unsigned int, grant, esg->range.last));
	}
	if (index < esg->range.first)
		index = esg->range.first;
	return rows[index].freq;
}

static void esg_recheck(struct esg_policy *esg)
{
	u64 at = esg->sample_recheck_at;

	if (esg->idle_recheck_at && (!at || esg->idle_recheck_at < at))
		at = esg->idle_recheck_at;
	cpufreq_deferred_recheck_at(&esg->deferred, at);
}

/*
 * Publish from the latest samples even when called as a resolver. An intervening
 * driver transition or live cap can change the distance of the same request.
 */
static unsigned int esg_request(struct esg_policy *esg, u64 now)
{
	struct cpufreq_deferred *deferred = &esg->deferred;
	unsigned int cur = READ_ONCE(esg->policy->cur), target;
	bool urgent, evaluate_io = now - esg->sampled_at >= ESG_INTERVAL_NS;
	u64 at = 0, recheck;

	if (evaluate_io) {
		WRITE_ONCE(esg->sampled_at, now);
		esg->sample_recheck_at = 0;
	}
	target = esg_select(esg, now, evaluate_io, &urgent, &recheck);
	/* The Samsung nonzero-margin distance rule is fixed for calibration. */
	if (!urgent && target && cur <= esg->rates[esg->range.last].freq)
		at = esg_eligible_at(esg->rates, &esg->range, cur, target,
				     esg->last_decision, true);
	if (target && target == esg->rates[esg->range.first].freq)
		recheck = 0;

	esg->idle_recheck_at = recheck;
	cpufreq_deferred_request_at(deferred, target, at);
	esg_recheck(esg);
	trace_energy_step_target(esg->policy->cpu, esg->reference, esg->step_power,
				 !!esg->group, target, cur, at);
	return target;
}

/*
 * ACME enforces a tighter cap synchronously. A QoS change alone does not
 * invoke ->limits(), and lifting a cap may leave no deferred work pending.
 * Read the live aggregate since concurrent notifications can arrive late.
 */
static int esg_max_qos_changed(struct notifier_block *nb, unsigned long val,
			       void *data)
{
	struct esg_policy *esg = container_of(nb, struct esg_policy, max_qos_nb);
	unsigned long flags;

	raw_spin_lock_irqsave(&esg->lock, flags);
	if (esg->deferred.active && esg->have_samples && esg_refresh_range(esg)) {
		esg_request(esg, ktime_get_ns());
		cpufreq_deferred_invalidate(&esg->deferred);
	}
	raw_spin_unlock_irqrestore(&esg->lock, flags);
	return NOTIFY_OK;
}

static unsigned int esg_resolve(struct cpufreq_deferred *deferred, unsigned int target)
{
	struct esg_policy *esg = container_of(deferred, struct esg_policy, deferred);
	u64 now = ktime_get_ns();

	if (esg_refresh_range(esg))
		cpufreq_deferred_invalidate(deferred);
	target = esg_request(esg, now);
	if (now >= deferred->eligible_at && target && target != READ_ONCE(esg->policy->cur))
		esg->last_decision = now;
	return target;
}

static void esg_prepare_model(struct work_struct *work)
{
	struct esg_policy *esg = container_of(work, struct esg_policy, model_work);
	const struct ems_group *group = ems_group_for_cpu(ems_model_get(),
						cpumask_first(esg->policy->related_cpus));
	unsigned long flags;
	unsigned int cpu, last = esg->count - 1;
	int ret = -ENODATA;

	if (group && cpumask_equal(&group->possible_cpus, esg->policy->related_cpus))
		ret = esg_map_power(group, esg->rates, esg->calibrated, esg->count);

	raw_spin_lock_irqsave(&esg->lock, flags);
	if (esg->deferred.active && !ret) {
		unsigned int divisor = esg->calibration[ESG_STEP_DIVISOR];

		esg->group = group;
		esg->reference = esg->calibrated[last].capacity;
		esg->step_power = esg_step_power(esg->calibrated, esg->count,
						divisor);
		for_each_cpu(cpu, esg->policy->cpus) {
			esg->samples[cpu].part.valid = false;
			esg->samples[cpu].step.valid = false;
			esg->samples[cpu].io = (struct esg_io) {};
			esg->samples[cpu].rt = (struct esg_rt) {};
		}
		WRITE_ONCE(esg->sampled_at, 0);
		esg->have_samples = false;
		cpufreq_deferred_request(&esg->deferred, 0);
		cpufreq_deferred_invalidate(&esg->deferred);
		/*
		 * A fallback transition may still complete. Give running CPUs a
		 * chance to publish in the new units and reconcile even if all idle.
		 */
		esg->sample_recheck_at = 0;
		esg->idle_recheck_at = ktime_get_ns() + ESG_IDLE_SAMPLE_NS;
		esg_recheck(esg);
	}
	raw_spin_unlock_irqrestore(&esg->lock, flags);
	if (ret)
		pr_info("energy_step: CPU%u continuing with generic demand, model error %d\n",
			esg->policy->cpu, ret);
}

static void esg_queue_model_work(struct irq_work *work)
{
	struct esg_policy *esg = container_of(work, struct esg_policy, model_irq_work);

	queue_work(system_unbound_wq, &esg->model_work);
}

static void esg_update_sample(struct esg_cpu *sample, unsigned int flags, bool idle)
{
	struct esg_policy *esg = sample->esg;
	struct rq *rq = this_rq();
	struct ems_part_snapshot part;
	struct esg_demand demand = {};
	const struct esg_demand *old = &sample->demand;
	unsigned long irqflags, forecast, basis;
	u64 now, next;
	bool fork, limits_changed, local_event, rt_event, rt_runnable;
	bool rt_transition, changed, urgent;

	lockdep_assert_held(&rq->lock);
	raw_spin_lock_irqsave(&esg->lock, irqflags);
	if (!esg->deferred.active)
		goto unlock;
	/* Order timestamps with peer publications under the policy lock. */
	now = ktime_get_ns();
	if (!esg->model_checked && ems_model_get()) {
		esg->model_checked = true;
		/* Workqueue wakeups can take rq locks and re-enter the governor. */
		irq_work_queue(&esg->model_irq_work);
	}

	demand.measured = esg_measured_demand(rq, esg->group, esg->reference);
	forecast = demand.measured;
	basis = esg->reference;
	/* Recurrence and patient qualification use at most two windows. */
	fork = ems_part_sample(rq, now, &part, 2, &forecast, &basis);
	esg->have_samples |= part.valid;
	part.running = !idle && rq->nr_running != 0;
	demand.boost = schedtune_cpu_boost(sample->cpu);
	demand.deadline = part.valid && part.running &&
			  ((flags & SCHED_CPUFREQ_DL) || rq->dl.dl_nr_running);
	if (fork) {
		demand.fork_floor = DIV_ROUND_UP_ULL((u64)forecast * esg->reference, basis);
	} else if (forecast != demand.measured || basis != esg->reference) {
		unsigned int cur = READ_ONCE(esg->policy->cur);
		unsigned int fref = esg->rates[esg->count - 1].freq;
		unsigned int delivered = ems_capacity_at_frequency(esg->reference, cur, fref);

		demand.forecast = DIV_ROUND_UP_ULL((u64)forecast * delivered, basis);
	}
	local_event = esg_io_update(&sample->io, now, flags & SCHED_CPUFREQ_IOWAIT,
				    esg->io_floor);
	/*
	 * inc_rt_tasks() runs after the PELT publications in enqueue_task_rt(),
	 * so runnable state is already visible here under rq->lock. Throttled RT
	 * groups still count as running but cannot execute; leave those to PELT.
	 * A grant needs a genuine transition: the queue was empty at the previous
	 * sample, or the live frequency sits below the OPP the burst would want.
	 */
	rt_runnable = !idle && rq->rt.rt_nr_running && !rq->rt.rt_throttled;
	rt_transition = rt_runnable &&
			(!sample->part.valid || !sample->had_rt ||
			 READ_ONCE(esg->policy->cur) <
			 esg_rt_target_freq(esg, sample->rt.opp));
	rt_event = esg_rt_update(&sample->rt, now, rt_transition, rt_runnable,
				 esg_rt_opp_index(esg));
	sample->had_rt = rt_runnable;
	local_event |= part.valid != sample->part.valid || part.running != sample->part.running;
	urgent = demand.deadline && (!old->deadline || !sample->part.valid);
	changed = (esg->group && (part.epoch != sample->part.epoch ||
				 part.generation != sample->part.generation)) ||
		   demand.measured != old->measured || demand.forecast != old->forecast ||
		   demand.fork_floor != old->fork_floor || demand.boost != old->boost ||
		   demand.deadline != old->deadline;
	sample->part = part;
	sample->demand = demand;

	limits_changed = esg_refresh_range(esg);
	next = esg->sampled_at + ESG_INTERVAL_NS;
	if (now >= next || limits_changed || urgent) {
		esg_request(esg, now);
		if (limits_changed)
			cpufreq_deferred_invalidate(&esg->deferred);
	} else if (rt_event) {
		/* A fresh RT burst outranks the sampling interval; the floor is
		 * upward-only, so OPP-distance throttling still applies. */
		esg_request(esg, now);
	} else if (esg->have_range && !esg->sample_recheck_at &&
		   (local_event || (changed && esg->deferred.armed))) {
		/*
		 * Busy ticks cover steady demand. Follow up on idle and I/O
		 * events, or after a publication races pending driver service.
		 */
		esg->sample_recheck_at = next;
		esg_recheck(esg);
	}
unlock:
	raw_spin_unlock_irqrestore(&esg->lock, irqflags);
}

static void esg_update(struct update_util_data *hook, u64 time, unsigned int flags)
{
	struct esg_cpu *sample = container_of(hook, struct esg_cpu, hook);

	esg_update_sample(sample, flags, false);
}

static struct esg_cpu *esg_local_sample(struct rq *rq)
{
	struct update_util_data *hook;

	if (cpu_of(rq) != smp_processor_id())
		return NULL;
	hook = rcu_dereference_sched(*this_cpu_ptr(&cpufreq_update_util_data));
	if (hook && hook->func == esg_update)
		return container_of(hook, struct esg_cpu, hook);
	return NULL;
}

/* Local-only refresh after accounting, including changes to UTIL_EST. */
void energy_step_refresh(struct rq *rq)
{
	struct esg_cpu *sample = esg_local_sample(rq);

	if (sample)
		esg_update_sample(sample, 0, false);
}

void energy_step_tick(struct rq *rq)
{
	struct esg_cpu *sample = esg_local_sample(rq);
	u64 now;

	if (!sample)
		return;

	/* Fair/RT accounting can already have published on this tick. */
	now = ktime_get_ns();
	if (now >= READ_ONCE(sample->esg->sampled_at) + ESG_INTERVAL_NS ||
	    now - sample->part.stamp >= PART_PERIOD_NS)
		esg_update_sample(sample, 0, false);
}

void energy_step_idle(struct rq *rq)
{
	struct esg_cpu *sample = esg_local_sample(rq);

	if (sample)
		esg_update_sample(sample, 0, true);
}

static int esg_rate_cmp(const void *a, const void *b)
{
	const struct esg_opp *x = a, *y = b;

	return (x->freq > y->freq) - (x->freq < y->freq);
}

static void esg_free(struct esg_policy *esg)
{
	kfree(esg->samples);
	kfree(esg->calibrated);
	kfree(esg->rates);
	kfree(esg);
}

#if defined(CONFIG_DEBUG_FS) && defined(CONFIG_ARM64)
enum esg_cluster {
	ESG_A55,
	ESG_M3,
	ESG_CLUSTER_COUNT,
};

struct esg_cal_file {
	const char *name;
	enum esg_cluster cluster;
	enum esg_calibration setting;
	struct dentry *entry;
};

/* The built-in governor owns the files; bindings follow policy allocations. */
static DEFINE_MUTEX(esg_calibration_lock);
static struct esg_policy *esg_calibration_policies[ESG_CLUSTER_COUNT];
static struct esg_cal_file esg_calibration_files[] = {
	{ "energy_step_m3_measured_headroom", ESG_M3, ESG_MEASURED_MARGIN },
	{ "energy_step_a55_step_divisor", ESG_A55, ESG_STEP_DIVISOR },
	{ "energy_step_m3_step_divisor", ESG_M3, ESG_STEP_DIVISOR },
	{ "energy_step_a55_patient_windows", ESG_A55, ESG_PATIENT_WINDOWS },
	{ "energy_step_m3_patient_windows", ESG_M3, ESG_PATIENT_WINDOWS },
};

static int esg_parse_calibration(enum esg_calibration setting, const char *buf,
				 size_t count)
{
	unsigned int digits = setting == ESG_MEASURED_MARGIN ? 2 : 1;
	unsigned int value, i;

	if (count != digits && (count != digits + 1 || buf[digits] != '\n'))
		return -EINVAL;

	for (i = 0, value = 0; i < digits; i++) {
		if (buf[i] < '0' || buf[i] > '9')
			return -EINVAL;
		value = value * 10 + buf[i] - '0';
	}

	switch (setting) {
	case ESG_MEASURED_MARGIN:
		if (value == 15 || value == 20 || value == 25)
			return value;
		break;
	case ESG_STEP_DIVISOR:
		if (value == 4 || value == 5 || value == 6 || value == 8)
			return value;
		break;
	case ESG_PATIENT_WINDOWS:
		if (value <= 2)
			return value;
		break;
	default:
		break;
	}
	return -EINVAL;
}

static void esg_set_calibration(struct esg_policy *esg,
				 enum esg_calibration setting,
				 unsigned int value)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&esg->lock, flags);
	if (esg->calibration[setting] == value)
		goto unlock;

	esg->calibration[setting] = value;
	/* Headroom takes effect on the next evaluation in either model. */
	if (setting == ESG_MEASURED_MARGIN || !esg->group)
		goto unlock;

	if (setting == ESG_STEP_DIVISOR)
		esg->step_power = esg_step_power(esg->calibrated, esg->count,
						value);

	if (esg->deferred.active && esg->have_samples) {
		/*
		 * A queued resolver must use the new parameters. An in-flight
		 * driver call can finish, followed by a normal-cadence recheck.
		 */
		cpufreq_deferred_request(&esg->deferred, 0);
		cpufreq_deferred_invalidate(&esg->deferred);
		esg->sample_recheck_at = max(ktime_get_ns(),
					    esg->sampled_at + ESG_INTERVAL_NS);
		esg_recheck(esg);
	}
unlock:
	raw_spin_unlock_irqrestore(&esg->lock, flags);
}

static ssize_t esg_calibration_read(struct file *file, char __user *user,
				    size_t count, loff_t *pos)
{
	const struct esg_cal_file *control = file_inode(file)->i_private;
	const struct esg_policy *esg;
	char buf[4];
	int len;

	mutex_lock(&esg_calibration_lock);
	esg = esg_calibration_policies[control->cluster];
	len = esg ? scnprintf(buf, sizeof(buf), "%u\n",
			      esg->calibration[control->setting]) : -ENODEV;
	mutex_unlock(&esg_calibration_lock);
	return len < 0 ? len : simple_read_from_buffer(user, count, pos, buf, len);
}

static ssize_t esg_calibration_write(struct file *file, const char __user *user,
				     size_t count, loff_t *pos)
{
	const struct esg_cal_file *control = file_inode(file)->i_private;
	struct esg_policy *esg;
	char buf[3];
	int value;
	ssize_t ret = -ENODEV;

	if (count > sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, user, count))
		return -EFAULT;
	value = esg_parse_calibration(control->setting, buf, count);
	if (value < 0)
		return value;

	mutex_lock(&esg_calibration_lock);
	esg = esg_calibration_policies[control->cluster];
	if (esg) {
		esg_set_calibration(esg, control->setting, value);
		ret = count;
	}
	mutex_unlock(&esg_calibration_lock);
	return ret;
}

static const struct file_operations esg_calibration_fops = {
	.owner = THIS_MODULE,
	.read = esg_calibration_read,
	.write = esg_calibration_write,
	.llseek = default_llseek,
};

static void esg_bind_calibration_files(struct esg_policy *esg)
{
	u32 midr = per_cpu(cpu_data, esg->policy->cpu).reg_midr;
	enum esg_cluster cluster;
	unsigned int i;

	midr &= MIDR_CPU_MODEL_MASK;
	if (midr == MIDR_CORTEX_A55)
		cluster = ESG_A55;
	else if (midr == MIDR_MEERKAT)
		cluster = ESG_M3;
	else
		return;

	mutex_lock(&esg_calibration_lock);
	for (i = 0; i < ARRAY_SIZE(esg_calibration_files); i++) {
		struct esg_cal_file *control = &esg_calibration_files[i];

		if (control->cluster != cluster ||
		    !IS_ERR_OR_NULL(control->entry))
			continue;

		control->entry = debugfs_create_file(control->name, 0600,
						    NULL, control,
						    &esg_calibration_fops);
	}
	esg_calibration_policies[cluster] = esg;
	mutex_unlock(&esg_calibration_lock);
}

static void esg_unbind_calibration_files(struct esg_policy *esg)
{
	unsigned int i;

	mutex_lock(&esg_calibration_lock);
	for (i = 0; i < ARRAY_SIZE(esg_calibration_policies); i++)
		if (esg_calibration_policies[i] == esg)
			esg_calibration_policies[i] = NULL;
	mutex_unlock(&esg_calibration_lock);
}
#else
static inline void esg_bind_calibration_files(struct esg_policy *esg) { }
static inline void esg_unbind_calibration_files(struct esg_policy *esg) { }
#endif

static int esg_init(struct cpufreq_policy *policy)
{
	struct cpufreq_frequency_table *entry;
	struct esg_policy *esg;
	unsigned int count = 0, i = 0, min_class;
	bool dm_ready;
	int ret;

	if (!policy->freq_table || policy->governor_data)
		return -EINVAL;
	cpufreq_for_each_valid_entry(entry, policy->freq_table)
		if (entry->frequency >= policy->cpuinfo.min_freq &&
		    entry->frequency <= policy->cpuinfo.max_freq)
			count++;
	if (!count)
		return -ENODATA;

	esg = kzalloc(sizeof(*esg), GFP_KERNEL);
	if (!esg)
		return -ENOMEM;
	esg->samples = kcalloc(nr_cpu_ids, sizeof(*esg->samples), GFP_KERNEL);
	esg->rates = kcalloc(count, sizeof(*esg->rates), GFP_KERNEL);
	esg->calibrated = kcalloc(count, sizeof(*esg->calibrated), GFP_KERNEL);
	if (!esg->samples || !esg->rates || !esg->calibrated) {
		esg_free(esg);
		return -ENOMEM;
	}

	cpufreq_for_each_valid_entry(entry, policy->freq_table) {
		if (entry->frequency < policy->cpuinfo.min_freq ||
		    entry->frequency > policy->cpuinfo.max_freq)
			continue;
		esg->rates[i++] = (struct esg_opp) {
			.freq = entry->frequency, .boost = !!(entry->flags & CPUFREQ_BOOST_FREQ),
		};
	}
	sort(esg->rates, count, sizeof(*esg->rates), esg_rate_cmp, NULL);
	for (i = 1; i < count; i++)
		if (esg->rates[i - 1].freq == esg->rates[i].freq) {
			esg_free(esg);
			return -EINVAL;
		}

	esg->count = count;
	esg->policy = policy;
	esg->calibration[ESG_MEASURED_MARGIN] = ESG_DEFAULT_MEASURED_MARGIN;
	esg->calibration[ESG_STEP_DIVISOR] = ESG_DEFAULT_STEP_DIVISOR;
	esg->calibration[ESG_PATIENT_WINDOWS] = ESG_DEFAULT_PATIENT_WINDOWS;
	esg->io_floor = max_t(unsigned int, 1,
		div_u64((u64)esg->rates[0].freq * SCHED_CAPACITY_SCALE,
			esg->rates[count - 1].freq));
	raw_spin_lock_init(&esg->lock);
	mutex_init(&esg->work_lock);
	init_irq_work(&esg->model_irq_work, esg_queue_model_work);
	INIT_WORK(&esg->model_work, esg_prepare_model);
	cpufreq_deferred_init(&esg->deferred, policy, &esg->lock, &esg->work_lock, esg_resolve);
	/* Use the whole ACME domain even when some siblings are offline. */
	ret = exynos_cpufreq_qos_classes(policy->related_cpus, &min_class,
					 &esg->max_qos_class, &dm_ready);
	if (ret)
		goto free_policy;
	esg->max_qos_nb.notifier_call = esg_max_qos_changed;
	ret = pm_qos_add_notifier(esg->max_qos_class, &esg->max_qos_nb);
	if (ret)
		goto free_policy;

	policy->governor_data = esg;
	esg_bind_calibration_files(esg);
	return 0;

free_policy:
	mutex_destroy(&esg->work_lock);
	esg_free(esg);
	return ret;
}

static int esg_start(struct cpufreq_policy *policy)
{
	struct esg_policy *esg = policy->governor_data;
	unsigned long flags;
	unsigned int cpu;

	raw_spin_lock_irqsave(&esg->lock, flags);
	esg->last_decision = 0;
	WRITE_ONCE(esg->sampled_at, 0);
	esg->idle_recheck_at = 0;
	esg->sample_recheck_at = 0;
	esg->range_checked = false;
	esg->have_range = false;
	esg->have_samples = false;
	if (!esg->group) {
		unsigned int capacity = arch_scale_cpu_capacity_ref(policy->cpu);
		unsigned int top = esg->rates[esg->count - 1].freq;

		esg->model_checked = false;
		/* Generic PELT is normalized to the architecture's reference OPP. */
		esg->reference = max(1U, ems_capacity_at_frequency(capacity, top,
					cpufreq_capacity_ref_freq(&policy->cpuinfo)));
	}
	for_each_cpu(cpu, policy->cpus)
		esg->samples[cpu] = (struct esg_cpu) { .esg = esg, .cpu = cpu };
	cpufreq_deferred_start(&esg->deferred, ESG_INTERVAL_NS);
	raw_spin_unlock_irqrestore(&esg->lock, flags);

	for_each_cpu(cpu, policy->cpus)
		cpufreq_add_update_util_hook(cpu, &esg->samples[cpu].hook, esg_update);
	return 0;
}

static void esg_stop(struct cpufreq_policy *policy)
{
	struct esg_policy *esg = policy->governor_data;
	unsigned long flags;
	unsigned int cpu;

	raw_spin_lock_irqsave(&esg->lock, flags);
	cpufreq_deferred_disable(&esg->deferred);
	raw_spin_unlock_irqrestore(&esg->lock, flags);
	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);
	synchronize_sched();
	irq_work_sync(&esg->model_irq_work);
	cancel_work_sync(&esg->model_work);
	cpufreq_deferred_drain(&esg->deferred);
}

static void esg_exit(struct cpufreq_policy *policy)
{
	struct esg_policy *esg = policy->governor_data;

	pm_qos_remove_notifier(esg->max_qos_class, &esg->max_qos_nb);
	esg_unbind_calibration_files(esg);
	policy->governor_data = NULL;
	mutex_destroy(&esg->work_lock);
	esg_free(esg);
}

static void esg_limits(struct cpufreq_policy *policy)
{
	struct esg_policy *esg = policy->governor_data;
	unsigned long flags;

	mutex_lock(&esg->work_lock);
	cpufreq_policy_apply_limits(policy);
	raw_spin_lock_irqsave(&esg->lock, flags);
	esg_refresh_range(esg);
	if (esg->have_samples)
		esg_request(esg, ktime_get_ns());
	cpufreq_deferred_invalidate(&esg->deferred);
	raw_spin_unlock_irqrestore(&esg->lock, flags);
	mutex_unlock(&esg->work_lock);
}

static struct cpufreq_governor energy_step_gov = {
	.name = "energy_step",
	.owner = THIS_MODULE,
	.init = esg_init,
	.start = esg_start,
	.stop = esg_stop,
	.exit = esg_exit,
	.limits = esg_limits,
};

#ifdef CONFIG_CPU_FREQ_DEFAULT_GOV_ENERGY_STEP
struct cpufreq_governor *cpufreq_default_governor(void)
{
	return &energy_step_gov;
}
#endif

static int __init esg_register(void)
{
	return cpufreq_register_governor(&energy_step_gov);
}
fs_initcall(esg_register);
