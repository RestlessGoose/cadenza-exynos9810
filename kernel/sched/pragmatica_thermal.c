// SPDX-License-Identifier: GPL-2.0
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/debugfs.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/power_supply.h>
#include <linux/pragmatica.h>
#include <linux/seq_file.h>
#include <linux/suspend.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#include "cpufreq_pragmatica.h"
#include "pragmatica_thermal.h"
#include "pragmatica_budget.h"
#include "pragmatica_config.h"

#define THERMAL_MAX_UJ		(1ULL << 40)
#define THERMAL_MAX_ZONES	8
#define THERMAL_STEP_MS		100
#define THERMAL_MAX_STEPS	16
#define THERMAL_SENSOR_MS	1000
#define THERMAL_DORMANT_MS	(5 * THERMAL_SENSOR_MS)

struct thermal_sensors {
	char zones[THERMAL_MAX_ZONES][THERMAL_NAME_LENGTH];
	char battery[32];
	int nr_zones;
};

struct thermal_feedback {
	u64 soc_ns, battery_ns;
	int soc_mc, battery_mc;
};

/* Heat above ambient, in uJ (capacity in mJ/K times temperature in mC). */
struct thermal_heat {
	u64 soc, chassis;
	bool overflow;
};

struct thermal_input {
	u64 uj;
	u32 rem;
	bool missing, overflow;
};

struct thermal_cpu {
	struct pragmatica_activity last;
	bool valid;
};

struct thermal_busy {
	u64 wall, core, shared;
	unsigned int cpus;
	bool missing;
};

struct thermal_policy {
	u64 updated_us;
	unsigned int applied_khz, sustainable_khz, ceiling_khz;
	struct thermal_busy busy;
	struct pragmatica_budget_activity activity;
	unsigned int activity_cpus;
	bool watched;
};

static struct thermal_sensors sensors;
static struct thermal_feedback feedback;
static struct pragmatica_params config;
static unsigned int config_generation;
static struct thermal_heat heat;
static struct thermal_input input;
static struct pragmatica_thermal_state state;
static DEFINE_PER_CPU(struct thermal_cpu, thermal_cpus);
static DEFINE_PER_CPU(struct thermal_policy, thermal_policies);
static DEFINE_SPINLOCK(sample_lock);
static DEFINE_MUTEX(model_lock);
static unsigned int users, watched_policies, thermal_epoch;
static bool configured, started, suspended;
static u64 last_model_ns, resumed_ns, coverage_gap_ns, soc_feedback_ns;
static u64 battery_feedback_ns;

