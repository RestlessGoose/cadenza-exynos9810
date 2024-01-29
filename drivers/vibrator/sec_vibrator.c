// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2019-2021 Samsung Electronics Co. Ltd.
 * S21 port by xxmustafacooTR (b942a242e885), adapted for Cadenza HOME.
 */

#define pr_fmt(fmt) "[VIB] " fmt
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/hrtimer.h>
#include <linux/platform_device.h>
#include <linux/err.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/regulator/consumer.h>
#include <linux/sec_sysfs.h>
#include <linux/vibrator/sec_vibrator.h>
#if defined(CONFIG_SSP_MOTOR_CALLBACK)
#include <linux/ssp_motorcallback.h>
#endif
#if IS_ENABLED(CONFIG_SEC_VIB_NOTIFIER)
#include <linux/vibrator/sec_vibrator_notifier.h>
#endif
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#define CREATE_TRACE_POINTS
#include <trace/events/sec_home.h>
EXPORT_TRACEPOINT_SYMBOL_GPL(sec_home);

/* Publication and profile lock precedes vib_mutex. */
static DEFINE_MUTEX(home_lock);

static const int kMaxHapticStepSize = 7;

static struct sec_vibrator_drvdata *g_ddata;

static char vib_event_cmd[MAX_STR_LEN_EVENT_CMD];

static const char sec_vib_event_cmd[EVENT_CMD_MAX][MAX_STR_LEN_EVENT_CMD] = {
	[EVENT_CMD_NONE]					= "NONE",
	[EVENT_CMD_FOLDER_CLOSE]				= "FOLDER_CLOSE",
	[EVENT_CMD_FOLDER_OPEN]					= "FOLDER_OPEN",
	[EVENT_CMD_ACCESSIBILITY_BOOST_ON]			= "ACCESSIBILITY_BOOST_ON",
	[EVENT_CMD_ACCESSIBILITY_BOOST_OFF]			= "ACCESSIBILITY_BOOST_OFF",
	[EVENT_CMD_TENT_CLOSE]					= "FOLDER_TENT_CLOSE",
	[EVENT_CMD_TENT_OPEN]					= "FOLDER_TENT_OPEN",
};

#if IS_ENABLED(CONFIG_SEC_VIB_NOTIFIER)
static struct vib_notifier_context vib_notifier;
static struct blocking_notifier_head sec_vib_nb_head = BLOCKING_NOTIFIER_INIT(sec_vib_nb_head);

int sec_vib_notifier_register(struct notifier_block *noti_block)
{
	int ret = 0;

	pr_info("%s\n", __func__);

	if (!noti_block)
		return -EINVAL;

	ret = blocking_notifier_chain_register(&sec_vib_nb_head, noti_block);
	if (ret < 0)
		pr_err("%s: failed(%d)\n", __func__, ret);

	return ret;
}
EXPORT_SYMBOL_GPL(sec_vib_notifier_register);

int sec_vib_notifier_unregister(struct notifier_block *noti_block)
{
	int ret = 0;

	pr_info("%s\n", __func__);

	if (!noti_block)
		return -EINVAL;

	ret = blocking_notifier_chain_unregister(&sec_vib_nb_head, noti_block);
	if (ret < 0)
		pr_err("%s: failed(%d)\n", __func__, ret);

	return ret;
}
EXPORT_SYMBOL_GPL(sec_vib_notifier_unregister);

static int sec_vib_notifier_notify(int en, struct sec_vibrator_drvdata *ddata)
{
	int ret = 0;

	if (!ddata) {
		pr_err("%s : ddata is NULL\n", __func__);
		return -ENODATA;
	}

	vib_notifier.index = ddata->index;
	vib_notifier.timeout = ddata->timeout;

	pr_info("%s: %s, idx: %d timeout: %d\n", __func__, en ? "ON" : "OFF",
		vib_notifier.index, vib_notifier.timeout);

	ret = blocking_notifier_call_chain(&sec_vib_nb_head, en, &vib_notifier);

	switch (ret) {
	case NOTIFY_DONE:
	case NOTIFY_OK:
		pr_info("%s done(0x%x)\n", __func__, ret);
		break;
	default:
		pr_info("%s failed(0x%x)\n", __func__, ret);
		break;
	}

	return ret;
}
#endif /* if IS_ENABLED(CONFIG_SEC_VIB_NOTIFIER) */

static int sec_vibrator_set_enable(struct sec_vibrator_drvdata *ddata, bool en)
{
	int ret = 0;

	if (!ddata) {
		pr_err("%s : ddata is NULL\n", __func__);
		return -ENODATA;
	}

	if (!ddata->vib_ops->enable)
		return -ENOSYS;

	ret = ddata->vib_ops->enable(ddata->dev, en);
	if (ret)
		pr_err("%s error(%d)\n", __func__, ret);

#if defined(CONFIG_SSP_MOTOR_CALLBACK)
	if (en && ddata->intensity > 0)
		setSensorCallback(true, ddata->timeout);
	else
		setSensorCallback(false, 0);
#endif
#if IS_ENABLED(CONFIG_SEC_VIB_NOTIFIER)
	sec_vib_notifier_notify(en, ddata);
#endif
	return ret;
}

static int sec_vibrator_set_intensity(struct sec_vibrator_drvdata *ddata, int intensity)
{
	int ret = 0;

	if (!ddata) {
		pr_err("%s : ddata is NULL\n", __func__);
		return -ENODATA;
	}

	if (!ddata->vib_ops->set_intensity)
		return -ENOSYS;

	if ((intensity < -(MAX_INTENSITY)) || (intensity > MAX_INTENSITY)) {
		pr_err("%s out of range(%d)\n", __func__, intensity);
		return -EINVAL;
	}

	ret = ddata->vib_ops->set_intensity(ddata->dev, intensity);

	if (ret)
		pr_err("%s error(%d)\n", __func__, ret);

	return ret;
}

