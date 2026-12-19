// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung SM-N975F SEC input booster, adapted for Cadenza Exynos 9810.
 *
 * Preserve the trigger -> instance -> head/tail -> maximum vote model.
 * Triggers, timeouts and close all run on one ordered queue. No instance
 * pointer escapes it. Timer expiry only queues work, never touches votes.
 */
#include <linux/device.h>
#include <linux/input/input_booster.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>

#define IB_MAX_PENDING	256
#define IB_HOLD_TIMEOUT	(5 * HZ)
#define IB_MAX_MS	60000

enum ib_state { IB_HEAD, IB_TAIL, IB_MAX };

struct t_ib_phase {
	unsigned int time;
	int value[MAX_RES_COUNT];
};

struct t_ib_device_tree {
	struct t_ib_phase phase[IB_MAX];
	struct device *dev;
};

struct t_ib_trigger {
	struct work_struct work;
	struct t_ib_source *source;
	enum ib_device_type type;
	unsigned int key;
	bool press;
};

struct t_ib_info {
	struct list_head list;
	struct delayed_work timeout;
	struct t_ib_source *source;
	enum ib_device_type type;
	unsigned int key;
	struct t_ib_phase phase[IB_MAX];
	enum ib_state state;
	bool released;
	unsigned long tail_end;
};

static struct workqueue_struct *ib_wq;
static LIST_HEAD(ib_list);
static struct t_ib_device_tree ib_device_trees[MAX_DEVICE_TYPE_NUM];
static DEFINE_MUTEX(profile_lock);

static void ib_update_votes(void)
{
	struct t_ib_info *ib;
	int values[MAX_RES_COUNT] = { };
	int i;

	list_for_each_entry(ib, &ib_list, list) {
		struct t_ib_phase *phase = &ib->phase[ib->state];

		for (i = 0; i < MAX_RES_COUNT; i++)
			values[i] = max(values[i], phase->value[i]);
	}
	ib_set_booster(values);
}

static struct t_ib_info *find_release_ib(const struct t_ib_trigger *trigger)
{
	struct t_ib_info *ib;

	list_for_each_entry(ib, &ib_list, list)
		if (ib->source == trigger->source &&
		    ib->type == trigger->type && ib->key == trigger->key)
			return ib;
	return NULL;
}

static void remove_ib_instance(struct t_ib_info *ib)
{
	list_del(&ib->list);
	kfree(ib);
}

static void release_state_func(struct t_ib_info *ib)
{
	unsigned long now = jiffies;
	unsigned long delay = IB_HOLD_TIMEOUT;

	if (ib->released) {
		if (time_after_eq(now, ib->tail_end)) {
			remove_ib_instance(ib);
			ib_update_votes();
			return;
		}
		delay = ib->tail_end - now;
	}
	ib->state = IB_TAIL;
	ib_update_votes();
	queue_delayed_work(ib_wq, &ib->timeout, delay);
}

static void ib_timeout_func(struct work_struct *work)
{
	struct t_ib_info *ib = container_of(to_delayed_work(work),
					    struct t_ib_info, timeout);

	if (ib->state == IB_HEAD && ib->phase[IB_HEAD].time &&
	    ib->phase[IB_TAIL].time) {
		/* Cap a held second finger as in change_on_release. */
		if (ib->type == IB_MULTI_TOUCH) {
			ib->released = true;
			ib->tail_end = jiffies +
				msecs_to_jiffies(ib->phase[IB_TAIL].time);
		}
		release_state_func(ib);
		return;
	}
	remove_ib_instance(ib);
	ib_update_votes();
}

static struct t_ib_info *create_ib_instance(const struct t_ib_trigger *trigger)
{
	struct t_ib_info *ib = kzalloc(sizeof(*ib), GFP_KERNEL);

	if (!ib)
		return NULL;
	ib->source = trigger->source;
	ib->type = trigger->type;
	ib->key = trigger->key;
	INIT_DELAYED_WORK(&ib->timeout, ib_timeout_func);
	list_add_tail(&ib->list, &ib_list);
	return ib;
}