static void thermal_workfn(struct work_struct *work);
static void thermal_turbofn(struct work_struct *work);
static void thermal_sensor_workfn(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(thermal_work, thermal_workfn);
static DECLARE_DELAYED_WORK(thermal_turbo, thermal_turbofn);
static DECLARE_DEFERRABLE_WORK(thermal_sensor_work, thermal_sensor_workfn);

static void thermal_track_policy(struct thermal_policy *slot)
{
	bool limited = slot->ceiling_khz && slot->ceiling_khz != UINT_MAX;
	bool watch = slot->sustainable_khz && (slot->applied_khz > slot->sustainable_khz ||
					      (limited && slot->activity.core));

	/* A busy policy at its thermal cap still needs a recovery check. */
	if (watch != slot->watched) {
		if (watch)
			watched_policies++;
		else
			watched_policies--;
		slot->watched = watch;
	}
	if (!watched_policies)
		cancel_delayed_work(&thermal_turbo);
	else if (!suspended)
		queue_delayed_work(system_freezable_wq, &thermal_turbo,
				   msecs_to_jiffies(READ_ONCE(pragmatica_params.sample_ms)));
}

bool pragmatica_thermal_enabled(void)
{
	return READ_ONCE(configured);
}

bool pragmatica_thermal_paused(void)
{
	return READ_ONCE(suspended);
}

unsigned int pragmatica_thermal_epoch(void)
{
	return smp_load_acquire(&thermal_epoch);
}

void pragmatica_thermal_watch(struct cpufreq_policy *policy, unsigned int sustainable,
			      unsigned int ceiling)
{
	unsigned int first = cpumask_first(policy->related_cpus);
	struct thermal_policy *slot;

	if (!pragmatica_thermal_enabled() || first >= nr_cpu_ids)
		return;
	spin_lock(&sample_lock);
	slot = &per_cpu(thermal_policies, first);
	slot->sustainable_khz = sustainable;
	slot->ceiling_khz = ceiling;
	thermal_track_policy(slot);
	spin_unlock(&sample_lock);
}

static u64 thermal_relax(u64 energy, u32 g, u64 elapsed_ms, u64 cap)
{
	u64 rate = (u64)g * min_t(u64, elapsed_ms, U32_MAX);
	u64 total = rate + cap * MSEC_PER_SEC;
	int shift = max(0, fls64(total) - 32);

	/* Scale only long intervals, where both terms may exceed u32. */
	return mul_u64_u32_div(energy, rate >> shift, total >> shift);
}

static u32 thermal_conductance(const struct pragmatica_params *cfg, u64 rise_mc)
{
	return min_t(u64, PRAGMATICA_MAX_G, cfg->soc_g +
		     div_u64(rise_mc * cfg->soc_slope, 1000));
}

static void thermal_exchange(const struct pragmatica_params *cfg, struct thermal_heat *h,
			     u64 elapsed_ms)
{
	u64 soc_mc = div_u64(h->soc, cfg->soc_cap);
	u64 chassis_mc = div_u64(h->chassis, cfg->chassis_cap);
	u64 eq_cap = div_u64((u64)cfg->soc_cap * cfg->chassis_cap,
			     cfg->soc_cap + cfg->chassis_cap);
	u32 conductance = thermal_conductance(cfg, max(soc_mc, chassis_mc));
	u64 soc_weighted = h->soc * cfg->chassis_cap;
	u64 chassis_weighted = h->chassis * cfg->soc_cap;
	u64 *hot = &h->soc, *cold = &h->chassis;
	u64 delta, moved;

	if (soc_weighted < chassis_weighted) {
		swap(soc_weighted, chassis_weighted);
		swap(hot, cold);
	}
	delta = div_u64(soc_weighted - chassis_weighted, cfg->soc_cap + cfg->chassis_cap);
	moved = thermal_relax(delta, conductance, elapsed_ms, eq_cap);
	moved = min3(moved, *hot, THERMAL_MAX_UJ - *cold);
	*hot -= moved;
	*cold += moved;

	h->chassis -= thermal_relax(h->chassis, cfg->ambient_g, elapsed_ms,
				    cfg->chassis_cap);
}

static u64 thermal_add(u64 a, u64 b, bool *overflow)
{
	if (b > THERMAL_MAX_UJ - a) {
		*overflow = true;
		return THERMAL_MAX_UJ;
	}

	return a + b;
}

static void thermal_integrate(const struct pragmatica_params *cfg, struct thermal_heat *h,
			      u64 elapsed_ms, const struct thermal_input *in)
{
	unsigned int count = 1, i;
	u32 ms_rem, uj_rem;
	u64 step_ms, step_uj;

	/* Treat heat collected during a delayed pass as uniform over the interval. */
	if (elapsed_ms)
		count = min_t(u64, THERMAL_MAX_STEPS, (elapsed_ms - 1) / THERMAL_STEP_MS + 1);
	step_ms = div_u64_rem(elapsed_ms, count, &ms_rem);
	step_uj = div_u64_rem(in->uj, count, &uj_rem);
	h->overflow |= in->overflow;

	for (i = 0; i < count; i++) {
		u64 duration = step_ms + (i < ms_rem);
		u64 before = duration / 2;

		thermal_exchange(cfg, h, before);
		h->soc = thermal_add(h->soc, step_uj + (i < uj_rem), &h->overflow);
		thermal_exchange(cfg, h, duration - before);
	}
}

static void thermal_account_power(struct thermal_input *in, u32 power, u64 active_us)
{
	u32 rem;
	u64 seconds = div_u64_rem(active_us, USEC_PER_SEC, &rem);
	u64 fraction = (u64)power * rem + in->rem;
	u64 uj;

	if (power && seconds > div_u64(THERMAL_MAX_UJ, power)) {
		in->uj = THERMAL_MAX_UJ;
		in->overflow = true;
		return;
	}

	uj = power * seconds + div_u64_rem(fraction, USEC_PER_SEC, &in->rem);
	in->uj = thermal_add(in->uj, uj, &in->overflow);
}

static bool thermal_active_delta(const struct pragmatica_activity *old,
				 const struct pragmatica_activity *new, u64 *busy)
{
	u64 elapsed, idle;

	if (new->wall_us <= old->wall_us || new->idle_us < old->idle_us)
		return false;
	elapsed = new->wall_us - old->wall_us;
	idle = new->idle_us - old->idle_us;
	if (idle > elapsed && idle - elapsed > old->read_us + new->read_us + 1)
		return false;

	*busy = elapsed - min(idle, elapsed);
	return true;
}

static void thermal_publish_activity(struct thermal_policy *slot)
{
	struct thermal_busy *busy = &slot->busy;

	slot->activity_cpus = 0;
	slot->activity = (struct pragmatica_budget_activity) {};
	if (!busy->missing && busy->wall &&
	    busy->wall <= (u64)READ_ONCE(pragmatica_params.sensor_age_ms) * USEC_PER_MSEC) {
		slot->activity.core = DIV_ROUND_UP_ULL(busy->core * PRAGMATICA_HEADROOM_SCALE,
						      busy->wall);
		slot->activity.shared = DIV_ROUND_UP_ULL(busy->shared * PRAGMATICA_HEADROOM_SCALE,
							busy->wall);
		slot->activity_cpus = busy->cpus;
	}
	*busy = (struct thermal_busy) {};
}

void pragmatica_thermal_activity(unsigned int cpu, unsigned int cpus,
				 struct pragmatica_budget_activity *activity)
{
	const struct thermal_policy *slot = &per_cpu(thermal_policies, cpu);

	spin_lock(&sample_lock);
	if (slot->activity_cpus == cpus)
		*activity = slot->activity;
	spin_unlock(&sample_lock);
}

static void thermal_sample_policy(struct cpufreq_policy *policy, unsigned int applied)
{
	unsigned int first = cpumask_first(policy->related_cpus), cpu;
	struct pragmatica_domain domain;
	struct pragmatica_opp opp;
	struct thermal_policy *slot;
	u64 now = ktime_to_us(ktime_get()), elapsed, shared = 0, core_busy = 0;
	unsigned int core = 0, cpus = 0;
	bool covered, missing = false;

	if (first >= nr_cpu_ids)
		return;
	slot = &per_cpu(thermal_policies, first);
	elapsed = slot->updated_us ? now - slot->updated_us : 0;
	covered = elapsed && slot->applied_khz && !READ_ONCE(policy->fast_switch_enabled) &&
		  pragmatica_read_domain(policy, &domain) && domain.power_uw &&
		  pragmatica_read_opp(&domain, slot->applied_khz, &opp);
	if (covered) {
		/* Idle counters do not identify the ABI of the running work. */
		core = max(opp.core[PRAGMATICA_NATIVE], opp.core[PRAGMATICA_COMPAT]);
	}

	for_each_cpu_and(cpu, policy->related_cpus, cpu_online_mask) {
		struct thermal_cpu *sample = &per_cpu(thermal_cpus, cpu);
		struct pragmatica_activity activity;
		u64 busy;

		cpus++;
		if (!pragmatica_read_activity(cpu, &activity)) {
			sample->valid = false;
			input.missing = true;
			missing = true;
			continue;
		}
		if (elapsed) {
			if (!sample->valid ||
			    !thermal_active_delta(&sample->last, &activity, &busy)) {
				input.missing = true;
				missing = true;
				busy = sample->valid ? elapsed : 0;
			}
			busy = min(busy, elapsed);
			if (check_add_overflow(core_busy, busy, &core_busy))
				missing = true;
			/* Bound the union of busy intervals without assuming overlap. */
			shared += min(busy, elapsed - shared);
			if (covered)
				thermal_account_power(&input, core, busy);
		}
		sample->last = activity;
		sample->valid = true;
	}
	if (covered)
		thermal_account_power(&input, opp.shared, shared);
	else if (elapsed)
		input.missing = true;

	if (elapsed) {
		struct thermal_busy *busy = &slot->busy;

		if (missing || (busy->wall && busy->cpus != cpus) ||
		    check_add_overflow(busy->wall, elapsed, &busy->wall) ||
		    check_add_overflow(busy->core, core_busy, &busy->core) ||
		    check_add_overflow(busy->shared, shared, &busy->shared))
			busy->missing = true;
		busy->cpus = cpus;
	}
	slot->updated_us = now;
	slot->applied_khz = applied;
	thermal_track_policy(slot);
}

void pragmatica_thermal_transition(struct cpufreq_policy *policy, unsigned int khz)
{
	if (!READ_ONCE(started))
		return;

	spin_lock(&sample_lock);
	if (!suspended)
		thermal_sample_policy(policy, khz);
	spin_unlock(&sample_lock);
}

static bool thermal_collect(void)
{
	unsigned int cpu;
	bool found = false;

	get_online_cpus();
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);

		if (!policy) {
			spin_lock(&sample_lock);
			input.missing = true;
			spin_unlock(&sample_lock);
			continue;
		}
		if (cpu == cpumask_first_and(policy->related_cpus, cpu_online_mask)) {
			unsigned int first = cpumask_first(policy->related_cpus);
			struct thermal_policy *slot = &per_cpu(thermal_policies, first);
			unsigned int applied;

			spin_lock(&sample_lock);
			applied = READ_ONCE(policy->transition_ongoing) ?
				  slot->applied_khz : READ_ONCE(policy->cur);
			thermal_sample_policy(policy, applied);
			thermal_publish_activity(slot);
			spin_unlock(&sample_lock);
			found = true;
		}
		cpufreq_cpu_put(policy);
	}
	put_online_cpus();
	return found;
}