static int sec_vibrator_set_frequency(struct sec_vibrator_drvdata *ddata, int frequency)
{
	int ret = 0;

	if (!ddata) {
		pr_err("%s : ddata is NULL\n", __func__);
		return -ENODATA;
	}

	if (!ddata->vib_ops->set_frequency)
		return -ENOSYS;

	if ((frequency < FREQ_ALERT) ||
	    ((frequency >= FREQ_MAX) && (frequency < HAPTIC_ENGINE_FREQ_MIN)) ||
	    (frequency > HAPTIC_ENGINE_FREQ_MAX)) {
		pr_err("%s out of range(%d)\n", __func__, frequency);
		return -EINVAL;
	}

	ret = ddata->vib_ops->set_frequency(ddata->dev, frequency);

	if (ret)
		pr_err("%s error(%d)\n", __func__, ret);

	return ret;
}

static int sec_vibrator_set_overdrive(struct sec_vibrator_drvdata *ddata, bool en)
{
	int ret = 0;

	if (!ddata) {
		pr_err("%s : ddata is NULL\n", __func__);
		return -ENODATA;
	}

	if (!ddata->vib_ops->set_overdrive)
		return -ENOSYS;

	ret = ddata->vib_ops->set_overdrive(ddata->dev, en);
	if (ret)
		pr_err("%s error(%d)\n", __func__, ret);

	return ret;
}

static int sec_vibrator_haptic_enable(struct sec_vibrator_drvdata *ddata)
{
	int ret;

	sec_vibrator_set_overdrive(ddata, false);
	ret = sec_vibrator_set_frequency(ddata, ddata->frequency);
	if (!ret)
		ret = sec_vibrator_set_intensity(ddata, ddata->intensity);
	if (!ret)
		ret = sec_vibrator_set_enable(ddata, true);
	return ret;
}

static void sec_vibrator_haptic_disable(struct sec_vibrator_drvdata *ddata)
{
	if (!ddata) {
		pr_err("%s : ddata is NULL\n", __func__);
		return;
	}

	ddata->android_active = false;
	ddata->packet_running = false;
	/* clear common variables */
	ddata->index = 0;

	kfree(ddata->vib_pac);
	ddata->vib_pac = NULL;
	ddata->f_packet_en = false;
	ddata->packet_cnt = 0;
	ddata->packet_size = 0;

	sec_vibrator_set_enable(ddata, false);
	sec_vibrator_set_overdrive(ddata, false);
	sec_vibrator_set_frequency(ddata, FREQ_ALERT);
	sec_vibrator_set_intensity(ddata, 0);

	if (ddata->timeout > 0)
		pr_info("timeout, off\n");
	else
		pr_info("off\n");
}

static int sec_vibrator_engine_run_packet(struct sec_vibrator_drvdata *ddata,
					  struct vib_packet packet)
{
	int ret;

	sec_vibrator_set_overdrive(ddata, packet.overdrive);
	ret = sec_vibrator_set_frequency(ddata, packet.freq);
	if (ret)
		return ret;
	ret = sec_vibrator_set_intensity(ddata, packet.intensity);
	if (ret)
		return ret;
	if (ddata->packet_running != !!packet.intensity) {
		ret = sec_vibrator_set_enable(ddata, !!packet.intensity);
		if (!ret)
			ddata->packet_running = !!packet.intensity;
	}
	return ret;
}

/*
 * Provisional LRA envelopes. Each step is { milliseconds, percent of
 * force_touch_intensity }. Slots 5 and 6 are board-calibrated HOME PWM.
 * These are drive requests, not acceleration measurements.
 */
static const struct sec_home_step home_defaults[][SEC_HOME_STAGES] = {
	[SEC_HOME_PRESS]   = { { 6, 15 }, { 8, 25 }, { 8, 35 }, { 8, 50 },
			       { 10, 100 } },
	[SEC_HOME_WAKE]    = { { 7, 100 } },
	[SEC_HOME_RELEASE] = { { 6, 55 }, { 7, 40 }, { 8, 25 }, { 9, 15 },
			       { 10, 7 } },
};

#ifdef CONFIG_DEBUG_FS
/* Only the published profiles use home_lock. Playback owns a private copy. */
static struct sec_home_step home_table[SEC_HOME_RELEASE + 1][SEC_HOME_STAGES];
static struct dentry *home_debugfs;

static int home_show(struct seq_file *seq, void *unused)
{
	int i, j;

	mutex_lock(&home_lock);
	for (i = SEC_HOME_PRESS; i <= SEC_HOME_RELEASE; i++) {
		if (i == SEC_HOME_WAKE)
			continue;
		seq_puts(seq, i == SEC_HOME_PRESS ? "press" : "release");
		for (j = 0; j < SEC_HOME_STAGES && home_table[i][j].ms; j++)
			seq_printf(seq, " %u:%u", home_table[i][j].ms,
				   home_table[i][j].percent);
		seq_putc(seq, '\n');
	}
	mutex_unlock(&home_lock);
	return 0;
}

static int home_open(struct inode *inode, struct file *file)
{
	return single_open(file, home_show, NULL);
}

