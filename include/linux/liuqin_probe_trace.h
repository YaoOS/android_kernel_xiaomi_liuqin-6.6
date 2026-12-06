/* SPDX-License-Identifier: GPL-2.0-only */
/* Bring-up initialization checkpoints; compiled out for production. */
#ifndef _LINUX_LIUQIN_PROBE_TRACE_H
#define _LINUX_LIUQIN_PROBE_TRACE_H

#include <linux/device.h>
#include <linux/printk.h>
#include <linux/string.h>

/*
 * These hooks printed hundreds of "liuqin-init-trace" lines on every boot
 * (the cmdline even enabled them for UFS/platform/DWC3).  They are kept as
 * no-ops so the call sites stay reviewable, but they must not log or expose
 * a module parameter in a release kernel.
 */
static const bool liuqin_probe_trace = false;

/*
 * diag5: the hooks are real again, but only for the UFS platform device
 * (dev_name contains "ufshc", i.e. 1d84000.ufshc). Every other device stays
 * silent, so the console is not flooded and the UFS probe path is visible.
 */
static inline bool liuqin_trace_ufs(struct device *dev)
{
	return dev && strstr(dev_name(dev), "ufshc");
}

static inline void liuqin_probe_enter(struct device *dev, const char *stage)
{
	if (liuqin_trace_ufs(dev))
		pr_emerg("LIUQIN>> ufs-stage > %s\n", stage);
}

static inline void liuqin_probe_return(struct device *dev, const char *stage,
				       int ret)
{
	if (liuqin_trace_ufs(dev))
		pr_emerg("LIUQIN>> ufs-stage < %s = %d\n", stage, ret);
}

static inline void liuqin_probe_return_void(struct device *dev,
					    const char *stage)
{
	if (liuqin_trace_ufs(dev))
		pr_emerg("LIUQIN>> ufs-stage < %s\n", stage);
}

static inline void liuqin_probe_return_bool(struct device *dev,
					    const char *stage, bool result)
{
	if (liuqin_trace_ufs(dev))
		pr_emerg("LIUQIN>> ufs-stage < %s = %d\n", stage, result);
}

#endif /* _LINUX_LIUQIN_PROBE_TRACE_H */