static bool thermal_sensor_fresh(u64 now, u64 sample)
{
	return sample && sample >= resumed_ns && sample <= now &&
	       now - sample <= (u64)config.sensor_age_ms * NSEC_PER_MSEC;
}

static void thermal_soc_sample(u64 now, u64 oldest, struct thermal_feedback *sample)
{
#if IS_REACHABLE(CONFIG_THERMAL)
	int i;

	for (i = 0; i < sensors.nr_zones; i++) {
		int temp;
		u64 time;

		if (thermal_zone_read_cached(sensors.zones[i], &temp, &time) ||
		    !time || time < oldest || time > now ||
		    temp < -40000 || temp > 150000)
			continue;

		if (!sample->soc_ns || temp > sample->soc_mc ||
		    (temp == sample->soc_mc && time > sample->soc_ns)) {
			sample->soc_mc = temp;
			sample->soc_ns = time;
		}
	}
#endif
}

static bool thermal_battery_sample(int *battery_mc)
{
#if IS_REACHABLE(CONFIG_POWER_SUPPLY)
	union power_supply_propval value;
	struct power_supply *battery;
	int ret;

	if (!sensors.battery[0])
		return false;
	battery = power_supply_get_by_name(sensors.battery);
	if (!battery)
		return false;
	ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_TEMP, &value);
	power_supply_put(battery);
	if (ret || value.intval < -400 || value.intval > 1500)
		return false;

	*battery_mc = value.intval * 100;
	return true;
