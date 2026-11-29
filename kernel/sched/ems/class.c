/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/math64.h>
#include <linux/of.h>
#include "../sched.h"
#include "class.h"
#include "energy.h"

DEFINE_PER_CPU(unsigned int, ems_cpu_class_capacity[EMS_CLASS_COUNT]);

#define EMS_CALIBRATION_GROUPS 2
#define EMS_CALIBRATION_MAX_OPPS 32
#define EMS_CALIBRATION_MAX_KHZ 10000000U
#define EMS_CALIBRATION_MAX_INDEX 1000000U
#define EMS_CALIBRATION_ROW_CELLS 3

struct ems_calibration_row {
	unsigned int freq;
	u32 aggregate[EMS_CLASS_COUNT];
};

struct ems_calibration_group {
	cpumask_t cpus;
	unsigned int ref_freq, count;
	u32 index[EMS_CLASS_COUNT];
	struct ems_calibration_row rows[EMS_CALIBRATION_MAX_OPPS];
};

struct ems_calibration {
	u32 norm_freq, norm_index;
	struct ems_calibration_group groups[EMS_CALIBRATION_GROUPS];
	enum ems_split_status status;
};

/* Parsed once before secondary CPUs can accumulate class PELT history. */
static struct ems_calibration calibration __ro_after_init = {
	.status = EMS_SPLIT_DT_MISSING,
};

static bool ems_validate_calibration(const struct ems_calibration *data,
				      const struct cpumask *possible)
{
	cpumask_t covered;
	unsigned int i;
	bool have_reference = false;
	u64 denom;

	if (!data->norm_freq || data->norm_freq > EMS_CALIBRATION_MAX_KHZ ||
	    !data->norm_index || data->norm_index > EMS_CALIBRATION_MAX_INDEX)
		return false;
	denom = (u64)data->norm_freq * data->norm_index;
	cpumask_clear(&covered);
	for (i = 0; i < EMS_CALIBRATION_GROUPS; i++) {
		const struct ems_calibration_group *group = &data->groups[i];
		unsigned int class, row;
		u32 prev = 0;

		if (!group->ref_freq || group->ref_freq > EMS_CALIBRATION_MAX_KHZ ||
		    !group->count || group->count > EMS_CALIBRATION_MAX_OPPS ||
		    cpumask_empty(&group->cpus) ||
		    cpumask_weight(&group->cpus) > EMS_CALIBRATED_CORES ||
		    !cpumask_subset(&group->cpus, possible) ||
		    cpumask_intersects(&group->cpus, &covered))
			return false;
		cpumask_or(&covered, &covered, &group->cpus);

		for (class = 0; class < EMS_CLASS_COUNT; class++) {
			if (!group->index[class] || group->index[class] > EMS_CALIBRATION_MAX_INDEX ||
			    (u64)group->ref_freq * group->index[class] > denom)
				return false;
		}
		if (group->ref_freq == data->norm_freq && group->index[EMS_USS] == data->norm_index)
			have_reference = true;

		for (row = 0; row < group->count; row++) {
			const struct ems_calibration_row *opp = &group->rows[row];

			if (opp->freq <= prev || opp->freq > group->ref_freq ||
			    !opp->aggregate[EMS_USS] || !opp->aggregate[EMS_SSE])
				return false;
			for (class = 0; class < EMS_CLASS_COUNT; class++)
				if (!ems_calibrated_capacity(opp->freq, group->index[class], denom))
					return false;
			prev = opp->freq;
		}
		if (prev != group->ref_freq)
			return false;
	}
	return have_reference && cpumask_equal(&covered, possible);
}

static const struct ems_calibration_group *ems_calibration_for_group(const struct ems_group *group)
{
	unsigned int i;

	for (i = 0; i < EMS_CALIBRATION_GROUPS; i++)
		if (cpumask_equal(&group->possible_cpus, &calibration.groups[i].cpus))
			return &calibration.groups[i];
	return NULL;
}

static bool ems_decode_calibration_rows(const __be32 *cells, int bytes,
					struct ems_calibration_group *group)
{
	const int row_bytes = EMS_CALIBRATION_ROW_CELLS * sizeof(*cells);
	unsigned int i, count;

