/* SPDX-License-Identifier: GPL-2.0 */
/* Cadenza pressure HOME. Included by both Samsung sec_ts variants. */
#ifndef SEC_TS_FORCE_H
#define SEC_TS_FORCE_H

#include <linux/vibrator/sec_vibrator.h>
#if IS_REACHABLE(CONFIG_SEC_VIBRATOR)
#include <trace/events/sec_home.h>
#else
#define trace_sec_home(stage, value) do { } while (0)
#endif

/* Recover a lost release without truncating normal Android long presses. */
#define SEC_TS_HOME_TIMEOUT_MS	5000

/* All state changes, including synthetic key-up, run under eventlock. */
void sec_ts_force_reset(struct sec_ts_data *ts)
{
	if (ts->home_down) {
		ts->home_down = false;
		cancel_delayed_work(&ts->home_timeout);
		input_report_key(ts->input_dev_touch, KEY_HOMEPAGE, 0);
		input_sync(ts->input_dev_touch);
		trace_sec_home("reset", 0);
	}
	sec_haptic_home(SEC_HOME_CANCEL);
}

static void sec_ts_home_timeout(struct work_struct *work)
{
	struct sec_ts_data *ts = container_of(to_delayed_work(work),
					      struct sec_ts_data, home_timeout);

	mutex_lock(&ts->eventlock);
	/* An old callback can have waited behind a new press. */
	if (ts->home_down && time_after_eq(jiffies, ts->home_deadline))
		sec_ts_force_reset(ts);
	mutex_unlock(&ts->eventlock);
}

static void sec_ts_force_event(struct sec_ts_data *ts,
			       const struct sec_ts_gesture_status *event)
{
	struct input_dev *input = ts->input_dev_touch;
	bool down = event->gesture_id == SEC_TS_EVENT_PRESSURE_TOUCHED;
	unsigned long delay = msecs_to_jiffies(SEC_TS_HOME_TIMEOUT_MS);

	trace_sec_home("gesture", event->gesture_id);
	if ((!down && event->gesture_id != SEC_TS_EVENT_PRESSURE_RELEASED) ||
	    down == ts->home_down)
		return;

	if (down) {
		if (ts->power_status == SEC_TS_STATE_POWER_OFF ||
		    ts->pressure_setting_mode ||
		    !(ts->lowpower_mode & SEC_TS_MODE_SPONGE_FORCE_KEY))
			return;
		ts->home_wake = ts->power_status == SEC_TS_STATE_LPM;
		ts->all_force_count++;
	}

	ts->scrub_id = down ? SPONGE_EVENT_TYPE_AOD_HOMEKEY_PRESS :
			      SPONGE_EVENT_TYPE_AOD_HOMEKEY_RELEASE_NO_HAPTIC;
	ts->scrub_x = (event->gesture_data_1 << 4) |
		      (event->gesture_data_3 >> 4);
	ts->scrub_y = (event->gesture_data_2 << 4) |
		      (event->gesture_data_3 & 15);
	ts->home_down = down;
	/* Finish pending coordinates without lifting any active slots. */
	input_sync(input);
	input_report_key(input, KEY_HOMEPAGE, down);
	/*
	 * Samsung pairs the screen-on gesture notification with HOME up,
	 * but sends it separately after HOME down. Keep wake key-only.
	 */
	if (!ts->home_wake && !down)
		input_report_key(input, KEY_BLACK_UI_GESTURE, 1);
	input_sync(input);
	trace_sec_home("key", down);
	if (!ts->home_wake) {
		if (down) {
			input_report_key(input, KEY_BLACK_UI_GESTURE, 1);
			input_sync(input);
		}
		input_report_key(input, KEY_BLACK_UI_GESTURE, 0);
		input_sync(input);
	}

	if (down) {
		ts->home_deadline = jiffies + delay;
		mod_delayed_work(system_wq, &ts->home_timeout, delay);
		sec_haptic_home(ts->home_wake ? SEC_HOME_WAKE : SEC_HOME_PRESS);
	} else {
		cancel_delayed_work(&ts->home_timeout);
		sec_haptic_home(SEC_HOME_RELEASE);
	}
}
#endif