/* One complete command per write. Each stage is decimal ms:percent. */
static ssize_t home_write(struct file *file, const char __user *buf,
			  size_t count, loff_t *pos)
{
	struct sec_home_step steps[SEC_HOME_STAGES] = {};
	char line[80], *rest, *word, *amp;
	unsigned int ms, percent, total = 0, n = 0;
	enum sec_home_effect effect;

	if (!count || count >= sizeof(line))
		return -EINVAL;
	if (copy_from_user(line, buf, count))
		return -EFAULT;
	if (memchr(line, 0, count))
		return -EINVAL;
	line[count] = 0;
	rest = strim(line);
	if (!strcmp(rest, "reset")) {
		mutex_lock(&home_lock);
		memcpy(home_table, home_defaults, sizeof(home_table));
		mutex_unlock(&home_lock);
		return count;
	}

	word = strsep(&rest, " \t");
	if (!strcmp(word, "press"))
		effect = SEC_HOME_PRESS;
	else if (!strcmp(word, "release"))
		effect = SEC_HOME_RELEASE;
	else
		return -EINVAL;

	while ((word = strsep(&rest, " \t"))) {
		if (!*word)
			continue;
		amp = strchr(word, ':');
		if (!amp || n == SEC_HOME_STAGES)
			return -EINVAL;
		*amp++ = 0;
		if (word[strspn(word, "0123456789")] ||
		    amp[strspn(amp, "0123456789")] ||
		    kstrtouint(word, 10, &ms) || !ms || ms > 100 - total ||
		    kstrtouint(amp, 10, &percent) || percent > 100)
			return -EINVAL;
		steps[n++] = (struct sec_home_step){ ms, percent };
		total += ms;
	}
	if (!n)
		return -EINVAL;

	mutex_lock(&home_lock);
	memcpy(home_table[effect], steps, sizeof(steps));
	mutex_unlock(&home_lock);
	return count;
}

static const struct file_operations home_fops = {
	.owner = THIS_MODULE,
	.open = home_open,
	.read = seq_read,
	.write = home_write,
	.llseek = seq_lseek,
	.release = single_release,
};
#else
#define home_table home_defaults
#endif

#define HOME_RESUME_WINDOW_MS	40

/* Called under mutex. The IRQ callback only publishes an expiry token. */
static void sec_haptic_disarm(struct sec_vibrator_drvdata *d)
{
	hrtimer_cancel(&d->timer);
	atomic_set(&d->expired, 0);
}

/* The board's HOME slots have their own duty limits, independent of Android. */
static int sec_home_pwm(struct sec_vibrator_drvdata *d, unsigned int percent)
{
	int slot = d->home == SEC_HOME_RELEASE;
	u32 period = d->home_period[slot], peak = d->home_duty[slot];
	u32 neutral = period >> 1;
	u32 scale = d->force_touch_intensity * percent / 100;
	u32 duty;
	int ret;

	if (!period || peak <= neutral || peak > period)
		return -EINVAL;
	duty = neutral + div_u64((u64)(peak - neutral) * scale, MAX_INTENSITY);
	ret = d->vib_ops->set_home_pwm(d->dev, duty, period);
	trace_sec_home("duty_ns", ret ? ret : (int)duty);
	trace_sec_home("pwm_percent", ret ? ret : (int)percent);
	return ret;
}

static void sec_home_stop(struct sec_vibrator_drvdata *d)
{
	if (!d->home)
		return;
	sec_haptic_disarm(d);
	if (!d->suspended) {
		sec_home_pwm(d, 0);
		sec_vibrator_set_enable(d, false);
	}
	d->home = SEC_HOME_CANCEL;
}

/* Start directly in sleepable context. Skip steps missed by a late worker. */
static void sec_home_play(struct sec_vibrator_drvdata *d, bool enable)
{
	u64 now = ktime_get_ns();

	if (!d->home_step)
		d->home_end = now;

	while (d->home_step < SEC_HOME_STAGES) {
		const struct sec_home_step *step =
			&d->home_steps[d->home_step++];

		if (!step->ms)
			break;
		d->home_end += step->ms * NSEC_PER_MSEC;
		if (d->home_end <= now) {
			trace_sec_home("skipped_percent", step->percent);
			continue;
		}
		if (sec_home_pwm(d, step->percent))
			goto stop;
		if (enable) {
			d->timeout = step->ms;
			if (sec_vibrator_set_enable(d, true))
				goto stop;
			trace_sec_home("motor_on", d->home);
			d->home_end = ktime_get_ns() + step->ms * NSEC_PER_MSEC;
		}
		hrtimer_start(&d->timer, ns_to_ktime(d->home_end),
			      HRTIMER_MODE_ABS);
		return;
	}
stop:
	sec_home_stop(d);
}

void sec_haptic_home(enum sec_home_effect effect)
{
	struct sec_vibrator_drvdata *d;

	trace_sec_home("request", effect);
	mutex_lock(&home_lock);
	d = g_ddata;
	if (!d)
		goto out;
	mutex_lock(&d->vib_mutex);
	if (effect == SEC_HOME_CANCEL || !d->force_touch_intensity) {
		sec_home_stop(d);
	} else if (d->android_active) {
		trace_sec_home("android_busy", effect);
	} else if (effect < ARRAY_SIZE(home_defaults) &&
		   d->vib_ops->set_home_pwm) {
		/* Replacing a live pulse needs only a PWM change. */
		bool enable = !d->home;

		sec_haptic_disarm(d);
		memcpy(d->home_steps, home_table[effect],
		       sizeof(d->home_steps));
		d->home = effect;
		d->home_step = 0;
		if (d->suspended)
			d->home_end = ktime_get_boot_ns() +
				      HOME_RESUME_WINDOW_MS * NSEC_PER_MSEC;
		else
			sec_home_play(d, enable);
	}
	mutex_unlock(&d->vib_mutex);
out:
	mutex_unlock(&home_lock);
}
EXPORT_SYMBOL_GPL(sec_haptic_home);

