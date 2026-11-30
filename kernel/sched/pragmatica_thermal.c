// SPDX-License-Identifier: GPL-2.0
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/debugfs.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/pragmatica.h>
#include <linux/seq_file.h>
#include <linux/suspend.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#include "cpufreq_pragmatica.h"
#include "pragmatica_thermal.h"

#define THERMAL_MAX_UJ		(1ULL << 40)
#define THERMAL_MAX_G		20000
#define THERMAL_MAX_CAP		1000000
#define THERMAL_SENSOR_AGE	(6ULL * NSEC_PER_SEC)
#define THERMAL_MAX_ZONES	8
#define THERMAL_STEP_MS		1000
#define THERMAL_MAX_STEPS	16
#define THERMAL_RELAX_SHIFT	16

struct thermal_config {
	u32 soc_cap, chassis_cap;
	u32 soc_g, soc_slope, ambient_g;
	u32 ambient_mc, soc_limit_mc, chassis_limit_mc;
	char zones[THERMAL_MAX_ZONES][THERMAL_NAME_LENGTH];
	char battery[32];
	int nr_zones;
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

struct thermal_policy {
	u64 updated_us;
	unsigned int applied_khz;
};

static struct thermal_config config;
static struct thermal_heat heat;
static struct thermal_input input;
static struct pragmatica_thermal_state state;
static DEFINE_PER_CPU(struct thermal_cpu, thermal_cpus);
static DEFINE_PER_CPU(struct thermal_policy, thermal_policies);
static DEFINE_SPINLOCK(sample_lock);
static DEFINE_MUTEX(model_lock);
static unsigned int users;
static bool configured, started, suspended;
static u64 last_model_ns, resumed_ns, coverage_gap_ns, soc_feedback_ns;

static u64 thermal_relax(u64 energy, u32 g, u64 elapsed_ms, u64 cap)
{
	u64 rate = (u64)g * min_t(u64, elapsed_ms, U32_MAX);
	u64 weight = div64_u64(rate << THERMAL_RELAX_SHIFT,
			       rate + cap * MSEC_PER_SEC);

	return (energy * weight) >> THERMAL_RELAX_SHIFT;
}

static void thermal_exchange(const struct thermal_config *cfg, struct thermal_heat *h,
			     u64 elapsed_ms)
{
	u64 soc_mc = div_u64(h->soc, cfg->soc_cap);
	u64 chassis_mc = div_u64(h->chassis, cfg->chassis_cap);
	u64 eq_cap = div_u64((u64)cfg->soc_cap * cfg->chassis_cap,
			     cfg->soc_cap + cfg->chassis_cap);
	u32 conductance = min_t(u64, THERMAL_MAX_G, cfg->soc_g +
			       div_u64(max(soc_mc, chassis_mc) * cfg->soc_slope, 1000));
	u64 *hot = &h->soc, *cold = &h->chassis;
	u64 delta, moved;

	if (soc_mc < chassis_mc) {
		swap(soc_mc, chassis_mc);
		swap(hot, cold);
	}
	delta = (soc_mc - chassis_mc) * eq_cap;
	moved = thermal_relax(delta, conductance, elapsed_ms, eq_cap);
	moved = min3(moved, *hot, THERMAL_MAX_UJ - *cold);
	*hot -= moved;
	*cold += moved;

	h->chassis -= thermal_relax(h->chassis, cfg->ambient_g, elapsed_ms,
				    cfg->chassis_cap);
}

static void thermal_cool(const struct thermal_config *cfg, struct thermal_heat *h,
			 u64 elapsed_ms)
{
	unsigned int count = min_t(u64, THERMAL_MAX_STEPS,
				   elapsed_ms / THERMAL_STEP_MS + 1);
	u64 step = div_u64(elapsed_ms, count);

	while (--count) {
		thermal_exchange(cfg, h, step);
		elapsed_ms -= step;
	}
	thermal_exchange(cfg, h, elapsed_ms);
}

static u64 thermal_add(u64 a, u64 b, bool *overflow)
{
	if (b > THERMAL_MAX_UJ - a) {
		*overflow = true;
		return THERMAL_MAX_UJ;
	}

	return a + b;
}

static void thermal_integrate(const struct thermal_config *cfg, struct thermal_heat *h,
			      u64 elapsed_ms, const struct thermal_input *in)
{
	u64 before = elapsed_ms / 2;

	thermal_cool(cfg, h, before);
	h->soc = thermal_add(h->soc, in->uj, &h->overflow);
	h->overflow |= in->overflow;
	thermal_cool(cfg, h, elapsed_ms - before);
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

static void thermal_sample_policy(struct cpufreq_policy *policy, unsigned int applied)
{
	unsigned int first = cpumask_first(policy->related_cpus), cpu;
	struct pragmatica_domain domain;
	struct pragmatica_opp opp;
	struct thermal_policy *slot;
	u64 now = ktime_to_us(ktime_get()), elapsed, shared = 0;
	unsigned int core = 0;
	bool covered;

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

		if (!pragmatica_read_activity(cpu, &activity)) {
			sample->valid = false;
			input.missing = true;
			continue;
		}
		if (elapsed) {
			if (!sample->valid ||
			    !thermal_active_delta(&sample->last, &activity, &busy)) {
				input.missing = true;
				busy = sample->valid ? elapsed : 0;
			}
			if (covered) {
				busy = min(busy, elapsed);
				thermal_account_power(&input, core, busy);
				/* Bound the union of busy intervals without assuming overlap. */
				shared = min(shared + busy, elapsed);
			}
		}
		sample->last = activity;
		sample->valid = true;
	}
	if (covered)
		thermal_account_power(&input, opp.shared, shared);
	else if (elapsed)
		input.missing = true;

	slot->updated_us = now;
	slot->applied_khz = applied;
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
			spin_unlock(&sample_lock);
			found = true;
		}
		cpufreq_cpu_put(policy);
	}
	put_online_cpus();
	return found;
}