#else
	return false;
#endif
}

static u64 thermal_at_temp(u32 capacity, int ambient, int temp)
{
	return (u64)capacity * max(0, temp - ambient);
}

static u64 thermal_headroom(u64 energy, u64 limit)
{
	return energy < limit ? limit - energy : 0;
}

static u64 thermal_correct(u64 energy, u64 observed, u32 conductance, u32 capacity,
			   u64 now, u64 stamp, u64 previous, bool covered)
{
	u64 elapsed;

	if (observed >= energy)
		return observed;
	if (!covered || !previous || now - stamp > THERMAL_SENSOR_MS * NSEC_PER_MSEC)
		return energy;
	elapsed = div_u64(stamp - previous, NSEC_PER_MSEC);
	elapsed = min_t(u64, elapsed, THERMAL_SENSOR_MS);
	/* Relax on the reservoir's RC timescale; battery is only a proxy. */
	return energy - thermal_relax(energy - observed, conductance, elapsed, capacity);
}

static void thermal_sensor_workfn(struct work_struct *work)
{
	struct thermal_feedback sample = {};
	u64 now = ktime_get_boot_ns(), age, oldest;

	mutex_lock(&model_lock);
	age = (u64)config.sensor_age_ms * NSEC_PER_MSEC;
	oldest = max(resumed_ns, now - min(now, age));
	mutex_unlock(&model_lock);

	if (!READ_ONCE(suspended)) {
		thermal_soc_sample(now, oldest, &sample);
		if (thermal_battery_sample(&sample.battery_mc))
			sample.battery_ns = now;

		mutex_lock(&model_lock);
		if (!READ_ONCE(suspended))
			feedback = sample;
		mutex_unlock(&model_lock);
	}

	spin_lock(&sample_lock);
	if (!suspended)
		queue_delayed_work(system_freezable_wq, &thermal_sensor_work,
				   msecs_to_jiffies(users ? THERMAL_SENSOR_MS :
							    THERMAL_DORMANT_MS));
	spin_unlock(&sample_lock);
}

