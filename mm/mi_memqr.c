// SPDX-License-Identifier: GPL-2.0-only
/*
 * mi_memqr - fast-reclaim policy for MIUI critical processes.
 */
#include <linux/module.h>
#include <linux/mm.h>
#include <linux/scan_balance.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/string.h>
#include <linux/vmstat.h>
#include <trace/hooks/vmscan.h>

#define MI_MEMQR_FILE_PAGES_THRESHOLD	(640UL * 1024 * 1024 / PAGE_SIZE)
#define MI_MEMQR_LOW_FREE_PAGES		(4UL * 1024 * 1024 / PAGE_SIZE)

static bool mi_memqr_is_swapon(const struct task_struct *task)
{
	return strncmp(task->comm, "swapon01", TASK_COMM_LEN) == 0;
}

static bool mi_memqr_is_integrated(const struct task_struct *task)
{
	return strstr(task->comm, "MiuiIntegratedM") != NULL;
}

static bool mi_memqr_is_critical(const struct task_struct *task)
{
	const char *comm = task->comm;

	if (strstr(comm, "MiuiIntegratedM") || mi_memqr_is_swapon(task))
		return false;

	return strstr(comm, "com.android.systemui") != NULL ||
	       strstr(comm, "ndroid.systemui") != NULL ||
	       strstr(comm, "com.miui.home") != NULL;
}

static bool mi_memqr_reclaim_target(void)
{
	struct task_struct *task = current;
	bool critical = false;

	if (task->flags & (PF_KTHREAD | PF_KSWAPD))
		return false;

	if (mi_memqr_is_critical(task))
		critical = true;
	else if (task->group_leader && task->group_leader != task &&
		 mi_memqr_is_critical(task->group_leader))
		critical = true;

	if (!critical || mi_memqr_is_integrated(task) ||
	    mi_memqr_is_swapon(task))
		return false;

	{
		unsigned long file_pages = global_node_page_state(NR_ACTIVE_FILE) +
					   global_node_page_state(NR_INACTIVE_FILE);
		unsigned long free_pages = global_zone_page_state(NR_FREE_PAGES);

		return file_pages >= MI_MEMQR_FILE_PAGES_THRESHOLD ||
		       free_pages <= MI_MEMQR_LOW_FREE_PAGES;
	}
}

static void mi_memqr_tune_scan_type(void *unused, enum scan_balance *scan_type)
{
	if (scan_type && mi_memqr_reclaim_target())
		*scan_type = SCAN_NO;
}

static void mi_memqr_shrink_slab_bypass(void *unused, gfp_t gfp_mask,
					int nid, struct mem_cgroup *memcg,
					int priority, bool *bypass)
{
	if (bypass && mi_memqr_reclaim_target())
		*bypass = true;
}

static int __init mi_memqr_init(void)
{
	int ret;

	ret = register_trace_android_vh_tune_scan_type(
		mi_memqr_tune_scan_type, NULL);
	if (ret) {
		pr_err("mi_memqr: failed to register tune_scan_type hook: %d\n", ret);
		return ret;
	}

	ret = register_trace_android_vh_shrink_slab_bypass(
		mi_memqr_shrink_slab_bypass, NULL);
	if (ret) {
		pr_err("mi_memqr: failed to register shrink_slab_bypass hook: %d\n", ret);
		unregister_trace_android_vh_tune_scan_type(
			mi_memqr_tune_scan_type, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}

	return 0;
}

static void __exit mi_memqr_exit(void)
{
	unregister_trace_android_vh_tune_scan_type(
		mi_memqr_tune_scan_type, NULL);
	unregister_trace_android_vh_shrink_slab_bypass(
		mi_memqr_shrink_slab_bypass, NULL);
	tracepoint_synchronize_unregister();
}

module_init(mi_memqr_init);
module_exit(mi_memqr_exit);

MODULE_DESCRIPTION("memory");
MODULE_LICENSE("GPL");
