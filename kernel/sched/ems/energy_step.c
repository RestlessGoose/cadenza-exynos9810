// SPDX-License-Identifier: GPL-2.0
/* Energy Step CPUFreq integration for native Exynos 9810 EMS. */
#include <linux/cpufreq.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <trace/events/power.h>

#include "../sched.h"
#include "../cpufreq_deferred.h"
#include "../tune.h"
#include "energy_step.h"
#include "model.h"

struct esg_cpu {
	struct update_util_data hook;
	struct esg_policy *esg;
	struct ems_part_snapshot part;
	struct esg_step step;
	struct esg_io io;
	unsigned int cpu, measured, forecast, fork_floor, io_vote;
	int boost;
	bool deadline;
};

struct esg_policy {
	struct cpufreq_policy *policy;
	struct cpufreq_deferred deferred;
	raw_spinlock_t lock;
	struct mutex work_lock;
	struct work_struct model_work;
	const struct ems_group *group;
	struct esg_opp *rates, *calibrated;
	struct esg_cpu *samples;
	unsigned int count, reference, io_floor, step_power;
	u64 last_decision, sampled_at;
	struct esg_range range;
	bool have_range, model_checked;
};

static bool esg_refresh_range(struct esg_policy *esg)
{
	unsigned int min_freq, max_freq;
	struct esg_range range = {};
	bool valid, changed;

	/* ACME reads its policy, PM QoS and electrical limits without sleeping. */
	cpufreq_driver_get_freq_limits(esg->policy, &min_freq, &max_freq);
	valid = esg_range(esg->rates, esg->count, min_freq, max_freq,
			  cpufreq_boost_enabled(), &range);
	changed = valid != esg->have_range || (valid &&
		(range.first != esg->range.first || range.last != esg->range.last ||
		 range.boost != esg->range.boost));
	esg->have_range = valid;
	esg->range = range;
	return changed;
}

static unsigned int esg_select(struct esg_policy *esg, u64 now, bool sample_io,
			       bool *urgent)
{
	const struct esg_opp *rows = esg->group ? esg->calibrated : esg->rates;
	unsigned int fref = rows[esg->count - 1].freq, cpu, demand = 0;

	*urgent = false;
	if (!esg->have_range)
		return 0;

	for_each_cpu(cpu, esg->policy->cpus) {
		struct esg_cpu *sample = &esg->samples[cpu];
		unsigned int step = 0, io, util;

		if (!sample->part.valid || now - sample->part.stamp > 2 * PART_PERIOD_NS)
			continue;
		if (sample->deadline) {
			*urgent = true;
			return rows[esg->range.last].freq;
		}
		if (esg->group)
			step = esg_step_util(rows, &esg->range, &sample->step, &sample->part,
					     fref, esg->reference, esg->step_power, ESG_PATIENT);

		if (sample_io)
			sample->io_vote = esg_io_util(&sample->io, now, esg->io_floor);
		io = now - sample->io.stamp <= TICK_NSEC ? sample->io_vote : 0;
		util = esg_target_util(sample->measured,
				       max(sample->forecast, sample->fork_floor),
				       step, io, esg->reference, sample->part.running,
				       sample->boost);
		trace_energy_step_sample(cpu, sample->measured, sample->forecast,
					 sample->fork_floor, step, io, util, !!esg->group);
		demand = max(demand, util);
	}

	return rows[esg_ceil(rows, &esg->range,
			    div_u64((u64)demand * fref, esg->reference))].freq;
}

static unsigned int esg_resolve(struct cpufreq_deferred *deferred, unsigned int target)
{
	struct esg_policy *esg = container_of(deferred, struct esg_policy, deferred);
	u64 now = ktime_get_ns(), at;
	unsigned int cur = READ_ONCE(esg->policy->cur), selected;
	bool urgent, evaluate_io = now - esg->sampled_at >= ESG_INTERVAL_NS;

	esg_refresh_range(esg);
	if (evaluate_io)
		esg->sampled_at = now;
	selected = esg_select(esg, now, evaluate_io, &urgent);
	if (!selected || selected == cur)
		return selected;
	if (!urgent && selected != target) {
		at = esg_eligible_at(esg->rates, &esg->range, cur, selected,
				     esg->last_decision, ESG_MARGIN);
		if (now < at) {
			cpufreq_deferred_request_at(deferred, selected, at);
			return 0;
		}
	}
	esg->last_decision = now;
	return selected;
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
		esg->group = group;
		esg->reference = esg->calibrated[last].capacity;
		esg->step_power = (esg->calibrated[last].power - esg->calibrated[0].power) /
				  ESG_STEP;
		for_each_cpu(cpu, esg->policy->cpus) {
			esg->samples[cpu].part.valid = false;
			esg->samples[cpu].step.valid = false;
			esg->samples[cpu].io = (struct esg_io) {};
			esg->samples[cpu].io_vote = 0;
		}
		esg->sampled_at = 0;
		cpufreq_deferred_request(&esg->deferred, 0);
		cpufreq_deferred_invalidate(&esg->deferred);
	}
	raw_spin_unlock_irqrestore(&esg->lock, flags);
	if (ret)
		pr_info("energy_step: CPU%u continuing with generic demand, model error %d\n",
			esg->policy->cpu, ret);
}