static void thermal_update(bool active, const struct pragmatica_params *next,
			   unsigned int generation)
{
	struct thermal_input pending;
	u64 now, elapsed_ms;
	bool found = thermal_collect();
	bool soc_fresh, battery_available, reconfigured, covered, ready;

	spin_lock(&sample_lock);
	pending = input;
	input = (struct thermal_input) { .rem = pending.rem };
	spin_unlock(&sample_lock);

	now = ktime_get_boot_ns();
	elapsed_ms = last_model_ns ? div_u64(now - last_model_ns, NSEC_PER_MSEC) : 0;
	thermal_integrate(&config, &heat, elapsed_ms, &pending);
	last_model_ns = last_model_ns ? last_model_ns + elapsed_ms * NSEC_PER_MSEC : now;
	reconfigured = next && generation != config_generation;
	if (reconfigured) {
		config = *next;
		config_generation = generation;
	}
	if (pending.missing || !found || !active)
		coverage_gap_ns = now;

	soc_fresh = active && thermal_sensor_fresh(now, feedback.soc_ns);
	battery_available = active && thermal_sensor_fresh(now, feedback.battery_ns);
	covered = found && !pending.missing && (elapsed_ms || state.power_covered);
	ready = covered && soc_fresh && feedback.soc_ns >= coverage_gap_ns &&
		battery_available && !heat.overflow;
	if (soc_fresh && feedback.soc_ns > soc_feedback_ns) {
		if (!reconfigured)
			heat.soc = thermal_correct(heat.soc,
				thermal_at_temp(config.soc_cap, config.ambient_mc, feedback.soc_mc),
				config.soc_g, config.soc_cap, now, feedback.soc_ns, soc_feedback_ns, ready);
		soc_feedback_ns = feedback.soc_ns;
	}
	if (battery_available && feedback.battery_ns > battery_feedback_ns) {
		if (!reconfigured)
			heat.chassis = thermal_correct(heat.chassis,
				thermal_at_temp(config.chassis_cap, config.ambient_mc, feedback.battery_mc),
				config.ambient_g, config.chassis_cap, now, feedback.battery_ns,
				battery_feedback_ns, ready);
		battery_feedback_ns = feedback.battery_ns;
	}

	state = (struct pragmatica_thermal_state) {
		.updated_ns = now,
		.soc_sample_ns = feedback.soc_ns,
		.battery_sample_ns = feedback.battery_ns,
		.soc_uj = heat.soc,
		.chassis_uj = heat.chassis,
		.soc_mc = min_t(u64, INT_MAX, config.ambient_mc + div_u64(heat.soc, config.soc_cap)),
		.chassis_mc = min_t(u64, INT_MAX,
				    config.ambient_mc + div_u64(heat.chassis, config.chassis_cap)),
		.soc_sensor_mc = feedback.soc_mc,
		.battery_mc = feedback.battery_mc,
		.soc_fresh = soc_fresh,
		.battery_available = battery_available,
		.power_covered = covered,
		.overflow = heat.overflow,
		.ready = ready,
	};

	if (state.ready) {
		state.soc_headroom_uj = thermal_headroom(heat.soc,
			thermal_at_temp(config.soc_cap, config.ambient_mc, config.soc_limit_mc));
		state.chassis_headroom_uj = thermal_headroom(heat.chassis,
			thermal_at_temp(config.chassis_cap, config.ambient_mc, config.chassis_limit_mc));
	}
}

