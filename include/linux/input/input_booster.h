/* SPDX-License-Identifier: GPL-2.0 */
/* Samsung SM-N975F SEC input booster, adapted for Cadenza Exynos 9810. */
#ifndef _INPUT_BOOSTER_H_
#define _INPUT_BOOSTER_H_

#include <linux/workqueue.h>

enum ib_device_type {
	IB_KEY, IB_TOUCH_KEY, IB_TOUCH, IB_MULTI_TOUCH, IB_KEYBOARD,
	IB_MOUSE, IB_MOUSE_WHEEL, IB_HOVER, IB_SPEN, IB_KEY_TWO,
	MAX_DEVICE_TYPE_NUM
};

enum booster_res_type {
	IB_CLUSTER1, IB_CLUSTER0, IB_MIF, IB_INT, IB_HMPBOOST, IB_UCC,
	MAX_RES_COUNT
};

struct t_ib_source {
	/* Input event_lock serializes the classifier for this open epoch. */
	unsigned int contacts;
	unsigned long refresh;
	unsigned long pen_refresh;
	atomic_t pending;
	struct work_struct reset;
	struct work_struct close;
};

void input_booster_init(void);
void input_booster_exit(void);
struct t_ib_source *input_booster_open(void);
void input_booster_close(struct t_ib_source *source);
void ib_reset(struct t_ib_source *source);
void ib_trigger_event(struct t_ib_source *source, enum ib_device_type type,
		      unsigned int key, bool press);

void input_booster_init_vendor(void);
void input_booster_exit_vendor(void);
void ib_set_booster(const int *values);

#endif