static void timed_output_enable(struct sec_vibrator_drvdata *ddata, unsigned int value)
{
	struct hrtimer *timer = &ddata->timer;

	mutex_lock(&ddata->vib_mutex);
	if (ddata->suspended)
		goto unlock;
	trace_sec_home("android_ms", value);
	sec_home_stop(ddata);
	sec_haptic_disarm(ddata);
	if (ddata->android_active)
		sec_vibrator_haptic_disable(ddata);

	ddata->timeout = min_t(unsigned int, value, MAX_TIMEOUT);
	if (!value) {
		kfree(ddata->pending);
		ddata->pending = NULL;
		ddata->pending_size = 0;
		goto unlock;
	}

	ddata->android_active = true;
	if (ddata->pending) {
		ddata->vib_pac = ddata->pending;
		ddata->packet_size = ddata->pending_size;
		ddata->pending = NULL;
		ddata->pending_size = 0;
		ddata->f_packet_en = true;
		ddata->timeout = ddata->vib_pac[0].time;
		if (sec_vibrator_engine_run_packet(ddata, ddata->vib_pac[0]))
			goto fail;
	} else if (sec_vibrator_haptic_enable(ddata)) {
		goto fail;
	}
	hrtimer_start(timer, ns_to_ktime((u64)ddata->timeout * NSEC_PER_MSEC),
		      HRTIMER_MODE_REL);
	goto unlock;
fail:
	sec_vibrator_haptic_disable(ddata);
unlock:
	mutex_unlock(&ddata->vib_mutex);
}

#ifdef CONFIG_WAKE_GESTURES
void vib_trigger(int value)
{
	mutex_lock(&home_lock);
	if (g_ddata)
		timed_output_enable(g_ddata, value);
	mutex_unlock(&home_lock);
}
#endif

static enum hrtimer_restart haptic_timer_func(struct hrtimer *timer)
{
	struct sec_vibrator_drvdata *ddata
		= container_of(timer, struct sec_vibrator_drvdata, timer);

	atomic_set(&ddata->expired, 1);
	kthread_queue_work(&ddata->kworker, &ddata->kwork);
	return HRTIMER_NORESTART;
}

static void sec_vibrator_work(struct kthread_work *work)
{
	struct sec_vibrator_drvdata *ddata
		= container_of(work, struct sec_vibrator_drvdata, kwork);
	struct hrtimer *timer = &ddata->timer;

	mutex_lock(&ddata->vib_mutex);
	if (!atomic_xchg(&ddata->expired, 0) || ddata->suspended)
		goto unlock_without_vib_off;
	if (ddata->home) {
		sec_home_play(ddata, false);
		goto unlock_without_vib_off;
	}
	if (!ddata->android_active)
		goto unlock_without_vib_off;

	if (ddata->f_packet_en) {
		ddata->packet_cnt++;
		if (ddata->packet_cnt < ddata->packet_size) {
			ddata->timeout = ddata->vib_pac[ddata->packet_cnt].time;
			if (sec_vibrator_engine_run_packet(ddata,
					ddata->vib_pac[ddata->packet_cnt]))
				goto stop;
			hrtimer_start(timer, ns_to_ktime((u64)ddata->timeout * NSEC_PER_MSEC), HRTIMER_MODE_REL);
			goto unlock_without_vib_off;
		} else {
			ddata->f_packet_en = false;
			ddata->packet_cnt = 0;
			ddata->packet_size = 0;
		}
	}

stop:
	sec_vibrator_haptic_disable(ddata);

unlock_without_vib_off:
	mutex_unlock(&ddata->vib_mutex);
}

static inline bool is_valid_params(struct device *dev, struct device_attribute *attr,
	const char *buf, struct sec_vibrator_drvdata *ddata)
{
	if (!dev) {
		pr_err("%s : dev is NULL\n", __func__);
		return false;
	}
	if (!attr) {
		pr_err("%s : attr is NULL\n", __func__);
		return false;
	}
	if (!buf) {
		pr_err("%s : buf is NULL\n", __func__);
		return false;
	}
	if (!ddata) {
		pr_err("%s : ddata is NULL\n", __func__);
		return false;
	}
	return true;
}

static ssize_t intensity_store(struct device *dev, struct device_attribute *attr,
	const char *buf, size_t count)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int intensity = 0, ret = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	ret = kstrtoint(buf, 0, &intensity);
	if (ret) {
		pr_err("%s : fail to get intensity\n", __func__);
		return -EINVAL;
	}

	pr_info("%s %d\n", __func__, intensity);

	if ((intensity < 0) || (intensity > MAX_INTENSITY)) {
		pr_err("[VIB]: %s out of range\n", __func__);
		return -EINVAL;
	}

	mutex_lock(&ddata->vib_mutex);
	ddata->intensity = intensity;
	mutex_unlock(&ddata->vib_mutex);

	return count;
}

static ssize_t intensity_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;
	return snprintf(buf, VIB_BUFSIZE, "intensity: %u\n", READ_ONCE(ddata->intensity));
}

static ssize_t force_touch_intensity_store(struct device *dev, struct device_attribute *attr,
	const char *buf, size_t count)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int intensity = 0, ret = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	ret = kstrtoint(buf, 0, &intensity);
	if (ret) {
		pr_err("fail to get intensity\n");
		return -EINVAL;
	}

	pr_debug("%s %d\n", __func__, intensity);

	if ((intensity < 0) || (intensity > MAX_INTENSITY)) {
		pr_err("[VIB]: %s out of range\n", __func__);
		return -EINVAL;
	}

	mutex_lock(&ddata->vib_mutex);
	ddata->force_touch_intensity = intensity;
	if (!intensity)
		sec_home_stop(ddata);
	mutex_unlock(&ddata->vib_mutex);

	return count;
}
static ssize_t force_touch_intensity_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;
	return snprintf(buf, VIB_BUFSIZE,
		"force touch intensity: %u\n", READ_ONCE(ddata->force_touch_intensity));
}

static ssize_t multi_freq_store(struct device *dev, struct device_attribute *attr,
	const char *buf, size_t count)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int num, ret;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	ret = kstrtoint(buf, 0, &num);
	if (ret) {
		pr_err("fail to get frequency\n");
		return -EINVAL;
	}

	pr_info("%s %d\n", __func__, num);

	mutex_lock(&ddata->vib_mutex);
	ddata->frequency = num;
	mutex_unlock(&ddata->vib_mutex);

	return count;
}

static ssize_t multi_freq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;
	return snprintf(buf, VIB_BUFSIZE, "frequency: %d\n", READ_ONCE(ddata->frequency));
}