static struct pragmatica_budget_sample thermal_budget(unsigned int profile)
{
	struct pragmatica_budget_sample sample = {
		.ready = state.ready,
		.power_covered = state.power_covered,
		.period_ms = config.budget_ms,
		.full_pct = config.turbo_pct,
		.recovery_pct = config.recovery_pct,
		.generation = config_generation,
		.profile = profile,
	};
	u32 rise = config.soc_limit_mc - config.ambient_mc;
	u32 conductance = thermal_conductance(&config, rise);
	u64 soc_limit, chassis_limit, steady;

	/* Reservoir headroom restricts turbo; the base uses equilibrium dissipation. */
	steady = div_u64((u64)rise * conductance * config.ambient_g,
			 conductance + config.ambient_g);
	steady = min(steady, (u64)(config.chassis_limit_mc - config.ambient_mc) * config.ambient_g);
	sample.steady_uw = div_u64(steady * config.budget_pct, 100);
	if (pragmatica_profile(profile) == PRAGMATICA_POWERSAVE) {
		sample.steady_uw = div_u64(sample.steady_uw * config.powersave_budget_pct, 100);
		sample.full_pct = clamp(config.powersave_turbo_pct, config.turbo_pct,
					100 - config.recovery_pct);
	}

	if (!state.ready)
		return sample;

	soc_limit = thermal_at_temp(config.soc_cap, config.ambient_mc, config.soc_limit_mc);
	chassis_limit = thermal_at_temp(config.chassis_cap, config.ambient_mc,
				       config.chassis_limit_mc);
	sample.soc_headroom = div64_u64(state.soc_headroom_uj * PRAGMATICA_HEADROOM_SCALE,
					soc_limit);
	sample.chassis_headroom = div64_u64(state.chassis_headroom_uj * PRAGMATICA_HEADROOM_SCALE,
					    chassis_limit);

	return sample;
}

static void thermal_turbofn(struct work_struct *work)
{
	spin_lock(&sample_lock);
	if (!suspended && watched_policies)
		mod_delayed_work(system_freezable_wq, &thermal_work, 0);
	spin_unlock(&sample_lock);
}

static void thermal_workfn(struct work_struct *work)
{
	struct pragmatica_budget_sample sample = {};
	unsigned int epoch = pragmatica_thermal_epoch(), generation;
	unsigned int profile = READ_ONCE(pragmatica_profile_seq);
	struct pragmatica_params next;

	pragmatica_params_snapshot(&next, &generation);
	mutex_lock(&model_lock);
	if (!READ_ONCE(suspended)) {
		if (!state.updated_ns || resumed_ns > state.updated_ns ||
		    generation != config_generation ||
		    ktime_get_boot_ns() - state.updated_ns >= NSEC_PER_MSEC)
			thermal_update(true, &next, generation);
		sample = thermal_budget(profile);
	}
	mutex_unlock(&model_lock);

	sample.epoch = epoch;
	if (READ_ONCE(users) && !READ_ONCE(suspended) &&
	    epoch == pragmatica_thermal_epoch() && profile == READ_ONCE(pragmatica_profile_seq))
		pragmatica_budget_update(&sample);

	spin_lock(&sample_lock);
	if (!suspended)
		queue_delayed_work(system_freezable_wq, &thermal_work,
				   msecs_to_jiffies(users ? next.sample_ms : THERMAL_DORMANT_MS));
	spin_unlock(&sample_lock);
}

void pragmatica_thermal_profile_changed(void)
{
	spin_lock(&sample_lock);
	if (started && !suspended)
		mod_delayed_work(system_freezable_wq, &thermal_work, 0);
	spin_unlock(&sample_lock);
}

void pragmatica_thermal_params_changed(void)
{
	spin_lock(&sample_lock);
	smp_store_release(&thermal_epoch, thermal_epoch + 1);
	if (started && !suspended) {
		mod_delayed_work(system_freezable_wq, &thermal_work, 0);
		if (watched_policies)
			mod_delayed_work(system_freezable_wq, &thermal_turbo,
					 msecs_to_jiffies(READ_ONCE(pragmatica_params.sample_ms)));
	}
	spin_unlock(&sample_lock);
}

