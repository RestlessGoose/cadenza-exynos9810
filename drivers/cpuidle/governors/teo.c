// SPDX-License-Identifier: GPL-2.0
/*
 * Timer events oriented (TEO) cpuidle governor
 *
 * Adapted for Linux 4.9 (microsecond cpuidle units, zero-argument
 * tick_nohz_get_sleep_length(), and select() without stop_tick).
 */

#include <linux/cpuidle.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/pm_qos.h>
#include <linux/tick.h>

#define PULSE		1024
#define DECAY_SHIFT	3

/**
 * struct teo_bin - Per-idle-state timer hit / non-timer intercept counters.
 * @hits: Weighted count of sleeps matching the timer-predicted idle state.
 * @intercepts: Weighted count of sleeps cut short by non-timer wakeups.
 */
struct teo_bin {
	unsigned int hits;
	unsigned int intercepts;
};

/**
 * struct teo_cpu - Per-CPU data used by the TEO cpuidle governor.
 * @sleep_length_us: Next timer event distance sampled during teo_select().
 * @state_bins: Decayed hit and intercept bins indexed by cpuidle state.
 * @total: Decayed total weighted wakeup count.
 * @last_state_idx: Actual entered state index from teo_reflect().
 * @needs_update: Whether teo_select() must consume the last sleep outcome.
 */
struct teo_cpu {
	s64 sleep_length_us;
	struct teo_bin state_bins[CPUIDLE_STATE_MAX];
	unsigned int total;
	int last_state_idx;
	bool needs_update;
};

static DEFINE_PER_CPU(struct teo_cpu, teo_cpus);

/**
 * teo_update - Update hit/intercept bins from the previous idle cycle.
 * @drv: cpuidle driver containing idle states.
 * @dev: target CPU cpuidle device.
 */
static void teo_update(struct cpuidle_driver *drv, struct cpuidle_device *dev)
{
	struct teo_cpu *cpu_data = this_cpu_ptr(&teo_cpus);
	int last_idx = cpu_data->last_state_idx;
	int measured_us = cpuidle_get_last_residency(dev);
	unsigned int sleep_us;
	int idx_timer = 0;
	int idx_hit = 0;
	int i;

	if (measured_us < 0)
		measured_us = 0;

	if (last_idx >= 0 && last_idx < drv->state_count) {
		unsigned int lat = drv->states[last_idx].exit_latency;

		if ((unsigned int)measured_us >= 2 * lat)
			measured_us -= lat;
		else
			measured_us /= 2;
	}

	/*
	 * Decay all counters with a bit shift (no divisions). Use the actual
	 * entered state recorded by teo_reflect(), so UCC downgrades (C2->WFI)
	 * are accounted against the residency that actually occurred.
	 */
	for (i = 0; i < drv->state_count; i++) {
		struct teo_bin *bin = &cpu_data->state_bins[i];

		bin->hits -= bin->hits >> DECAY_SHIFT;
		bin->intercepts -= bin->intercepts >> DECAY_SHIFT;
	}
	cpu_data->total -= cpu_data->total >> DECAY_SHIFT;

	sleep_us = cpu_data->sleep_length_us > 0 ?
		   (unsigned int)min_t(s64, cpu_data->sleep_length_us, UINT_MAX) : 0;

	for (i = 1; i < drv->state_count; i++) {
		unsigned int target = drv->states[i].target_residency;

		if (target <= sleep_us)
			idx_timer = i;
		if (target <= (unsigned int)measured_us)
			idx_hit = i;
	}

	if (idx_hit >= idx_timer)
		cpu_data->state_bins[idx_timer].hits += PULSE;
	else
		cpu_data->state_bins[idx_hit].intercepts += PULSE;

	cpu_data->total += PULSE;
}

/**
 * teo_select - Select the next idle state for a CPU.
 * @drv: cpuidle driver containing idle states.
 * @dev: target CPU cpuidle device.
 */
static int teo_select(struct cpuidle_driver *drv, struct cpuidle_device *dev)
{
	struct teo_cpu *cpu_data = this_cpu_ptr(&teo_cpus);
	int latency_req = pm_qos_request(PM_QOS_CPU_DMA_LATENCY);
	unsigned int intercept_sum = 0;
	unsigned int hit_sum = 0;
	unsigned int span = 0;
	s64 sleep_length_us;
	int idx0 = -1;
	int idx = -1;
	int i;

	if (cpu_data->needs_update) {
		teo_update(drv, dev);
		cpu_data->needs_update = false;
	}

	if (unlikely(latency_req <= 0) || drv->state_count <= 1) {
		cpu_data->sleep_length_us = 0;
		cpu_data->last_state_idx = 0;
		return 0;
	}

	sleep_length_us = ktime_to_us(tick_nohz_get_sleep_length());
	cpu_data->sleep_length_us = sleep_length_us;
	if (sleep_length_us <= 0) {
		cpu_data->last_state_idx = 0;
		return 0;
	}

	for (i = CPUIDLE_DRIVER_STATE_START; i < drv->state_count; i++) {
		struct cpuidle_state *s = &drv->states[i];

		if (s->disabled || dev->states_usage[i].disable)
			continue;

		if (idx0 < 0)
			idx0 = i;

		if (s->target_residency > sleep_length_us)
			continue;
		if (s->exit_latency > (unsigned int)latency_req)
			continue;

		idx = i;
	}

	if (idx0 < 0)
		idx0 = 0;
	if (idx <= idx0) {
		cpu_data->last_state_idx = idx0;
		return idx0;
	}

	for (i = 0; i < drv->state_count; i++) {
		struct teo_bin *bin = &cpu_data->state_bins[i];

		if (i < idx)
			intercept_sum += bin->intercepts;
		else
			hit_sum += bin->hits + bin->intercepts;
	}

	if (intercept_sum > hit_sum) {
		for (i = idx - 1; i >= idx0; i--) {
			struct cpuidle_state *s = &drv->states[i];

			span += cpu_data->state_bins[i].intercepts;
			if (!s->disabled && !dev->states_usage[i].disable)
				idx = i;
			if (2 * span >= intercept_sum)
				break;
		}
	}

	cpu_data->last_state_idx = idx;
	return idx;
}

/**
 * teo_reflect - Record the actual state entered for the next teo_update().
 * @dev: target CPU cpuidle device.
 * @state: entered idle state index.
 */
static void teo_reflect(struct cpuidle_device *dev, int state)
{
	struct teo_cpu *cpu_data = this_cpu_ptr(&teo_cpus);

	cpu_data->last_state_idx = state;
	cpu_data->needs_update = true;
}

/**
 * teo_enable_device - Initialize per-CPU state for TEO.
 * @drv: cpuidle driver.
 * @dev: target CPU cpuidle device.
 */
static int teo_enable_device(struct cpuidle_driver *drv,
			     struct cpuidle_device *dev)
{
	memset(per_cpu_ptr(&teo_cpus, dev->cpu), 0, sizeof(struct teo_cpu));
	return 0;
}

static struct cpuidle_governor teo_governor = {
	.name =		"teo",
	/* Cadenza default boot governor (above menu's rating of 20). */
	.rating =	21,
	.enable =	teo_enable_device,
	.select =	teo_select,
	.reflect =	teo_reflect,
	.owner =	THIS_MODULE,
};

static int __init init_teo(void)
{
	return cpuidle_register_governor(&teo_governor);
}

postcore_initcall(init_teo);