/* Stage the next Android sequence without editing a running packet. */
static ssize_t haptic_engine_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct sec_vibrator_drvdata *d = dev_get_drvdata(dev);
	struct vib_packet *packets = NULL;
	int fields, i, n, used;

	if (sscanf(buf, "%6d%n", &fields, &used) != 1 || fields < 0 ||
	    fields > PACKET_MAX_SIZE * VIB_PACKET_MAX || fields % VIB_PACKET_MAX)
		return -EINVAL;
	buf += used;
	n = fields / VIB_PACKET_MAX;
	if (n) {
		packets = kcalloc(n, sizeof(*packets), GFP_KERNEL);
		if (!packets)
			return -ENOMEM;
	}
	for (i = 0; i < n; i++) {
		struct vib_packet *p = &packets[i];

		if (sscanf(buf, " %6d %6d %6d %6d%n", &p->time, &p->intensity,
			   &p->freq, &p->overdrive, &used) != 4 || p->time < 0) {
			kfree(packets);
			return -EINVAL;
		}
		buf += used;
	}
	mutex_lock(&d->vib_mutex);
	kfree(d->pending);
	d->pending = packets;
	d->pending_size = n;
	mutex_unlock(&d->vib_mutex);
	return count;
}

static ssize_t haptic_engine_show(struct device *dev, struct device_attribute *attr,
				  char *buf)
{
	struct sec_vibrator_drvdata *d = dev_get_drvdata(dev);
	struct vib_packet *packets;
	int i, n, len = 0;

	mutex_lock(&d->vib_mutex);
	packets = d->pending ? d->pending : d->vib_pac;
	n = d->pending ? d->pending_size : d->packet_size;
	for (i = 0; i < n && len + 4 * VIB_BUFSIZE < PAGE_SIZE; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%u,%u,%u,%u,",
				 packets[i].time, packets[i].intensity,
				 packets[i].freq, packets[i].overdrive);
	mutex_unlock(&d->vib_mutex);
	return len;
}

static ssize_t cp_trigger_index_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->get_cp_trigger_index)
		return -ENOSYS;

	ret = ddata->vib_ops->get_cp_trigger_index(ddata->dev, buf);

	return ret;
}

static ssize_t cp_trigger_index_store(struct device *dev, struct device_attribute *attr,
	const char *buf, size_t count)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;
	unsigned int index;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->set_cp_trigger_index)
		return -ENOSYS;

	ret = kstrtou32(buf, 10, &index);
	if (ret)
		return -EINVAL;

	ddata->index = index;

	ret = ddata->vib_ops->set_cp_trigger_index(ddata->dev, buf);
	if (ret < 0)
		pr_err("%s error(%d)\n", __func__, ret);

	return count;
}

static ssize_t cp_trigger_queue_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->get_cp_trigger_queue)
		return -ENOSYS;

	ret = ddata->vib_ops->get_cp_trigger_queue(ddata->dev, buf);
	if (ret < 0)
		pr_err("%s error(%d)\n", __func__, ret);

	return ret;
}

static ssize_t cp_trigger_queue_store(struct device *dev, struct device_attribute *attr,
	const char *buf, size_t count)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->set_cp_trigger_queue)
		return -ENOSYS;

	ret = ddata->vib_ops->set_cp_trigger_queue(ddata->dev, buf);
	if (ret < 0)
		pr_err("%s error(%d)\n", __func__, ret);

	return count;
}

static ssize_t pwle_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->get_pwle)
		return -ENOSYS;

	ret = ddata->vib_ops->get_pwle(ddata->dev, buf);
	if (ret < 0)
		pr_err("%s error(%d)\n", __func__, ret);

	return ret;
}

static ssize_t pwle_store(struct device *dev, struct device_attribute *attr,
	const char *buf, size_t count)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->set_pwle)
		return -ENOSYS;

	ret = ddata->vib_ops->set_pwle(ddata->dev, buf);
	if (ret < 0)
		pr_err("%s error(%d)\n", __func__, ret);

	return count;
}

static ssize_t virtual_composite_indexes_show(struct device *dev, struct device_attribute *attr,
	char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->get_virtual_composite_indexes)
		return -ENOSYS;

	ret = ddata->vib_ops->get_virtual_composite_indexes(ddata->dev, buf);
	if (ret < 0)
		pr_err("%s error(%d)\n", __func__, ret);

	return ret;
}

static ssize_t virtual_pwle_indexes_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->get_virtual_pwle_indexes)
		return -ENOSYS;

	ret = ddata->vib_ops->get_virtual_pwle_indexes(ddata->dev, buf);
	if (ret < 0)
		pr_err("%s error(%d)\n", __func__, ret);

	return ret;
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	struct hrtimer *timer = &ddata->timer;
	int remaining = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	mutex_lock(&ddata->vib_mutex);
	if (ddata->android_active && hrtimer_active(timer)) {
		ktime_t remain = hrtimer_get_remaining(timer);
		struct timeval t = ktime_to_timeval(remain);

		remaining = t.tv_sec * 1000 + t.tv_usec / 1000;
	}
	mutex_unlock(&ddata->vib_mutex);
	return sprintf(buf, "%d\n", remaining);
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
	const char *buf, size_t size)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int value;
	int ret;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	ret = kstrtoint(buf, 0, &value);
	if (ret != 0)
		return -EINVAL;

	if (value < 0)
		return -EINVAL;
	timed_output_enable(ddata, value);
	return size;
}

static ssize_t motor_type_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->get_motor_type)
		return snprintf(buf, VIB_BUFSIZE, "NONE\n");

	ret = ddata->vib_ops->get_motor_type(ddata->dev, buf);

	return ret;
}

