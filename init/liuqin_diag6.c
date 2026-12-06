// SPDX-License-Identifier: GPL-2.0
/*
 * liuqin diag6: per-CPU liveness channels, a fast lockup monitor and pstore
 * breadcrumbs.
 *
 * The r12/r13 boots stopped printing at ~9.3-10.1s with no panic, no oops and
 * no softlockup line, and the device then reset.  CONFIG_HARDLOCKUP_DETECTOR was
 * off, so a hard lockup could never be reported.  This build turns the kernel
 * detector on (nmi_watchdog=panic on the cmdline) and adds a much faster local
 * monitor so the report still lands before the qcom hardware watchdog fires:
 *
 *   - every online CPU gets a pinned hardirq hrtimer that only bumps a counter
 *     and a jiffies stamp (silent, so the panel is not flooded);
 *   - CPU0 additionally prints a one-second heartbeat so a photograph shows
 *     whether the kernel is still alive;
 *   - one unpinned kthread checks every CPU's stamp twice a second and calls
 *     panic() when one has not advanced for 1.5s.  panic() runs pstore_dump, so
 *     the reason also survives into ramoops for the next boot.
 *
 * All output is KERN_EMERG so it survives loglevel=3 and reaches fbcon.
 */
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/percpu.h>
#include <linux/printk.h>
#include <linux/delay.h>
#include <linux/smp.h>
#include <linux/panic.h>
#include <linux/sched/debug.h>
#include <linux/sched.h>

/*
 * kernel/hung_task.c exposes only the timeout as a global; hung_task_panic and
 * the check interval are static and there is no __setup() for any of them, so
 * they cannot be armed from the cmdline.  Arm the timeout from here instead:
 * after five seconds in TASK_UNINTERRUPTIBLE the detector prints the blocked
 * task and its stack with sched_show_task(), which is the only way this arm64
 * tree can show what a wedged probe thread is waiting on -- arch_trigger_cpumask
 * _backtrace() is not implemented here, so every trigger_*_backtrace() helper is
 * a stub and the NMI path cannot dump a hard-locked CPU.
 */
extern unsigned long sysctl_hung_task_timeout_secs;

#define LIUQIN_HB_PERIOD_MS	1000
#define LIUQIN_WATCH_PERIOD_MS	500
#define LIUQIN_HB_STALL_JIFFIES	(HZ * 5 / 2)

static DEFINE_PER_CPU(struct hrtimer, liuqin_hb_timer);
static DEFINE_PER_CPU(atomic_t, liuqin_hb_count);
static DEFINE_PER_CPU(unsigned long, liuqin_hb_last);

static enum hrtimer_restart liuqin_hb_fn(struct hrtimer *timer)
{
	atomic_inc(this_cpu_ptr(&liuqin_hb_count));
	WRITE_ONCE(*this_cpu_ptr(&liuqin_hb_last), jiffies);
	if (smp_processor_id() == 0)
		pr_emerg("LIUQIN>> hb cpu0 n=%d j=%lu\n",
			 atomic_read(this_cpu_ptr(&liuqin_hb_count)), jiffies);
	hrtimer_forward_now(timer, ms_to_ktime(LIUQIN_HB_PERIOD_MS));
	return HRTIMER_RESTART;
}

static void liuqin_hb_start_cpu(void *unused)
{
	struct hrtimer *timer = this_cpu_ptr(&liuqin_hb_timer);

	WRITE_ONCE(*this_cpu_ptr(&liuqin_hb_last), jiffies);
	hrtimer_init(timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED_HARD);
	timer->function = liuqin_hb_fn;
	hrtimer_start(timer, ms_to_ktime(LIUQIN_HB_PERIOD_MS),
		      HRTIMER_MODE_REL_PINNED_HARD);
}

static int liuqin_watch_fn(void *data)
{
	int cpu;

	while (!kthread_should_stop()) {
		msleep(LIUQIN_WATCH_PERIOD_MS);
		for_each_online_cpu(cpu) {
			unsigned long last = READ_ONCE(*per_cpu_ptr(&liuqin_hb_last, cpu));

			if (jiffies - last > LIUQIN_HB_STALL_JIFFIES) {
				pr_emerg("LIUQIN>> fast-lockup cpu%d stalled j=%lu last=%lu\n",
					 cpu, jiffies, last);
				pr_emerg("LIUQIN>> dumping TASK_UNINTERRUPTIBLE tasks\n");
				show_state_filter(TASK_UNINTERRUPTIBLE);
				panic("LIUQIN fast lockup: cpu%d heartbeat stalled", cpu);
			}
		}
	}
	return 0;
}

static int __init liuqin_diag6_init(void)
{
	struct task_struct *task;

	sysctl_hung_task_timeout_secs = 5;
	on_each_cpu(liuqin_hb_start_cpu, NULL, 1);
	task = kthread_run(liuqin_watch_fn, NULL, "liuqin_watch");
	pr_emerg("LIUQIN>> diag6 armed cpus=%d watcher=%d hung_task=%lus\n",
		 num_online_cpus(), task ? 0 : -1, sysctl_hung_task_timeout_secs);
	return 0;
}
late_initcall(liuqin_diag6_init);
