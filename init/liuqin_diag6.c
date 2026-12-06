// SPDX-License-Identifier: GPL-2.0
/*
 * liuqin diag6: two independent liveness channels plus a pstore breadcrumb.
 *
 * The r12/r13 boots stopped printing at ~9.3-10.1s with no panic, no oops and
 * no softlockup line, and the device then reset.  That pattern is a hard lockup
 * (or an external reset) that the current configuration cannot report, because
 * CONFIG_HARDLOCKUP_DETECTOR is off.  This file adds:
 *
 *   - a pinned hardirq hrtimer heartbeat on the boot CPU.  It stops printing if
 *     that CPU has interrupts disabled for good.
 *   - a kthread heartbeat, which stops if the scheduler or process context dies.
 *   - a breadcrumb at late_initcall so we know the diag build actually ran.
 *
 * All output is KERN_EMERG so it survives loglevel=3 and reaches fbcon.
 */
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/printk.h>
#include <linux/delay.h>

static struct hrtimer liuqin_hb_timer;
static unsigned int liuqin_hb_hard;
static unsigned int liuqin_hb_soft;

static enum hrtimer_restart liuqin_hb_hard_fn(struct hrtimer *timer)
{
	pr_emerg("LIUQIN>> hb-hard %u j=%lu\n", liuqin_hb_hard++, jiffies);
	hrtimer_forward_now(timer, ms_to_ktime(1000));
	return HRTIMER_RESTART;
}

static int liuqin_hb_soft_fn(void *data)
{
	while (!kthread_should_stop()) {
		msleep(1000);
		pr_emerg("LIUQIN>> hb-soft %u j=%lu\n", liuqin_hb_soft++, jiffies);
	}
	return 0;
}

static int __init liuqin_diag6_init(void)
{
	struct task_struct *task;

	hrtimer_init(&liuqin_hb_timer, CLOCK_MONOTONIC,
		     HRTIMER_MODE_REL_PINNED_HARD);
	liuqin_hb_timer.function = liuqin_hb_hard_fn;
	hrtimer_start(&liuqin_hb_timer, ms_to_ktime(1000),
		      HRTIMER_MODE_REL_PINNED_HARD);

	task = kthread_run(liuqin_hb_soft_fn, NULL, "liuqin_hb");
	pr_emerg("LIUQIN>> diag6 armed hrtimer=%d kthread=%d\n",
		 hrtimer_active(&liuqin_hb_timer) ? 1 : 0, task ? 0 : -1);
	return 0;
}
late_initcall(liuqin_diag6_init);
