/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/math64.h>
#include <linux/of.h>
#include "../sched.h"
#include "class.h"
#include "energy.h"

DEFINE_PER_CPU(unsigned int, ems_cpu_class_capacity[EMS_CLASS_COUNT]);

void ems_init_cpu_class(unsigned int cpu, const struct device_node *node)
{
	unsigned int ref, uss, sse;

	if (!node)
		return;

	/* CPU type comes from the same topology DT as the legacy energy model. */
	if (of_device_is_compatible(node, "arm,ananke")) {
		ref = EMS_A55_REFERENCE_KHZ;
		uss = EMS_A55_USS_INDEX;
		sse = EMS_A55_SSE_INDEX;
	} else if (of_device_is_compatible(node, "arm,meerkat")) {
		ref = EMS_M3_REFERENCE_KHZ;
		uss = EMS_M3_USS_INDEX;
		sse = EMS_M3_SSE_INDEX;
	} else {
		return;
	}

	WRITE_ONCE(per_cpu(ems_cpu_class_capacity, cpu)[EMS_USS],
		   ems_calibrated_capacity(ref, uss));
	WRITE_ONCE(per_cpu(ems_cpu_class_capacity, cpu)[EMS_SSE],
		   ems_calibrated_capacity(ref, sse));
}

/* Median paired battery deltas and A55 interpolants from the offline CSV.
 * Values constrain a single-worker aggregate, in microwatt-derived units.
 */
struct ems_calibration_row {
	unsigned int freq;
	u32 aggregate[EMS_CLASS_COUNT];
};

static const struct ems_calibration_row a55_rows[] = {
	{ 455000, { 13602, 14424 } },
	{ 598000, { 20514, 15709 } },
	{ 715000, { 26170, 16761 } },
	{ 832000, { 32466, 26618 } },
	{ 949000, { 38762, 36476 } },
	{ 1053000, { 44358, 45238 } },
	{ 1248000, { 54852, 61668 } },
	{ 1456000, { 85685, 85703 } },
	{ 1690000, { 120374, 112743 } },
	{ 1794000, { 135790, 124761 } },
};

static const struct ems_calibration_row m3_rows[] = {
	{ 650000, { 149212, 135774 } },
	{ 741000, { 173909, 164487 } },
	{ 858000, { 198921, 182741 } },
	{ 962000, { 223534, 219853 } },
	{ 1066000, { 262836, 238274 } },
	{ 1170000, { 288172, 272614 } },
	{ 1261000, { 325092, 322803 } },
	{ 1469000, { 444248, 434733 } },
	{ 1586000, { 591734, 562484 } },
	{ 1690000, { 637659, 593552 } },
	{ 1794000, { 709755, 678239 } },
	{ 1924000, { 871537, 848037 } },
	{ 2002000, { 937696, 921164 } },
	{ 2106000, { 1152785, 1073129 } },
	{ 2314000, { 1487012, 1396434 } },
	{ 2496000, { 1852867, 1852489 } },
	{ 2652000, { 2441925, 2325536 } },
	{ 2704000, { 2664991, 2522351 } },
};

static int ems_calibrate_group(struct ems_group *group)
{
	const struct ems_calibration_row *rows;
	unsigned int uss, sse, i, count, cpu;
	unsigned int legacy = group->core.cap_states[group->core.nr_cap_states - 1].cap;

	if (cpumask_weight(&group->possible_cpus) > EMS_CALIBRATED_CORES)
		return -EINVAL;

	if (group->ref_freq == EMS_A55_REFERENCE_KHZ && legacy == 198) {
		rows = a55_rows;
		count = ARRAY_SIZE(a55_rows);
		uss = EMS_A55_USS_INDEX;
		sse = EMS_A55_SSE_INDEX;
	} else if (group->ref_freq == EMS_M3_REFERENCE_KHZ && legacy == 1024) {
		rows = m3_rows;
		count = ARRAY_SIZE(m3_rows);
		uss = EMS_M3_USS_INDEX;
		sse = EMS_M3_SSE_INDEX;
	} else {
		return -ENODEV;
	}

	group->class_max[EMS_USS] = ems_calibrated_capacity(group->ref_freq, uss);
	group->class_max[EMS_SSE] = ems_calibrated_capacity(group->ref_freq, sse);
	for_each_cpu(cpu, &group->possible_cpus)
		if (READ_ONCE(per_cpu(ems_cpu_class_capacity, cpu)[EMS_USS]) != group->class_max[EMS_USS] ||
		    READ_ONCE(per_cpu(ems_cpu_class_capacity, cpu)[EMS_SSE]) != group->class_max[EMS_SSE])
			return -ENODEV;

	for (i = 0; i < group->nr_opps; i++) {
		struct ems_opp *opp = &group->opps[i];
		const struct ems_calibration_row *row = rows;
		u64 legacy_total;
		u32 shared;

		while (row < rows + count && row->freq < opp->freq)
			row++;
		if (row == rows + count || row->freq != opp->freq || !opp->capacity)
			return -ENODATA;

		/*
		 * Only borrow the dimensionless legacy split. Apply it to
		 * the smaller measured class total so the estimated shared
		 * charge is independent of class and never greater than
		 * either aggregate. The remaining cost is a core proxy.
		 */
		legacy_total = (u64)opp->core_power + opp->shared_power;
		if (!legacy_total)
			return -EINVAL;
		shared = div64_u64((u64)min(row->aggregate[EMS_USS],
					   row->aggregate[EMS_SSE]) *
				   opp->shared_power, legacy_total);
		opp->class_shared_power = shared;
		opp->class_core_power[EMS_USS] = row->aggregate[EMS_USS] - shared;
		opp->class_core_power[EMS_SSE] = row->aggregate[EMS_SSE] - shared;
		opp->class_capacity[EMS_USS] = ems_calibrated_capacity(opp->freq, uss);
		opp->class_capacity[EMS_SSE] = ems_calibrated_capacity(opp->freq, sse);
		if (!opp->class_capacity[EMS_USS] || !opp->class_capacity[EMS_SSE])
			return -EINVAL;
	}
	return 0;
}

void ems_calibrate_model(struct ems_model *model)
{
	unsigned int i;
	int ret = -ENODEV;

	if (model->nr_groups == 2 &&
	    model->groups[0].ref_freq != model->groups[1].ref_freq) {
		for (i = 0; i < model->nr_groups; i++) {
			ret = ems_calibrate_group(&model->groups[i]);
			if (ret)
				break;
		}
	}
	if (ret) {
		pr_info("EMS: using legacy model, split calibration unavailable (%d)\n", ret);
		return;
	}

	for (i = 0; i < model->nr_groups; i++)
		model->groups[i].calibrated = true;
}