	if (!cells || bytes <= 0 || bytes % row_bytes)
		return false;
	count = bytes / row_bytes;
	if (count > EMS_CALIBRATION_MAX_OPPS)
		return false;

	for (i = 0; i < count; i++) {
		struct ems_calibration_row *row = &group->rows[i];

		row->freq = be32_to_cpup(cells++);
		row->aggregate[EMS_USS] = be32_to_cpup(cells++);
		row->aggregate[EMS_SSE] = be32_to_cpup(cells++);
	}
	group->count = count;
	return true;
}

static enum ems_split_status ems_calibrate_group(struct ems_group *group)
{
	const struct ems_calibration_group *config = ems_calibration_for_group(group);
	const struct ems_calibration_row *rows;
	u64 denom = (u64)calibration.norm_freq * calibration.norm_index;
	unsigned int i, count, cpu;
	enum ems_split_status status = EMS_SPLIT_READY;

	group->calibrated_opps = 0;
	group->split_failed_khz = 0;
	if (cpumask_weight(&group->possible_cpus) > EMS_CALIBRATED_CORES)
		return EMS_SPLIT_TOPOLOGY;

	if (!config)
		return EMS_SPLIT_TOPOLOGY;
	if (config->ref_freq != group->ref_freq)
		return EMS_SPLIT_REFERENCE;
	rows = config->rows;
	count = config->count;
	group->class_max[EMS_USS] = ems_calibrated_capacity(group->ref_freq,
							   config->index[EMS_USS], denom);
	group->class_max[EMS_SSE] = ems_calibrated_capacity(group->ref_freq,
							   config->index[EMS_SSE], denom);
	for_each_cpu(cpu, &group->possible_cpus)
		if (READ_ONCE(per_cpu(ems_cpu_class_capacity, cpu)[EMS_USS]) != group->class_max[EMS_USS] ||
		    READ_ONCE(per_cpu(ems_cpu_class_capacity, cpu)[EMS_SSE]) != group->class_max[EMS_SSE])
			return EMS_SPLIT_CPU_CLASS;

	for (i = 0; i < group->nr_opps; i++) {
		struct ems_opp *opp = &group->opps[i];
		const struct ems_calibration_row *row = rows;
		u64 legacy_total;
		u32 shared;
		enum ems_split_status issue;

		while (row < rows + count && row->freq < opp->freq)
			row++;
		if (row == rows + count || row->freq != opp->freq) {
			issue = EMS_SPLIT_MISSING_OPP;
			goto rejected;
		}
		if (!opp->capacity) {
			issue = EMS_SPLIT_UNMAPPED_OPP;
			goto rejected;
		}

		/*
		 * Only borrow the dimensionless legacy split. Apply it to
		 * the smaller measured class total so the estimated shared
		 * charge is independent of class and never greater than
		 * either aggregate. The remaining cost is a core proxy.
		 */
		legacy_total = (u64)opp->core_power + opp->shared_power;
		if (!legacy_total) {
			issue = EMS_SPLIT_LEGACY_COST;
			goto rejected;
		}
		shared = div64_u64((u64)min(row->aggregate[EMS_USS],
					   row->aggregate[EMS_SSE]) *
				   opp->shared_power, legacy_total);
		opp->class_shared_power = shared;
		opp->class_core_power[EMS_USS] = row->aggregate[EMS_USS] - shared;
		opp->class_core_power[EMS_SSE] = row->aggregate[EMS_SSE] - shared;
		opp->class_capacity[EMS_USS] = ems_calibrated_capacity(opp->freq,
								 config->index[EMS_USS], denom);
		opp->class_capacity[EMS_SSE] = ems_calibrated_capacity(opp->freq,
								 config->index[EMS_SSE], denom);
		if (!opp->class_capacity[EMS_USS] || !opp->class_capacity[EMS_SSE]) {
			issue = EMS_SPLIT_CAPACITY;
			goto rejected;
		}
		group->calibrated_opps++;
		continue;
rejected:
		if (status == EMS_SPLIT_READY) {
			status = issue;
			group->split_failed_khz = opp->freq;
		}
	}
	return status;
}

