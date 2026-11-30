// SPDX-License-Identifier: GPL-2.0
#include <linux/cpufreq.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>

#include "pragmatica_config.h"
#include "pragmatica_thermal.h"

#define PRAGMATICA_DEFAULT(field, name, dt, def, lo, hi, required) .field = def,
struct pragmatica_params pragmatica_params = {
	PRAGMATICA_PARAMS(PRAGMATICA_DEFAULT)
};
#undef PRAGMATICA_DEFAULT

static DEFINE_MUTEX(params_lock);
static unsigned int params_generation;
static bool thermal_params_valid;

static bool pragmatica_params_valid(const struct pragmatica_params *p, bool thermal)
{
	if (p->sensor_age_ms < p->sample_ms || p->lease_ms < p->sample_ms ||
	    p->turbo_pct + p->recovery_pct > 100)
		return false;

	return !thermal || (p->soc_cap <= p->chassis_cap &&
			    p->ambient_mc < p->soc_limit_mc &&
			    p->ambient_mc < p->chassis_limit_mc);
}

void pragmatica_params_snapshot(struct pragmatica_params *params, unsigned int *generation)
{
	mutex_lock(&params_lock);
	*params = pragmatica_params;
	*generation = params_generation;
	mutex_unlock(&params_lock);
}

bool pragmatica_params_read_dt(struct device_node *node)
{
	struct pragmatica_params parsed;
	unsigned int generation;

	pragmatica_params_snapshot(&parsed, &generation);
#define PRAGMATICA_READ(field, name, dt, def, lo, hi, required)			\
	do {									\
		if (of_find_property(node, dt, NULL)) {				\
			if (of_property_count_u32_elems(node, dt) != 1 ||		\
			    of_property_read_u32(node, dt, &parsed.field) ||	\
			    parsed.field < (lo) || parsed.field > (hi))		\
				return false;					\
		} else if (required) {						\
			return false;						\
		}								\
	} while (0);
	PRAGMATICA_PARAMS(PRAGMATICA_READ)
#undef PRAGMATICA_READ
	if (!pragmatica_params_valid(&parsed, true))
		return false;

	mutex_lock(&params_lock);
#define PRAGMATICA_PUBLISH(field, name, dt, def, lo, hi, required) \
	WRITE_ONCE(pragmatica_params.field, parsed.field);
	PRAGMATICA_PARAMS(PRAGMATICA_PUBLISH)
#undef PRAGMATICA_PUBLISH
	thermal_params_valid = true;
	params_generation++;
	mutex_unlock(&params_lock);
	return true;
}

static ssize_t pragmatica_param_store(const char *buf, size_t count, size_t pos,
				      u32 lower, u32 upper)
{
	struct pragmatica_params next;
	u32 *slot = (u32 *)((char *)&pragmatica_params + pos);
	u32 value;
	int ret;

	ret = kstrtou32(buf, 10, &value);
	if (ret)
		return ret;
	if (value < lower || value > upper)
		return -ERANGE;

	mutex_lock(&params_lock);
	if (value == *slot)
		goto unchanged;
	next = pragmatica_params;
	*(u32 *)((char *)&next + pos) = value;
	if (!pragmatica_params_valid(&next, thermal_params_valid)) {
		mutex_unlock(&params_lock);
		return -EINVAL;
	}
	WRITE_ONCE(*slot, value);
	params_generation++;
	mutex_unlock(&params_lock);

	pragmatica_thermal_params_changed();
	return count;
unchanged:
	mutex_unlock(&params_lock);
	return count;
}

#define PRAGMATICA_ATTR(field, name, dt, def, lo, hi, required)			\
static ssize_t name##_show(struct gov_attr_set *attrs, char *buf)			\
{										\
	return sprintf(buf, "%u\n", READ_ONCE(pragmatica_params.field));		\
}										\
static ssize_t name##_store(struct gov_attr_set *attrs, const char *buf, size_t n)	\
{										\
	return pragmatica_param_store(buf, n, offsetof(struct pragmatica_params, field), lo, hi); \
}										\
static struct governor_attr name##_attr = __ATTR_RW(name);
PRAGMATICA_PARAMS(PRAGMATICA_ATTR)
#undef PRAGMATICA_ATTR

