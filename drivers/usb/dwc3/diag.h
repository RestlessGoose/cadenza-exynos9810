/* SPDX-License-Identifier: GPL-2.0 */
/* Temporary UART diagnostics for USB power and gadget transitions. */
#ifndef __DWC3_CADENZA_DIAG_H
#define __DWC3_CADENZA_DIAG_H

#include <linux/device.h>

#define dwc3_diag(dev, fmt, ...) \
	dev_info_ratelimited(dev, "CADENZA_USB_DIAG: " fmt, ##__VA_ARGS__)

static inline int dwc3_diag_pm_usage(struct device *dev)
{
#ifdef CONFIG_PM
	return atomic_read(&dev->power.usage_count);
#else
	return -1;
#endif
}

#endif
