// SPDX-License-Identifier: GPL-2.0
#include <linux/cpufreq.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/sched/sysctl.h>
#include <linux/slab.h>

#include "pragmatica_config.h"
#include "pragmatica_thermal.h"

#define PRAGMATICA_DEFAULT(field, name, dt, def, lo, hi, required) .field = def,
struct pragmatica_params pragmatica_params = {
	PRAGMATICA_PARAMS(PRAGMATICA_DEFAULT)
	.powersave_budget_pct = 80,
	.powersave_turbo_pct = 70,
};
#undef PRAGMATICA_DEFAULT

static DEFINE_MUTEX(params_lock);
/* Serialize profile changes with policy lifetime and deferred frequency requests. */
DECLARE_RWSEM(pragmatica_profile_sem);
unsigned int pragmatica_profile_seq;
static unsigned int params_generation;
static bool thermal_params_valid;

static bool pragmatica_params_valid(const struct pragmatica_params *p, bool thermal)
{
	if (p->sensor_age_ms < p->sample_ms ||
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

static void pragmatica_read_pct(struct device_node *node, const char *name,
			       u32 *slot, u32 min)
{
	u32 value;

	if (of_property_count_u32_elems(node, name) == 1 &&
	    !of_property_read_u32(node, name, &value) && value >= min && value <= 100)
		*slot = value;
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
	pragmatica_read_pct(node, "powersave-sustainable-power-pct", &parsed.powersave_budget_pct, 1);
	pragmatica_read_pct(node, "powersave-turbo-full-headroom-pct", &parsed.powersave_turbo_pct, 1);
	if (!pragmatica_params_valid(&parsed, true))
		return false;

	mutex_lock(&params_lock);
#define PRAGMATICA_PUBLISH(field, name, dt, def, lo, hi, required) \
	WRITE_ONCE(pragmatica_params.field, parsed.field);
	PRAGMATICA_PARAMS(PRAGMATICA_PUBLISH)
#undef PRAGMATICA_PUBLISH
	pragmatica_params.powersave_budget_pct = parsed.powersave_budget_pct;
	pragmatica_params.powersave_turbo_pct = parsed.powersave_turbo_pct;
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

struct pragmatica_attr_set {
	struct gov_attr_set attrs;
	struct pragmatica_policy_params params[PRAGMATICA_NR_PROFILES];
};

static struct pragmatica_attr_set *pragmatica_attr_set(struct gov_attr_set *attrs)
{
	return container_of(attrs, struct pragmatica_attr_set, attrs);
}

static const char * const profile_names[] = {
	[PRAGMATICA_OPTIMAL] = "optimal",
	[PRAGMATICA_POWERSAVE] = "powersave",
};

static ssize_t profile_show(struct gov_attr_set *attrs, char *buf)
{
	unsigned int seq = READ_ONCE(pragmatica_profile_seq);

	return sprintf(buf, "%s\n", profile_names[pragmatica_profile(seq)]);
}

static void profile_commit(void)
{
	WRITE_ONCE(pragmatica_profile_seq, pragmatica_profile_seq + 1);
}

static ssize_t profile_store(struct gov_attr_set *attrs, const char *buf, size_t count)
{
	int profile = sysfs_match_string(profile_names, buf);

	if (profile < 0)
		return profile;

	down_write(&pragmatica_profile_sem);
	if (profile != pragmatica_profile(pragmatica_profile_seq)) {
		sched_pelt_set_multiplier(profile == PRAGMATICA_OPTIMAL ? 2 : 1,
					  profile_commit);
		pragmatica_profiles_changed();
		pragmatica_thermal_profile_changed();
	}
	up_write(&pragmatica_profile_sem);
	return count;
}

static struct governor_attr profile_attr = __ATTR_RW(profile);

static struct pragmatica_policy_params *pragmatica_selected_params(struct gov_attr_set *attrs)
{
	unsigned int seq = READ_ONCE(pragmatica_profile_seq);

	return &pragmatica_attr_set(attrs)->params[pragmatica_profile(seq)];
}

/* Manual policy writes override the selected bank until the governor exits. */
static ssize_t pragmatica_policy_store(struct gov_attr_set *attrs, const char *buf,
				      size_t count, size_t pos)
{
	u32 *slot, value;
	int ret = kstrtou32(buf, 10, &value);

	if (ret)
		return ret;
	if (value > 100)
		return -ERANGE;

	down_read(&pragmatica_profile_sem);
	slot = (u32 *)((char *)pragmatica_selected_params(attrs) + pos);
	WRITE_ONCE(*slot, value);
	up_read(&pragmatica_profile_sem);
	return count;
}

#define PRAGMATICA_POLICY_ATTR(field, name, dt, optimal, powersave)		\
static ssize_t name##_show(struct gov_attr_set *attrs, char *buf)			\
{										\
	return sprintf(buf, "%u\n", READ_ONCE(pragmatica_selected_params(attrs)->field)); \
}										\
static ssize_t name##_store(struct gov_attr_set *attrs, const char *buf, size_t n)	\
{										\
	return pragmatica_policy_store(attrs, buf, n, offsetof(struct pragmatica_policy_params, field)); \
}										\
static struct governor_attr name##_attr = __ATTR_RW(name);
PRAGMATICA_POLICY_PARAMS(PRAGMATICA_POLICY_ATTR)
#undef PRAGMATICA_POLICY_ATTR

#define PRAGMATICA_ATTR_PTR(field, name, dt, def, lo, hi, required) &name##_attr.attr,
#define PRAGMATICA_POLICY_ATTR_PTR(field, name, dt, optimal, powersave) &name##_attr.attr,
static struct attribute *pragmatica_attrs[] = {
	&profile_attr.attr,
	PRAGMATICA_PARAMS(PRAGMATICA_ATTR_PTR)
	PRAGMATICA_POLICY_PARAMS(PRAGMATICA_POLICY_ATTR_PTR)
	NULL,
};
#undef PRAGMATICA_ATTR_PTR
#undef PRAGMATICA_POLICY_ATTR_PTR

static void pragmatica_turbo_read_dt(struct device_node *node,
				    struct pragmatica_policy_params *params)
{
	static const struct pragmatica_turbo_params defaults[] = {
		[PRAGMATICA_OPTIMAL] = {
			.capacity_uj = 12000, .recharge_mw = 40, .peak_pct = 98,
		},
		[PRAGMATICA_POWERSAVE] = {
			.capacity_uj = 6000, .recharge_mw = 20, .peak_pct = 99,
		},
	};
	static const char * const cap[] = {
		"cadenza,pragmatica-turbo-capacity-uj",
		"cadenza,pragmatica-powersave-turbo-capacity-uj",
	};
	static const char * const recharge[] = {
		"cadenza,pragmatica-turbo-recharge-mw",
		"cadenza,pragmatica-powersave-turbo-recharge-mw",
	};
	static const char * const peak[] = {
		"cadenza,pragmatica-turbo-peak-demand-pct",
		"cadenza,pragmatica-powersave-turbo-peak-demand-pct",
	};
	u32 reference, value;
	unsigned int i;

	if (of_property_read_u32(node, "cadenza,pragmatica-turbo-reference-khz",
				 &reference) || !reference)
		return;

	for (i = 0; i < PRAGMATICA_NR_PROFILES; i++) {
		struct pragmatica_turbo_params *turbo = &params[i].turbo;

		*turbo = defaults[i];
		turbo->reference_khz = reference;
		if (!of_property_read_u32(node, cap[i], &value))
			turbo->capacity_uj = clamp_val(value, 1000, 200000);
		if (!of_property_read_u32(node, recharge[i], &value))
			turbo->recharge_mw = clamp_val(value, 1, 2000);
		if (!of_property_read_u32(node, peak[i], &value))
			turbo->peak_pct = clamp_val(value, 1, 100);
	}
}

static void pragmatica_policy_read_dt(struct cpufreq_policy *policy,
				    struct pragmatica_policy_params *params)
{
	struct device_node *node;
	cpumask_var_t cpus;

#define PRAGMATICA_POLICY_DEFAULT(field, name, dt, optimal, powersave) \
	params[PRAGMATICA_OPTIMAL].field = optimal; \
	params[PRAGMATICA_POWERSAVE].field = powersave;
	PRAGMATICA_POLICY_PARAMS(PRAGMATICA_POLICY_DEFAULT)
#undef PRAGMATICA_POLICY_DEFAULT

	if (!zalloc_cpumask_var(&cpus, GFP_KERNEL))
		return;

	for_each_node_by_type(node, "cpufreq-domain") {
		const char *siblings;

		if (!of_device_is_available(node) ||
		    of_property_read_string(node, "sibling-cpus", &siblings) ||
		    cpulist_parse(siblings, cpus) ||
		    !cpumask_equal(cpus, policy->related_cpus))
			continue;
#define PRAGMATICA_POLICY_READ(field, name, dt, optimal, powersave)		\
		pragmatica_read_pct(node, "cadenza,pragmatica-" dt,		\
				    &params[PRAGMATICA_OPTIMAL].field, 0);	\
		pragmatica_read_pct(node, "cadenza,pragmatica-powersave-" dt,	\
				    &params[PRAGMATICA_POWERSAVE].field, 0);
		PRAGMATICA_POLICY_PARAMS(PRAGMATICA_POLICY_READ)
#undef PRAGMATICA_POLICY_READ
		pragmatica_turbo_read_dt(node, params);
		of_node_put(node);
		break;
	}
	free_cpumask_var(cpus);
}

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
					const struct pragmatica_policy_params **params)
{
	struct pragmatica_attr_set *options;
	struct gov_attr_set *attrs;
	int ret;

	options = kzalloc(sizeof(*options), GFP_KERNEL);
	if (!options)
		return ERR_PTR(-ENOMEM);

	attrs = &options->attrs;
	pragmatica_policy_read_dt(policy, options->params);
	gov_attr_set_init(attrs, hook);
	ret = kobject_init_and_add(&attrs->kobj, &pragmatica_attr_type,
				   &policy->kobj, "pragmatica");
	if (ret) {
		gov_attr_set_put(attrs, hook);
		return ERR_PTR(ret);
	}
	*params = options->params;
	return attrs;
}

void pragmatica_attrs_put(struct gov_attr_set *attrs, struct list_head *hook)
{
	gov_attr_set_put(attrs, hook);
}
