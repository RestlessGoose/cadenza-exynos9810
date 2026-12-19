// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung SM-N975F evdev booster classifier. Cadenza consumes the input
 * core's batch once per handle, before client filtering or ring insertion.
 */

static int get_device_type(struct input_dev *dev, unsigned int code, bool scan)
{
	switch (code) {
	case BTN_TOUCH:
		if (test_bit(BTN_TOOL_PEN, dev->keybit) ||
		    test_bit(BTN_TOOL_RUBBER, dev->keybit))
			return IB_SPEN;
		return -1;
	case BTN_TOOL_PEN:
	case BTN_TOOL_RUBBER:
		return IB_HOVER;
	case KEY_BACK:
	case KEY_HOMEPAGE:
	case KEY_RECENT:
		return IB_TOUCH_KEY;
	case KEY_VOLUMEUP:
	case KEY_VOLUMEDOWN:
	case KEY_POWER:
		return IB_KEY;
	case KEY_WINK:
		return IB_KEY_TWO;
	case BTN_LEFT:
	case BTN_RIGHT:
	case BTN_MIDDLE:
		return IB_MOUSE;
	default:
		return scan ? IB_KEYBOARD : -1;
	}
}

/* Read authoritative type-B slots, including after a grab or a late open.
 * A tracking ID replacement on an occupied slot is still one contact.
 */
static void ib_touch(struct t_ib_source *source, struct input_mt *mt)
{
	unsigned int i, contacts = 0, previous = source->contacts;
	bool refresh = time_after_eq(jiffies, source->refresh);

	for (i = 0; i < mt->num_slots && contacts < 2; i++)
		if (input_mt_is_active(&mt->slots[i]))
			contacts++;

	if (contacts == previous && !refresh)
		return;

	source->contacts = contacts;
	if (!previous || refresh)
		source->refresh = jiffies + HZ;
	if (previous >= 2 && contacts < 2)
		ib_trigger_event(source, IB_MULTI_TOUCH, 0, false);
	if (previous && !contacts)
		ib_trigger_event(source, IB_TOUCH, 0, false);
	if (contacts && (!previous || refresh))
		ib_trigger_event(source, IB_TOUCH, 0, true);
	if (contacts >= 2 && previous < 2)
		ib_trigger_event(source, IB_MULTI_TOUCH, 0, true);
}

static void input_booster(struct t_ib_source *source, struct input_dev *dev,
			  const struct input_value *vals, unsigned int count)
{
	bool scan = false, mt = false, pen_motion = false;
	unsigned int i;

	if (!source || work_pending(&source->reset))
		return;

	for (i = 0; i < count; i++) {
		const struct input_value *v = &vals[i];
		int type;

		if (v->type == EV_SYN && v->code == SYN_DROPPED) {
			ib_reset(source);
			return;
		}
		if (v->type == EV_ABS && input_is_mt_value(v->code))
			mt = true;
		if (v->type == EV_ABS &&
		    (v->code == ABS_X || v->code == ABS_Y ||
		     v->code == ABS_PRESSURE))
			pen_motion = true;
		if (v->type == EV_REL && v->code == REL_WHEEL && v->value)
			ib_trigger_event(source, IB_MOUSE_WHEEL, 0, true);
		if (v->type == EV_KEY && v->value != 2) {
			type = get_device_type(dev, v->code, scan);
			if (type >= 0)
				ib_trigger_event(source, type, v->code,
						 !!v->value);
		}
		scan = v->type == EV_MSC && v->code == MSC_SCAN;
	}
	/* Keep a moving pen active even when pressure hasn't changed. */
	if (pen_motion && time_after_eq(jiffies, source->pen_refresh) &&
	    (test_bit(BTN_TOOL_PEN, dev->keybit) ||
	     test_bit(BTN_TOOL_RUBBER, dev->keybit))) {
		source->pen_refresh = jiffies + HZ;
		if (test_bit(BTN_TOUCH, dev->key))
			ib_trigger_event(source, IB_SPEN, BTN_TOUCH, true);
		if (test_bit(BTN_TOOL_PEN, dev->key))
			ib_trigger_event(source, IB_HOVER, BTN_TOOL_PEN, true);
		if (test_bit(BTN_TOOL_RUBBER, dev->key))
			ib_trigger_event(source, IB_HOVER,
					 BTN_TOOL_RUBBER, true);
	}
	if (mt && dev->mt && !work_pending(&source->reset))
		ib_touch(source, dev->mt);
}