static void press_state_func(struct t_ib_info *ib)
{
	unsigned int head;

	mutex_lock(&profile_lock);
	memcpy(ib->phase, ib_device_trees[ib->type].phase, sizeof(ib->phase));
	mutex_unlock(&profile_lock);
	ib->released = false;
	ib->state = IB_HEAD;
	head = ib->phase[IB_HEAD].time;
	/* A zero head (touchkey) starts its tail only on release. */
	if (!head)
		memset(ib->phase[IB_HEAD].value, 0,
		       sizeof(ib->phase[IB_HEAD].value));
	ib_update_votes();
	queue_delayed_work(ib_wq, &ib->timeout,
			   head ? msecs_to_jiffies(head) : IB_HOLD_TIMEOUT);
}

static void trigger_input_booster(struct work_struct *work)
{
	struct t_ib_trigger *trigger =
		container_of(work, struct t_ib_trigger, work);
	struct t_ib_info *ib = find_release_ib(trigger);
	unsigned int tail;

	atomic_dec(&trigger->source->pending);
	if (trigger->press) {
		if (ib && !ib->released && ib->type != IB_MOUSE_WHEEL) {
			/* Renew the tail without replaying the head. */
			if (ib->state == IB_TAIL)
				mod_delayed_work(ib_wq, &ib->timeout,
						 IB_HOLD_TIMEOUT);
			goto out;
		}
		if (ib)
			cancel_delayed_work(&ib->timeout);
		else
			ib = create_ib_instance(trigger);
		if (ib)
			press_state_func(ib);
	} else if (ib && !ib->released) {
		ib->released = true;
		tail = ib->phase[IB_TAIL].time;
		if (!tail)
			goto out;
		ib->tail_end = jiffies + msecs_to_jiffies(tail);
		/* Only the second finger cuts a running head short.
		 * Measure tail time from release for both policies.
		 */
		if (ib->state == IB_TAIL || !ib->phase[IB_HEAD].time ||
		    ib->type == IB_MULTI_TOUCH) {
			cancel_delayed_work(&ib->timeout);
			release_state_func(ib);
		}
	}
out:
	kfree(trigger);
}

static void ib_remove_source(struct t_ib_source *source)
{
	struct t_ib_info *ib, *next;

	list_for_each_entry_safe(ib, next, &ib_list, list) {
		if (ib->source != source)
			continue;
		/* Serialized with every callback, including a queued expiry. */
		cancel_delayed_work(&ib->timeout);
		remove_ib_instance(ib);
	}
	ib_update_votes();
}

static void ib_reset_work(struct work_struct *work)
{
	ib_remove_source(container_of(work, struct t_ib_source, reset));
}

static void ib_close_work(struct work_struct *work)
{
	struct t_ib_source *source =
		container_of(work, struct t_ib_source, close);

	ib_remove_source(source);
	kfree(source);
}

struct t_ib_source *input_booster_open(void)
{
	struct t_ib_source *source;

	if (!ib_wq)
		return NULL;
	source = kzalloc(sizeof(*source), GFP_KERNEL);
	if (source) {
		INIT_WORK(&source->reset, ib_reset_work);
		INIT_WORK(&source->close, ib_close_work);
		atomic_set(&source->pending, 0);
	}
	return source;
}

void input_booster_close(struct t_ib_source *source)
{
	/* Input core has quiesced delivery. This barrier follows every trigger
	 * and reset for this epoch, even across an immediate reopen.
	 */
	if (source)
		queue_work(ib_wq, &source->close);
}

void ib_reset(struct t_ib_source *source)
{
	source->contacts = 0;
	queue_work(ib_wq, &source->reset);
}