#define PRAGMATICA_ATTR_PTR(field, name, dt, def, lo, hi, required) &name##_attr.attr,
static struct attribute *pragmatica_attrs[] = {
	PRAGMATICA_PARAMS(PRAGMATICA_ATTR_PTR)
	NULL,
};
#undef PRAGMATICA_ATTR_PTR

unsigned int pragmatica_policy_energy_weight(struct cpufreq_policy *policy)
{
	struct device_node *node;
	cpumask_var_t cpus;
	unsigned int weight = 100;

	if (!zalloc_cpumask_var(&cpus, GFP_KERNEL))
		return weight;

	for_each_node_by_type(node, "cpufreq-domain") {
		const char *siblings;
		u32 value;

		if (!of_device_is_available(node) ||
		    of_property_read_string(node, "sibling-cpus", &siblings) ||
		    cpulist_parse(siblings, cpus) ||
		    !cpumask_equal(cpus, policy->related_cpus))
			continue;
		if (of_property_count_u32_elems(node, "cadenza,pragmatica-energy-weight-pct") == 1 &&
		    !of_property_read_u32(node, "cadenza,pragmatica-energy-weight-pct", &value) &&
		    value <= 100)
			weight = value;
		of_node_put(node);
		break;
	}
	free_cpumask_var(cpus);
	return weight;
}

struct pragmatica_attr_set {
	struct gov_attr_set attrs;
	unsigned int energy_weight;
};

static struct pragmatica_attr_set *pragmatica_attr_set(struct gov_attr_set *attrs)
{
	return container_of(attrs, struct pragmatica_attr_set, attrs);
}

static ssize_t energy_weight_pct_show(struct gov_attr_set *attrs, char *buf)
{
	return sprintf(buf, "%u\n", READ_ONCE(pragmatica_attr_set(attrs)->energy_weight));
}

static ssize_t energy_weight_pct_store(struct gov_attr_set *attrs, const char *buf, size_t count)
{
	u32 value;
	int ret = kstrtou32(buf, 10, &value);

	if (ret)
		return ret;
	if (value > 100)
		return -ERANGE;
	WRITE_ONCE(pragmatica_attr_set(attrs)->energy_weight, value);
	return count;
}

static struct governor_attr energy_weight_pct_attr = __ATTR_RW(energy_weight_pct);

static DEFINE_MUTEX(attrs_lock);
static struct gov_attr_set *shared_attrs;

static void pragmatica_attrs_release(struct kobject *kobj)
{
	kfree(pragmatica_attr_set(container_of(kobj, struct gov_attr_set, kobj)));
}

static struct kobj_type pragmatica_attr_type = {
	.default_attrs = pragmatica_attrs,
	.sysfs_ops = &governor_sysfs_ops,
	.release = pragmatica_attrs_release,
};

struct gov_attr_set *pragmatica_attrs_get(struct cpufreq_policy *policy, struct list_head *hook,
					const unsigned int **energy_weight)
{
	struct pragmatica_attr_set *options;
	struct gov_attr_set *attrs;
	int ret;

	mutex_lock(&attrs_lock);
	if (shared_attrs) {
		attrs = shared_attrs;
		gov_attr_set_get(attrs, hook);
		goto out;
	}

	options = kzalloc(sizeof(*options), GFP_KERNEL);
	if (!options) {
		attrs = ERR_PTR(-ENOMEM);
		goto out;
	}
	attrs = &options->attrs;
	options->energy_weight = **energy_weight;
	gov_attr_set_init(attrs, hook);
	ret = kobject_init_and_add(&attrs->kobj, &pragmatica_attr_type,
				   get_governor_parent_kobj(policy), "pragmatica");
	if (!ret && have_governor_per_policy())
		ret = sysfs_create_file(&attrs->kobj, &energy_weight_pct_attr.attr);
	if (ret) {
		gov_attr_set_put(attrs, hook);
		attrs = ERR_PTR(ret);
	} else if (have_governor_per_policy()) {
		*energy_weight = &options->energy_weight;
	} else {
		shared_attrs = attrs;
	}
out:
	mutex_unlock(&attrs_lock);
	return attrs;
}

void pragmatica_attrs_put(struct gov_attr_set *attrs, struct list_head *hook)
{
	mutex_lock(&attrs_lock);
	if (!gov_attr_set_put(attrs, hook) && shared_attrs == attrs)
		shared_attrs = NULL;
	mutex_unlock(&attrs_lock);
}