static ssize_t use_sep_index_store(struct device *dev, struct device_attribute *attr,
	const char *buf, size_t size)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;
	bool use_sep_index;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	ret = kstrtobool(buf, &use_sep_index);
	if (ret < 0) {
		pr_err("%s kstrtobool error : %d\n", __func__, ret);
		goto err;
	}

	pr_info("%s use_sep_index:%d\n", __func__, use_sep_index);

	if (ddata->vib_ops->set_use_sep_index) {
		ret = ddata->vib_ops->set_use_sep_index(ddata->dev, use_sep_index);
		if (ret) {
			pr_err("%s set_use_sep_index error : %d\n", __func__, ret);
			goto err;
		}
	} else {
		pr_info("%s this model doesn't need use_sep_index\n", __func__);
	}
err:
	return ret ? ret : size;
}

static ssize_t num_waves_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->get_num_waves)
		return -ENOSYS;

	ret = ddata->vib_ops->get_num_waves(ddata->dev, buf);

	return ret;
}

static ssize_t array2str(char *buf, int *values, int size)
{
	int i, len = 0;

	if (!values || size < 1 || size > kMaxHapticStepSize)
		return -EINVAL;
	for (i = 0; i < size; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%d%c",
				 values[i], i + 1 == size ? '\n' : ',');
	return len;
}

static ssize_t intensities_show(struct device *dev,
			struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int *arr_intensity = NULL;
	int ret = 0, step_size = 0;

	pr_info("%s\n", __func__);

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->get_step_size || !ddata->vib_ops->get_intensities)
		return -EOPNOTSUPP;

	ret = ddata->vib_ops->get_step_size(ddata->dev, &step_size);
	if (ret)
		return -EINVAL;

	arr_intensity = kmalloc_array(kMaxHapticStepSize, sizeof(int), GFP_KERNEL);
	if (!arr_intensity)
		return -ENOMEM;

	if ((step_size > 0) && (step_size < kMaxHapticStepSize)) {
		ret = ddata->vib_ops->get_intensities(ddata->dev, arr_intensity);
		if (ret) {
			ret = -EINVAL;
			goto err_arr_alloc;
		}
		ret = array2str(buf, arr_intensity, step_size);
	} else {
		ret = -EINVAL;
	}

err_arr_alloc:
	kfree(arr_intensity);
	return ret;
}

static ssize_t haptic_intensities_show(struct device *dev,
			struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int *arr_intensity = NULL;
	int ret = 0, step_size = 0;

	pr_info("%s\n", __func__);

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->get_step_size || !ddata->vib_ops->get_haptic_intensities)
		return -EOPNOTSUPP;

	ret = ddata->vib_ops->get_step_size(ddata->dev, &step_size);
	if (ret)
		return -EINVAL;

	arr_intensity = kmalloc_array(kMaxHapticStepSize, sizeof(int), GFP_KERNEL);
	if (!arr_intensity)
		return -ENOMEM;

	if ((step_size > 0) && (step_size < kMaxHapticStepSize)) {
		ret = ddata->vib_ops->get_haptic_intensities(ddata->dev, arr_intensity);
		if (ret) {
			ret = -EINVAL;
			goto err_arr_alloc;
		}
		ret = array2str(buf, arr_intensity, step_size);
	} else {
		ret = -EINVAL;
	}

err_arr_alloc:
	kfree(arr_intensity);
	return ret;
}

static ssize_t haptic_durations_show(struct device *dev,
			struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int *arr_duration = NULL;
	int ret = 0, step_size = 0;

	pr_info("%s\n", __func__);

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->get_step_size || !ddata->vib_ops->get_haptic_durations)
		return -EOPNOTSUPP;

	ret = ddata->vib_ops->get_step_size(ddata->dev, &step_size);
	if (ret)
		return -EINVAL;

	arr_duration = kmalloc_array(kMaxHapticStepSize, sizeof(int), GFP_KERNEL);
	if (!arr_duration)
		return -ENOMEM;

	if ((step_size > 0) && (step_size < kMaxHapticStepSize)) {
		ret = ddata->vib_ops->get_haptic_durations(ddata->dev, arr_duration);
		if (ret) {
			ret = -EINVAL;
			goto err_arr_alloc;
		}
		ret = array2str(buf, arr_duration, step_size);
	} else {
		ret = -EINVAL;
	}

err_arr_alloc:
	kfree(arr_duration);
	return ret;
}

static int get_event_index_by_command(char *cur_cmd)
{
	int cmd_idx;

	for (cmd_idx = 0; cmd_idx < EVENT_CMD_MAX; cmd_idx++) {
		if (!strcmp(cur_cmd, sec_vib_event_cmd[cmd_idx]))
			return cmd_idx;
	}

	return EVENT_CMD_NONE;
}

static ssize_t event_cmd_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);

	pr_info("%s event: %s\n", __func__, vib_event_cmd);

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	return snprintf(buf, MAX_STR_LEN_EVENT_CMD, "%s\n", vib_event_cmd);
}

static ssize_t event_cmd_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct sec_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	char *cmd;
	int ret = 0;
	int event_idx;

	if (!is_valid_params(dev, attr, buf, ddata))
		return -ENODATA;

	if (!ddata->vib_ops->set_event_cmd)
		return -ENOSYS;

	if (count > MAX_STR_LEN_EVENT_CMD) {
		pr_err("%s: size(%zu) is too long.\n", __func__, count);
		goto error;
	}

	cmd = kzalloc(count + 1, GFP_KERNEL);
	if (!cmd)
		goto error;

	ret = sscanf(buf, "%s", cmd);
	if (ret != 1)
		goto error1;

	event_idx = get_event_index_by_command(cmd);

	pr_info("%s: event: %s(%d)\n", __func__, cmd, event_idx);

	ret = ddata->vib_ops->set_event_cmd(ddata->dev, event_idx);
	if (ret)
		pr_err("%s error(%d)\n", __func__, ret);

	sscanf(cmd, "%s", vib_event_cmd);

error1:
	kfree(cmd);
error:
	return count;
}