static bool thermal_soc_sample(u64 now, int *soc, u64 *sample_ns)
{
#if IS_REACHABLE(CONFIG_THERMAL)
	bool valid = false;
	int i;

	for (i = 0; i < config.nr_zones; i++) {
		int temp;
		u64 time;

		if (thermal_zone_read_cached(config.zones[i], &temp, &time) ||
		    time < resumed_ns || time > now || now - time > THERMAL_SENSOR_AGE ||
		    temp < -40000 || temp > 150000)
			continue;

		if (!valid || temp > *soc || (temp == *soc && time > *sample_ns)) {
			*soc = temp;
			*sample_ns = time;
		}
		valid = true;
	}
	return valid;
#else
	return false;
#endif
}

static bool thermal_battery_sample(int *battery_mc)
{
#if IS_REACHABLE(CONFIG_POWER_SUPPLY)
	union power_supply_propval value;
	struct power_supply *battery;
	int ret;

	if (!config.battery[0])
		return false;
	battery = power_supply_get_by_name(config.battery);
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

static void thermal_update(bool read_sensors)
{
	struct thermal_input pending;
	u64 now, elapsed_ms, soc_sample_ns = 0;
	bool found = thermal_collect();
	bool soc_fresh, battery_available;
	int soc = 0, battery = 0;

	spin_lock(&sample_lock);
	pending = input;
	input = (struct thermal_input) { .rem = pending.rem };
	spin_unlock(&sample_lock);

	now = ktime_get_boot_ns();
	elapsed_ms = last_model_ns ? div_u64(now - last_model_ns, NSEC_PER_MSEC) : 0;
	thermal_integrate(&config, &heat, elapsed_ms, &pending);
	last_model_ns = last_model_ns ? last_model_ns + elapsed_ms * NSEC_PER_MSEC : now;
	if (pending.missing || !found || !read_sensors)
		coverage_gap_ns = now;

	soc_fresh = read_sensors && thermal_soc_sample(now, &soc, &soc_sample_ns);
	battery_available = read_sensors && thermal_battery_sample(&battery);
	if (soc_fresh && soc_sample_ns > soc_feedback_ns) {
		heat.soc = max(heat.soc, thermal_at_temp(config.soc_cap, config.ambient_mc, soc));
		soc_feedback_ns = soc_sample_ns;
	}
	if (battery_available)
		heat.chassis = max(heat.chassis, thermal_at_temp(config.chassis_cap,
								config.ambient_mc, battery));

	state = (struct pragmatica_thermal_state) {
		.updated_ns = now,
		.soc_sample_ns = soc_sample_ns,
		.soc_uj = heat.soc,
		.chassis_uj = heat.chassis,
		.soc_mc = min_t(u64, INT_MAX, config.ambient_mc + div_u64(heat.soc, config.soc_cap)),
		.chassis_mc = min_t(u64, INT_MAX,
				    config.ambient_mc + div_u64(heat.chassis, config.chassis_cap)),
		.soc_sensor_mc = soc,
		.battery_mc = battery,
		.soc_fresh = soc_fresh,
		.battery_available = battery_available,
		.power_covered = found && !pending.missing && elapsed_ms,
		.overflow = heat.overflow,
	};

	state.ready = state.power_covered && soc_fresh && soc_sample_ns >= coverage_gap_ns &&
		      battery_available && !heat.overflow;
	if (state.ready) {
		state.soc_headroom_uj = thermal_headroom(heat.soc,
			thermal_at_temp(config.soc_cap, config.ambient_mc, config.soc_limit_mc));
		state.chassis_headroom_uj = thermal_headroom(heat.chassis,
			thermal_at_temp(config.chassis_cap, config.ambient_mc, config.chassis_limit_mc));
	}
}

static void thermal_workfn(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(thermal_work, thermal_workfn);

static void thermal_workfn(struct work_struct *work)
{
	mutex_lock(&model_lock);
	if (!READ_ONCE(suspended))
		thermal_update(true);
	mutex_unlock(&model_lock);

	spin_lock(&sample_lock);
	if (!suspended)
		queue_delayed_work(system_freezable_wq, &thermal_work, users ? HZ : 5 * HZ);
	spin_unlock(&sample_lock);
}

void pragmatica_thermal_start(void)
{
	spin_lock(&sample_lock);
	users++;
	if (configured && !suspended) {
		WRITE_ONCE(started, true);
		mod_delayed_work(system_freezable_wq, &thermal_work, 0);
	}
	spin_unlock(&sample_lock);
}

void pragmatica_thermal_stop(void)
{
	spin_lock(&sample_lock);
	users--;
	spin_unlock(&sample_lock);
}

void pragmatica_thermal_snapshot(struct pragmatica_thermal_state *snapshot)
{
	u64 now;

	mutex_lock(&model_lock);
	*snapshot = state;
	now = ktime_get_boot_ns();
	if (now - state.soc_sample_ns > THERMAL_SENSOR_AGE)
		snapshot->soc_fresh = false;
	if (now - state.updated_ns > THERMAL_SENSOR_AGE)
		snapshot->battery_available = snapshot->power_covered = false;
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
		if (started)
			input.missing = true;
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
		spin_unlock(&sample_lock);
		cancel_delayed_work_sync(&thermal_work);
		mutex_lock(&model_lock);
		if (READ_ONCE(started))
			thermal_update(false);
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
			per_cpu(thermal_policies, cpu).updated_us = 0;
		}
		input.missing = true;
		if (users)
			WRITE_ONCE(started, true);
		WRITE_ONCE(suspended, false);
		if (started)
			mod_delayed_work(system_freezable_wq, &thermal_work, 0);
		spin_unlock(&sample_lock);
		mutex_unlock(&model_lock);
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

	pragmatica_thermal_snapshot(&s);
	seq_printf(m, "updated_boot_ns=%llu ready=%u power_covered=%u overflow=%u\n",
		   s.updated_ns, s.ready, s.power_covered, s.overflow);
	seq_printf(m, "soc_mc=%d soc_uj=%llu soc_headroom_uj=%llu sensor_mc=%d sensor_fresh=%u\n",
		   s.soc_mc, s.soc_uj, s.soc_headroom_uj, s.soc_sensor_mc, s.soc_fresh);
	seq_printf(m, "chassis_mc=%d chassis_uj=%llu chassis_headroom_uj=%llu battery_mc=%d battery_available=%u\n",
		   s.chassis_mc, s.chassis_uj, s.chassis_headroom_uj,
		   s.battery_mc, s.battery_available);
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

static bool thermal_read_config(struct device_node *node, struct thermal_config *cfg)
{
	const char *name;
	int i;

	if (of_property_read_u32(node, "soc-capacity-mj-per-k", &cfg->soc_cap) ||
	    of_property_read_u32(node, "chassis-capacity-mj-per-k", &cfg->chassis_cap) ||
	    of_property_read_u32(node, "soc-chassis-mw-per-k", &cfg->soc_g) ||
	    of_property_read_u32(node, "chassis-ambient-mw-per-k", &cfg->ambient_g) ||
	    of_property_read_u32(node, "ambient-millicelsius", &cfg->ambient_mc) ||
	    of_property_read_u32(node, "soc-limit-millicelsius", &cfg->soc_limit_mc) ||
	    of_property_read_u32(node, "chassis-limit-millicelsius", &cfg->chassis_limit_mc))
		return false;

	of_property_read_u32(node, "soc-chassis-slope-mw-per-k2", &cfg->soc_slope);
	if (cfg->soc_cap < 100 || cfg->soc_cap > cfg->chassis_cap ||
	    cfg->chassis_cap > THERMAL_MAX_CAP ||
	    !cfg->soc_g || cfg->soc_g > THERMAL_MAX_G || cfg->soc_slope > THERMAL_MAX_G ||
	    !cfg->ambient_g || cfg->ambient_g > THERMAL_MAX_G ||
	    cfg->ambient_mc >= cfg->soc_limit_mc || cfg->soc_limit_mc > 150000 ||
	    cfg->ambient_mc >= cfg->chassis_limit_mc || cfg->chassis_limit_mc > 150000)
		return false;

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
	valid = of_device_is_available(node) && thermal_read_config(node, &config);
	of_node_put(node);
	if (!valid)
		return 0;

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
		mod_delayed_work(system_freezable_wq, &thermal_work, 0);
	}
	spin_unlock(&sample_lock);
	debugfs_create_file("pragmatica_thermal", 0444, NULL, NULL, &thermal_fops);
	return 0;
}
late_initcall(pragmatica_thermal_init);