void pragmatica_thermal_start(void)
{
	spin_lock(&sample_lock);
	if (!users && configured && !suspended)
		mod_delayed_work(system_freezable_wq, &thermal_sensor_work, 0);
	WRITE_ONCE(users, users + 1);
	smp_store_release(&thermal_epoch, thermal_epoch + 1);
	if (configured && !suspended) {
		WRITE_ONCE(started, true);
		mod_delayed_work(system_freezable_wq, &thermal_work, 0);
	}
	spin_unlock(&sample_lock);
}

void pragmatica_thermal_stop(struct cpufreq_policy *policy)
{
	unsigned int cpu = cpumask_first(policy->related_cpus);

	spin_lock(&sample_lock);
	if (cpu < nr_cpu_ids) {
		struct thermal_policy *slot = &per_cpu(thermal_policies, cpu);

		slot->sustainable_khz = 0;
		slot->ceiling_khz = 0;
		thermal_track_policy(slot);
	}
	WRITE_ONCE(users, users - 1);
	smp_store_release(&thermal_epoch, thermal_epoch + 1);
	if (started && users && !suspended)
		mod_delayed_work(system_freezable_wq, &thermal_work, 0);
	spin_unlock(&sample_lock);
}

void pragmatica_thermal_snapshot(struct pragmatica_thermal_state *snapshot)
{
	u64 now;

	mutex_lock(&model_lock);
	*snapshot = state;
	now = ktime_get_boot_ns();
	if (!thermal_sensor_fresh(now, state.soc_sample_ns))
		snapshot->soc_fresh = false;
	if (!thermal_sensor_fresh(now, state.battery_sample_ns))
		snapshot->battery_available = false;
	if (now - state.updated_ns > ((u64)config.sensor_age_ms * NSEC_PER_MSEC))
		snapshot->power_covered = false;
	if (READ_ONCE(suspended))
		snapshot->power_covered = false;
	if (!snapshot->power_covered || !snapshot->soc_fresh || !snapshot->battery_available) {
		snapshot->ready = false;
		snapshot->soc_headroom_uj = 0;
		snapshot->chassis_headroom_uj = 0;
	}
	mutex_unlock(&model_lock);
}