static DEVICE_ATTR_RW(haptic_engine);
static DEVICE_ATTR_RW(multi_freq);
static DEVICE_ATTR_RW(intensity);
static DEVICE_ATTR_RW(force_touch_intensity);
static DEVICE_ATTR_RW(cp_trigger_index);
static DEVICE_ATTR_RW(cp_trigger_queue);
static DEVICE_ATTR_RW(pwle);
static DEVICE_ATTR_RO(virtual_composite_indexes);
static DEVICE_ATTR_RO(virtual_pwle_indexes);
static DEVICE_ATTR_RW(enable);
static DEVICE_ATTR_RO(motor_type);
static DEVICE_ATTR_WO(use_sep_index);
static DEVICE_ATTR_RO(num_waves);
static DEVICE_ATTR_RO(intensities);
static DEVICE_ATTR_RO(haptic_intensities);
static DEVICE_ATTR_RO(haptic_durations);
static DEVICE_ATTR_RW(event_cmd);

static struct attribute *sec_vibrator_attributes[] = {
	&dev_attr_enable.attr,
	&dev_attr_motor_type.attr,
	&dev_attr_use_sep_index.attr,
	NULL,
};

static struct attribute_group sec_vibrator_attr_group = {
	.attrs = sec_vibrator_attributes,
};

static struct attribute *multi_freq_attributes[] = {
	&dev_attr_haptic_engine.attr,
	&dev_attr_multi_freq.attr,
	NULL,
};

static struct attribute_group multi_freq_attr_group = {
	.attrs = multi_freq_attributes,
};

static struct attribute *cp_trigger_attributes[] = {
	&dev_attr_haptic_engine.attr,
	&dev_attr_num_waves.attr,
	&dev_attr_cp_trigger_index.attr,
	&dev_attr_cp_trigger_queue.attr,
	NULL,
};

static struct attribute_group cp_trigger_attr_group = {
	.attrs = cp_trigger_attributes,
};

static struct attribute *pwle_attributes[] = {
	&dev_attr_pwle.attr,
	&dev_attr_virtual_composite_indexes.attr,
	&dev_attr_virtual_pwle_indexes.attr,
	NULL,
};

static struct attribute_group pwle_attr_group = {
	.attrs = pwle_attributes,
};