void ems_calibrate_model(struct ems_model *model)
{
	unsigned int i;

	for (i = 0; i < model->nr_groups; i++)
		model->groups[i].calibrated = false;
	model->split_failed_group = model->nr_groups;
	model->split_status = calibration.status;
	if (model->split_status != EMS_SPLIT_READY)
		goto fallback;
	if (model->nr_groups != EMS_CALIBRATION_GROUPS ||
	    model->groups[0].ref_freq == model->groups[1].ref_freq) {
		model->split_status = EMS_SPLIT_TOPOLOGY;
		goto fallback;
	}

	model->split_status = EMS_SPLIT_READY;
	for (i = 0; i < model->nr_groups; i++) {
		enum ems_split_status status = ems_calibrate_group(&model->groups[i]);

		if (status != EMS_SPLIT_READY && model->split_status == EMS_SPLIT_READY) {
			model->split_failed_group = i;
			model->split_status = status;
		}
	}
	if (model->split_status != EMS_SPLIT_READY)
		goto fallback;

	for (i = 0; i < model->nr_groups; i++)
		model->groups[i].calibrated = true;
	return;

fallback:
	pr_info("EMS: using legacy model, split calibration unavailable; see ems/model\n");
}

static bool __init ems_read_calibration_group(struct device_node *node,
					      struct ems_calibration_group *group)
{
	const char *cpus;
	const __be32 *cells;
	int bytes = 0;

	if (of_property_count_u32_elems(node, "reference-khz") != 1 ||
	    of_property_read_u32(node, "reference-khz", &group->ref_freq) ||
	    of_property_count_u32_elems(node, "capacity-indices") != EMS_CLASS_COUNT ||
	    of_property_read_u32_array(node, "capacity-indices", group->index, EMS_CLASS_COUNT) ||
	    of_property_read_string(node, "cpus", &cpus) || cpulist_parse(cpus, &group->cpus))
		return false;

	cells = of_get_property(node, "opp-aggregates", &bytes);
	return ems_decode_calibration_rows(cells, bytes, group);
}

void __init ems_init_cpu_classes(void)
{
	struct device_node *node;
	unsigned int i;
	u64 denom;

	node = of_find_node_by_path("/cpus/ems/calibration");
	if (!node)
		return;
	if (!of_device_is_available(node))
		goto put_node;

	calibration.status = EMS_SPLIT_DT_INVALID;
	if (of_get_available_child_count(node) != EMS_CALIBRATION_GROUPS ||
	    of_property_count_u32_elems(node, "normalization-khz") != 1 ||
	    of_property_read_u32(node, "normalization-khz", &calibration.norm_freq) ||
	    of_property_count_u32_elems(node, "normalization-index") != 1 ||
	    of_property_read_u32(node, "normalization-index", &calibration.norm_index))
		goto put_node;

	for (i = 0; i < EMS_CALIBRATION_GROUPS; i++) {
		struct device_node *child;
		char name[20];
		bool valid;

		snprintf(name, sizeof(name), "coregroup%u", i);
		child = of_get_child_by_name(node, name);
		if (!child)
			goto put_node;
		valid = of_device_is_available(child) &&
			ems_read_calibration_group(child, &calibration.groups[i]);
		of_node_put(child);
		if (!valid)
			goto put_node;
	}
	if (!ems_validate_calibration(&calibration, cpu_possible_mask))
		goto put_node;

	/* Install all fixed-reference scales together; model admission is later. */
	denom = (u64)calibration.norm_freq * calibration.norm_index;
	for (i = 0; i < EMS_CALIBRATION_GROUPS; i++) {
		const struct ems_calibration_group *group = &calibration.groups[i];
		unsigned int cpu, class;

		for_each_cpu(cpu, &group->cpus)
			for (class = 0; class < EMS_CLASS_COUNT; class++)
				WRITE_ONCE(per_cpu(ems_cpu_class_capacity, cpu)[class],
					   ems_calibrated_capacity(group->ref_freq,
								   group->index[class], denom));
	}
	calibration.status = EMS_SPLIT_READY;
put_node:
	of_node_put(node);
}