static int thermal_cpu_event(struct notifier_block *nb, unsigned long action, void *data)
{
	unsigned int cpu = (unsigned long)data;

	switch (action & ~CPU_TASKS_FROZEN) {
	case CPU_UP_PREPARE:
	case CPU_DEAD:
		spin_lock(&sample_lock);
		per_cpu(thermal_cpus, cpu).valid = false;
		if (started) {
			input.missing = true;
			smp_store_release(&thermal_epoch, thermal_epoch + 1);
			if (!suspended)
				mod_delayed_work(system_freezable_wq, &thermal_work, 0);
		}
		spin_unlock(&sample_lock);
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block thermal_cpu_nb = {
	.notifier_call = thermal_cpu_event,
};

static int thermal_pm_event(struct notifier_block *nb, unsigned long action, void *data)
{
	unsigned int cpu;

	switch (action) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		spin_lock(&sample_lock);
		WRITE_ONCE(suspended, true);
		smp_store_release(&thermal_epoch, thermal_epoch + 1);
		spin_unlock(&sample_lock);
		cancel_delayed_work_sync(&thermal_turbo);
		cancel_delayed_work_sync(&thermal_work);
		cancel_delayed_work_sync(&thermal_sensor_work);
		mutex_lock(&model_lock);
		if (READ_ONCE(started))
			thermal_update(false, NULL, 0);
		mutex_unlock(&model_lock);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		mutex_lock(&model_lock);
		resumed_ns = ktime_get_boot_ns();
		spin_lock(&sample_lock);
		for_each_possible_cpu(cpu) {
			per_cpu(thermal_cpus, cpu).valid = false;
			per_cpu(thermal_policies, cpu) = (struct thermal_policy) {};
		}
		watched_policies = 0;
		input.missing = true;
		if (users)
			WRITE_ONCE(started, true);
		WRITE_ONCE(suspended, false);
		if (started) {
			mod_delayed_work(system_freezable_wq, &thermal_sensor_work, 0);
			mod_delayed_work(system_freezable_wq, &thermal_work, 0);
		}
		spin_unlock(&sample_lock);
		mutex_unlock(&model_lock);
		pragmatica_resume_updates();
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block thermal_pm_nb = {
	.notifier_call = thermal_pm_event,
};

static int thermal_show(struct seq_file *m, void *unused)
{
	struct pragmatica_thermal_state s;
	unsigned int cpu;

	pragmatica_thermal_snapshot(&s);
	seq_printf(m, "updated_boot_ns=%llu ready=%u power_covered=%u overflow=%u\n",
		   s.updated_ns, s.ready, s.power_covered, s.overflow);
	seq_printf(m, "soc_mc=%d soc_uj=%llu soc_headroom_uj=%llu sensor_mc=%d sensor_fresh=%u\n",
		   s.soc_mc, s.soc_uj, s.soc_headroom_uj, s.soc_sensor_mc, s.soc_fresh);
	seq_printf(m, "chassis_mc=%d chassis_uj=%llu chassis_headroom_uj=%llu battery_mc=%d battery_available=%u\n",
		   s.chassis_mc, s.chassis_uj, s.chassis_headroom_uj,
		   s.battery_mc, s.battery_available);
	for_each_possible_cpu(cpu) {
		struct thermal_policy slot;

		spin_lock(&sample_lock);
		slot = per_cpu(thermal_policies, cpu);
		spin_unlock(&sample_lock);
		if (slot.sustainable_khz && slot.ceiling_khz == UINT_MAX)
			seq_printf(m, "policy_cpu=%u sustainable_khz=%u turbo_budget=live applied_khz=%u\n",
				   cpu, slot.sustainable_khz, slot.applied_khz);
		else if (slot.sustainable_khz)
			seq_printf(m, "policy_cpu=%u sustainable_khz=%u turbo_budget_khz=%u applied_khz=%u\n",
				   cpu, slot.sustainable_khz, slot.ceiling_khz, slot.applied_khz);
	}
	return 0;
}

static int thermal_open(struct inode *inode, struct file *file)
{
	return single_open(file, thermal_show, NULL);
}

static const struct file_operations thermal_fops = {
	.open = thermal_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static bool thermal_read_sensors(struct device_node *node, struct thermal_sensors *cfg)
{
	const char *name;
	int i;

	cfg->nr_zones = of_property_count_strings(node, "soc-thermal-zones");
	if (cfg->nr_zones == -EINVAL)
		cfg->nr_zones = 0;
	if (cfg->nr_zones < 0 || cfg->nr_zones > THERMAL_MAX_ZONES)
		return false;
	for (i = 0; i < cfg->nr_zones; i++)
		if (of_property_read_string_index(node, "soc-thermal-zones", i, &name) ||
		    strlcpy(cfg->zones[i], name, sizeof(cfg->zones[i])) >= sizeof(cfg->zones[i]))
			return false;
	if (!of_property_read_string(node, "battery-power-supply", &name) &&
	    strlcpy(cfg->battery, name, sizeof(cfg->battery)) >= sizeof(cfg->battery))
		return false;
	return true;
}

static int __init pragmatica_thermal_init(void)
{
	struct device_node *node;
	bool valid;
	int ret;

	node = of_find_compatible_node(NULL, NULL, "cadenza,pragmatica-thermal");
	if (!node)
		return 0;
	valid = of_device_is_available(node) && thermal_read_sensors(node, &sensors) &&
		pragmatica_params_read_dt(node);
	of_node_put(node);
	if (!valid)
		return 0;
	pragmatica_params_snapshot(&config, &config_generation);

	ret = register_cpu_notifier(&thermal_cpu_nb);
	if (ret)
		return ret;
	ret = register_pm_notifier(&thermal_pm_nb);
	if (ret) {
		unregister_cpu_notifier(&thermal_cpu_nb);
		return ret;
	}

	spin_lock(&sample_lock);
	configured = true;
	if (users && !suspended) {
		WRITE_ONCE(started, true);
		mod_delayed_work(system_freezable_wq, &thermal_sensor_work, 0);
		mod_delayed_work(system_freezable_wq, &thermal_work, 0);
	}
	spin_unlock(&sample_lock);
	debugfs_create_file("pragmatica_thermal", 0444, NULL, NULL, &thermal_fops);
	return 0;
}
late_initcall(pragmatica_thermal_init);