void ib_trigger_event(struct t_ib_source *source, enum ib_device_type type,
		      unsigned int key, bool press)
{
	struct t_ib_trigger *trigger;

	/* One producer per source, serialized by input_dev.event_lock. Drop
	 * through the reset barrier on overload, never reuse pending storage.
	 */
	if (work_pending(&source->reset))
		return;
	if (atomic_read(&source->pending) >= IB_MAX_PENDING)
		goto reset;
	trigger = kmalloc(sizeof(*trigger), GFP_ATOMIC);
	if (!trigger)
		goto reset;

	INIT_WORK(&trigger->work, trigger_input_booster);
	trigger->source = source;
	trigger->type = type;
	trigger->key = key;
	trigger->press = press;
	atomic_inc(&source->pending);
	queue_work(ib_wq, &trigger->work);
	return;
reset:
	ib_reset(source);
}

static const char * const ib_labels[MAX_DEVICE_TYPE_NUM] = {
	"key", "touchkey", "touch", "multitouch", "keyboard", "mouse",
	"mouse_wheel", "hover", "pen", "key_two"
};

static const char * const res_labels[MAX_RES_COUNT] = {
	"cluster1", "cluster0", "mif", "int", "hmp", "ucc"
};

static bool ib_valid_phase(const struct t_ib_phase *phase)
{
	int i;

	if (phase->time > IB_MAX_MS)
		return false;
	for (i = 0; i < MAX_RES_COUNT; i++)
		if (phase->value[i] < 0 ||
		    (i >= IB_HMPBOOST && phase->value[i] > 1))
			return false;
	return true;
}

static int ib_read_resources(struct device_node *node, struct t_ib_phase *phase)
{
	struct device_node *res;
	const char *label;
	int i = 0;
	u32 pair[IB_MAX];
	const char *prop = "resource,value";

	if (!of_device_is_available(node) ||
	    !of_device_is_compatible(node, "resource"))
		return -EINVAL;
	for_each_available_child_of_node(node, res) {
		if (i >= MAX_RES_COUNT ||
		    of_property_read_string(res, "resource,label", &label) ||
		    strcmp(label, res_labels[i]) ||
		    of_property_count_u32_elems(res, prop) != IB_MAX ||
		    of_property_read_u32_array(res, prop, pair, IB_MAX)) {
			of_node_put(res);
			return -EINVAL;
		}
		phase[IB_HEAD].value[i] = pair[IB_HEAD];
		phase[IB_TAIL].value[i] = pair[IB_TAIL];
		i++;
	}
	if (i != MAX_RES_COUNT || !ib_valid_phase(&phase[IB_HEAD]) ||
	    !ib_valid_phase(&phase[IB_TAIL]))
		return -EINVAL;
	return 0;
}

static int ib_parse_dt(struct device_node *np)
{
	struct device_node *child;
	const char *s;
	unsigned long seen = 0;

	if (!of_device_is_available(np) ||
	    of_property_read_string(np, "max_resource_count", &s) ||
	    strcmp(s, "6") ||
	    of_property_read_string(np, "ib_release_values", &s) ||
	    strcmp(s, "0,0,0,0,0,0"))
		return -EINVAL;

	for_each_available_child_of_node(np, child) {
		struct t_ib_phase *phase;
		struct device_node *resource;
		u32 type;
		int error;

		if (of_property_read_u32(child, "input_booster,type", &type) ||
		    type >= MAX_DEVICE_TYPE_NUM || (seen & BIT(type)) ||
		    of_property_read_string(child, "input_booster,label", &s) ||
		    strcmp(s, ib_labels[type]))
			goto invalid;
		phase = ib_device_trees[type].phase;
		if (of_property_read_u32(child, "input_booster,head_time",
					 &phase[IB_HEAD].time) ||
		    of_property_read_u32(child, "input_booster,tail_time",
					 &phase[IB_TAIL].time))
			goto invalid;
		resource = of_get_child_by_name(child, "inputbooster,resource");
		if (!resource)
			goto invalid;
		error = ib_read_resources(resource, phase);
		of_node_put(resource);
		if (error)
			goto invalid;
		seen |= BIT(type);
	}
	return seen == BIT(MAX_DEVICE_TYPE_NUM) - 1 ? 0 : -EINVAL;
invalid:
	of_node_put(child);
	return -EINVAL;
}