static void esg_update(struct update_util_data *hook, u64 time, unsigned int flags)
{
	struct esg_cpu *sample = container_of(hook, struct esg_cpu, hook);
	struct esg_policy *esg = sample->esg;
	struct rq *rq = this_rq();
	unsigned long irqflags, forecast, basis;
	unsigned int target, cur;
	u64 now, at;
	bool fork, changed, urgent, evaluate_io;

	lockdep_assert_held(&rq->lock);
	raw_spin_lock_irqsave(&esg->lock, irqflags);
	if (!esg->deferred.active)
		goto unlock;
	/* Order timestamps with peer publications under the policy lock. */
	now = ktime_get_ns();
	if (!esg->model_checked && ems_model_get()) {
		esg->model_checked = true;
		queue_work(system_unbound_wq, &esg->model_work);
	}

	sample->measured = esg_measured_demand(rq, esg->group, esg->reference);
	forecast = sample->measured;
	basis = esg->reference;
	fork = ems_part_sample(rq, now, &sample->part, max(2, ESG_PATIENT),
			       &forecast, &basis);
	sample->part.running = rq->nr_running != 0;
	sample->boost = schedtune_cpu_boost(sample->cpu);
	sample->deadline = (flags & SCHED_CPUFREQ_DL) || rq->dl.dl_nr_running;
	sample->fork_floor = fork ? DIV_ROUND_UP_ULL((u64)forecast * esg->reference, basis) : 0;
	sample->forecast = 0;
	cur = READ_ONCE(esg->policy->cur);
	if (!fork && (forecast != sample->measured || basis != esg->reference)) {
		unsigned int fref = esg->rates[esg->count - 1].freq;
		unsigned int delivered = div_u64((u64)esg->reference * min(cur, fref), fref);

		sample->forecast = DIV_ROUND_UP_ULL((u64)forecast * delivered, basis);
	}
	esg_io_update(&sample->io, now, flags & SCHED_CPUFREQ_IOWAIT, esg->io_floor);

	changed = esg_refresh_range(esg);
	evaluate_io = now - esg->sampled_at >= ESG_INTERVAL_NS;
	if (!evaluate_io && !changed && !esg->deferred.armed &&
	    !sample->deadline && sample->part.running)
		goto unlock;
	if (evaluate_io)
		esg->sampled_at = now;
	target = esg_select(esg, now, evaluate_io, &urgent);
	at = urgent || !target ? 0 : esg_eligible_at(esg->rates, &esg->range, cur,
						     target, esg->last_decision, ESG_MARGIN);
	cpufreq_deferred_request_at(&esg->deferred, target, at);
	if (changed)
		cpufreq_deferred_invalidate(&esg->deferred);
unlock:
	raw_spin_unlock_irqrestore(&esg->lock, irqflags);
}

/* Local-only refresh after accounting, including the first and last runnable task. */
void energy_step_refresh(struct rq *rq)
{
	struct update_util_data *hook;

	if (cpu_of(rq) != smp_processor_id())
		return;
	hook = rcu_dereference_sched(*this_cpu_ptr(&cpufreq_update_util_data));
	if (hook && hook->func == esg_update)
		esg_update(hook, rq_clock(rq), 0);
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

static int esg_init(struct cpufreq_policy *policy)
{
	struct cpufreq_frequency_table *entry;
	struct esg_policy *esg;
	unsigned int count = 0, i = 0;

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
	esg->io_floor = max_t(unsigned int, 1,
		div_u64((u64)esg->rates[0].freq * SCHED_CAPACITY_SCALE,
			esg->rates[count - 1].freq));
	raw_spin_lock_init(&esg->lock);
	mutex_init(&esg->work_lock);
	INIT_WORK(&esg->model_work, esg_prepare_model);
	cpufreq_deferred_init(&esg->deferred, policy, &esg->lock, &esg->work_lock, esg_resolve);
	policy->governor_data = esg;
	return 0;
}

static int esg_start(struct cpufreq_policy *policy)
{
	struct esg_policy *esg = policy->governor_data;
	unsigned long flags;
	unsigned int cpu;

	raw_spin_lock_irqsave(&esg->lock, flags);
	esg->last_decision = 0;
	esg->sampled_at = 0;
	esg->have_range = false;
	if (!esg->group) {
		esg->model_checked = false;
		esg->reference = max_t(unsigned long, 1, capacity_orig_of(policy->cpu));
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
	cancel_work_sync(&esg->model_work);
	cpufreq_deferred_drain(&esg->deferred);
}

static void esg_exit(struct cpufreq_policy *policy)
{
	struct esg_policy *esg = policy->governor_data;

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

static int __init esg_register(void)
{
	return cpufreq_register_governor(&energy_step_gov);
}
fs_initcall(esg_register);