int sec_vibrator_register(struct sec_vibrator_drvdata *ddata)
{
	struct task_struct *kworker_task;
	int ret = 0;

	if (!ddata) {
		pr_err("%s no ddata\n", __func__);
		return -ENODEV;
	}

	ddata->intensity = MAX_INTENSITY;
	ddata->force_touch_intensity = MAX_INTENSITY;
	ddata->frequency = FREQ_ALERT;

	mutex_init(&ddata->vib_mutex);
	kthread_init_worker(&ddata->kworker);
	kworker_task = kthread_run(kthread_worker_fn, &ddata->kworker, "sec_vibrator");

	if (IS_ERR(kworker_task)) {
		pr_err("Failed to create message pump task\n");
		ret = -ENOMEM;
		goto err_kthread;
	}

	ddata->worker_task = kworker_task;
	kthread_init_work(&ddata->kwork, sec_vibrator_work);
	hrtimer_init(&ddata->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	ddata->timer.function = haptic_timer_func;

	/* create /sys/class/timed_output/vibrator */
	ddata->to_class = class_create(THIS_MODULE, "timed_output");
	if (IS_ERR(ddata->to_class)) {
		ret = PTR_ERR(ddata->to_class);
		goto err_class_create;
	}
	ddata->to_dev = device_create(ddata->to_class, NULL, MKDEV(0, 0), ddata, "vibrator");
	if (IS_ERR(ddata->to_dev)) {
		ret = PTR_ERR(ddata->to_dev);
		goto err_device_create;
	}

	ret = sysfs_create_group(&ddata->to_dev->kobj, &sec_vibrator_attr_group);
	if (ret) {
		ret = -ENODEV;
		pr_err("Failed to create sysfs1 %d\n", ret);
		goto err_sysfs1;
	}

	if (ddata->vib_ops->set_intensity) {
		ret = sysfs_create_file(&ddata->to_dev->kobj, &dev_attr_intensity.attr);
		if (ret) {
			ret = -ENODEV;
			pr_err("Failed to create sysfs2 %d\n", ret);
			goto err_sysfs2;
		}

		ret = sysfs_create_file(&ddata->to_dev->kobj, &dev_attr_force_touch_intensity.attr);
		if (ret) {
			ret = -ENODEV;
			pr_err("Failed to create sysfs3 %d\n", ret);
			goto err_sysfs3;
		}

	}

	if (ddata->vib_ops->set_frequency) {
		ret = sysfs_create_group(&ddata->to_dev->kobj, &multi_freq_attr_group);
		if (ret) {
			ret = -ENODEV;
			pr_err("Failed to create sysfs4 %d\n", ret);
			goto err_sysfs4;
		}

	}

	if (ddata->vib_ops->set_cp_trigger_index) {
		ret = sysfs_create_group(&ddata->to_dev->kobj, &cp_trigger_attr_group);
		if (ret) {
			ret = -ENODEV;
			pr_err("Failed to create sysfs5 %d\n", ret);
			goto err_sysfs5;
		}

	}

	if (ddata->vib_ops->set_pwle) {
		ret = sysfs_create_group(&ddata->to_dev->kobj, &pwle_attr_group);
		if (ret) {
			ret = -ENODEV;
			pr_err("Failed to create sysfs6 %d\n", ret);
			goto err_sysfs6;
		}

	}

	if (ddata->vib_ops->set_event_cmd) {
		/* initialize event_cmd string for HAL init */
		strlcpy(vib_event_cmd, ddata->event_cmd, sizeof(vib_event_cmd));
		pr_info("%s: vib_event_cmd: %s\n", __func__, vib_event_cmd);

		ret = sysfs_create_file(&ddata->to_dev->kobj, &dev_attr_event_cmd.attr);
		if (ret) {
			ret = -ENODEV;
			pr_err("Failed to create sysfs7 %d\n", ret);
			goto err_sysfs7;
		}
	}

	if (ddata->vib_ops->get_calibration && ddata->vib_ops->get_calibration(ddata->dev)) {
		if (ddata->vib_ops->get_intensities) {
			ret = sysfs_create_file(&ddata->to_dev->kobj, &dev_attr_intensities.attr);
			if (ret) {
				ret = -ENODEV;
				pr_err("Failed to create intensities %d\n", ret);
				goto err_cal1;
			}
		}

		if (ddata->vib_ops->get_haptic_intensities) {
			ret = sysfs_create_file(&ddata->to_dev->kobj, &dev_attr_haptic_intensities.attr);
			if (ret) {
				ret = -ENODEV;
				pr_err("Failed to create haptic_intensities %d\n", ret);
				goto err_cal2;
			}
		}

		if (ddata->vib_ops->get_haptic_durations) {
			ret = sysfs_create_file(&ddata->to_dev->kobj, &dev_attr_haptic_durations.attr);
			if (ret) {
				ret = -ENODEV;
				pr_err("Failed to create haptic_intensities %d\n", ret);
				goto err_cal3;
			}
		}
	}

	pr_info("%s done\n", __func__);

	ddata->is_registered = true;
	mutex_lock(&home_lock);
#ifdef CONFIG_DEBUG_FS
	memcpy(home_table, home_defaults, sizeof(home_table));
#endif
	g_ddata = ddata;
	mutex_unlock(&home_lock);
#ifdef CONFIG_DEBUG_FS
	home_debugfs = debugfs_create_file("sec_home_profiles", 0600, NULL,
					  NULL, &home_fops);
#endif

	return ret;

err_cal3:
	if (ddata->vib_ops->get_calibration && ddata->vib_ops->get_calibration(ddata->dev)) {
		if (ddata->vib_ops->get_haptic_intensities)
			sysfs_remove_file(&ddata->to_dev->kobj, &dev_attr_haptic_intensities.attr);
	}
err_cal2:
	if (ddata->vib_ops->get_calibration && ddata->vib_ops->get_calibration(ddata->dev)) {
		if (ddata->vib_ops->get_intensities)
			sysfs_remove_file(&ddata->to_dev->kobj, &dev_attr_intensities.attr);
	}
err_cal1:
	if (ddata->vib_ops->set_event_cmd)
		sysfs_remove_file(&ddata->to_dev->kobj, &dev_attr_event_cmd.attr);
err_sysfs7:
	if (ddata->vib_ops->set_pwle)
		sysfs_remove_group(&ddata->to_dev->kobj, &pwle_attr_group);
err_sysfs6:
	if (ddata->vib_ops->set_cp_trigger_index)
		sysfs_remove_group(&ddata->to_dev->kobj, &cp_trigger_attr_group);
err_sysfs5:
	if (ddata->vib_ops->set_frequency)
		sysfs_remove_group(&ddata->to_dev->kobj, &multi_freq_attr_group);
err_sysfs4:
	if (ddata->vib_ops->set_intensity)
		sysfs_remove_file(&ddata->to_dev->kobj, &dev_attr_force_touch_intensity.attr);
err_sysfs3:
	if (ddata->vib_ops->set_intensity)
		sysfs_remove_file(&ddata->to_dev->kobj, &dev_attr_intensity.attr);
err_sysfs2:
	sysfs_remove_group(&ddata->to_dev->kobj, &sec_vibrator_attr_group);
err_sysfs1:
	device_destroy(ddata->to_class, MKDEV(0, 0));
err_device_create:
	class_destroy(ddata->to_class);
err_class_create:
	sec_vibrator_suspend(ddata);
	kthread_stop(ddata->worker_task);
err_kthread:
	mutex_destroy(&ddata->vib_mutex);
	return ret;
}
EXPORT_SYMBOL_GPL(sec_vibrator_register);

void sec_vibrator_suspend(struct sec_vibrator_drvdata *d)
{
	mutex_lock(&d->vib_mutex);
	sec_home_stop(d);
	sec_haptic_disarm(d);
	if (d->android_active)
		sec_vibrator_haptic_disable(d);
	kfree(d->pending);
	d->pending = NULL;
	d->pending_size = 0;
	d->suspended = true;
	mutex_unlock(&d->vib_mutex);
	kthread_flush_work(&d->kwork);
}

void sec_vibrator_resume(struct sec_vibrator_drvdata *d)
{
	mutex_lock(&d->vib_mutex);
	if (!d->suspended)
		goto out;
	d->suspended = false;
	if (d->home) {
		if (ktime_get_boot_ns() >= d->home_end)
			d->home = SEC_HOME_CANCEL;
		else
			sec_home_play(d, true);
	}
out:
	mutex_unlock(&d->vib_mutex);
}

int sec_vibrator_unregister(struct sec_vibrator_drvdata *ddata)
{
	if (!ddata || !ddata->is_registered) {
		pr_info("%s: sec_vibrator not registered, just return\n", __func__);
		return -ENODEV;
	}

	mutex_lock(&home_lock);
	g_ddata = NULL;
	mutex_unlock(&home_lock);
#ifdef CONFIG_DEBUG_FS
	if (!IS_ERR_OR_NULL(home_debugfs))
		debugfs_remove(home_debugfs);
#endif
	/* Remove all attributes and drain in-flight sysfs operations first. */
	device_destroy(ddata->to_class, MKDEV(0, 0));
	class_destroy(ddata->to_class);
	sec_vibrator_suspend(ddata);
	kthread_stop(ddata->worker_task);
	ddata->is_registered = false;
	mutex_destroy(&ddata->vib_mutex);
	return 0;
}
EXPORT_SYMBOL_GPL(sec_vibrator_unregister);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("sec vibrator driver");