/* Samsung head/tail ABI, one time and exactly six native resource values.
 * Writes affect the next press. An in-flight gesture owns its snapshot.
 */
static ssize_t ib_show(struct device *dev, struct device_attribute *attr,
		       char *buf)
{
	struct t_ib_device_tree *dt = dev_get_drvdata(dev);
	struct t_ib_phase phase;
	int i, len;

	mutex_lock(&profile_lock);
	phase = dt->phase[!strcmp(attr->attr.name, "tail")];
	mutex_unlock(&profile_lock);
	len = scnprintf(buf, PAGE_SIZE, "%u", phase.time);
	for (i = 0; i < MAX_RES_COUNT; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len, " %d",
				 phase.value[i]);
	return len + scnprintf(buf + len, PAGE_SIZE - len, "\n");
}

static ssize_t ib_store(struct device *dev, struct device_attribute *attr,
			const char *buf, size_t count)
{
	struct t_ib_device_tree *dt = dev_get_drvdata(dev);
	struct t_ib_phase phase;
	char *copy, *p, *token;
	int i = 0;

	if (memchr(buf, 0, count))
		return -EINVAL;
	copy = kstrndup(buf, count, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	p = copy;
	while ((token = strsep(&p, " \t\n"))) {
		if (!*token)
			continue;
		if (i > MAX_RES_COUNT)
			goto invalid;
		if (!i) {
			if (kstrtouint(token, 10, &phase.time))
				goto invalid;
		} else if (kstrtoint(token, 10, &phase.value[i - 1])) {
			goto invalid;
		}
		i++;
	}
	if (i != MAX_RES_COUNT + 1 || !ib_valid_phase(&phase))
		goto invalid;
	mutex_lock(&profile_lock);
	dt->phase[!strcmp(attr->attr.name, "tail")] = phase;
	mutex_unlock(&profile_lock);
	kfree(copy);
	return count;
invalid:
	kfree(copy);
	return -EINVAL;
}

static DEVICE_ATTR(head, 0644, ib_show, ib_store);
static DEVICE_ATTR(tail, 0644, ib_show, ib_store);
static struct attribute *ib_attrs[] = {
	&dev_attr_head.attr, &dev_attr_tail.attr, NULL
};
ATTRIBUTE_GROUPS(ib);
static struct class *ib_class;

void input_booster_exit(void)
{
	int i;

	if (!ib_wq)
		return;
	for (i = 0; i < MAX_DEVICE_TYPE_NUM; i++)
		if (ib_device_trees[i].dev)
			device_unregister(ib_device_trees[i].dev);
	if (!IS_ERR(ib_class))
		class_destroy(ib_class);
	/* Finish all source closes and cancel their timers before the queue
	 * enters draining mode, which rejects external timer submissions.
	 */
	flush_workqueue(ib_wq);
	destroy_workqueue(ib_wq);
	ib_wq = NULL;
	input_booster_exit_vendor();
}

void input_booster_init(void)
{
	struct device_node *np;
	int i, error;

	np = of_find_compatible_node(NULL, NULL, "input_booster");
	if (!np)
		return;
	error = ib_parse_dt(np);
	of_node_put(np);
	if (error) {
		pr_err("input_booster: invalid device tree\n");
		return;
	}

	ib_wq = alloc_ordered_workqueue("input_booster", WQ_HIGHPRI);
	if (!ib_wq)
		return;
	input_booster_init_vendor();
	ib_class = class_create(THIS_MODULE, "input_booster");
	if (IS_ERR(ib_class))
		goto fail;
	for (i = 0; i < MAX_DEVICE_TYPE_NUM; i++) {
		struct t_ib_device_tree *dt = &ib_device_trees[i];
		struct device *dev;

		dev = device_create_with_groups(ib_class, NULL, 0, dt,
						ib_groups, "%s", ib_labels[i]);
		if (IS_ERR(dev))
			goto fail;
		dt->dev = dev;
	}
	return;

fail:
	pr_err("input_booster: failed to create sysfs controls\n");
	input_booster_exit();
}
