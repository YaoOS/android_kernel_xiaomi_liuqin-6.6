// SPDX-License-Identifier: GPL-2.0-only
/*
 * moon_mem_helper - keep direct-reclaim PCP draining bypassed.
 */
#include <linux/module.h>
#include <linux/sched.h>
#include <trace/hooks/mm.h>

static void moon_drain_pages_bypass(void *unused, gfp_t gfp_mask,
				    unsigned int order, unsigned long alloc_flags,
				    int migratetype, unsigned long did_some_progress,
				    bool *bypass)
{
	if (bypass)
		*bypass = true;
}

static int __init moon_mem_helper_init(void)
{
	int ret;

	ret = register_trace_android_vh_drain_all_pages_bypass(
		moon_drain_pages_bypass, NULL);
	if (ret)
		pr_err("moon_mem_helper: failed to register drain_all_pages_bypass hook: %d\n", ret);
	return ret;
}

static void __exit moon_mem_helper_exit(void)
{
	unregister_trace_android_vh_drain_all_pages_bypass(
		moon_drain_pages_bypass, NULL);
	tracepoint_synchronize_unregister();
}

module_init(moon_mem_helper_init);
module_exit(moon_mem_helper_exit);

MODULE_DESCRIPTION("Moon memory helper: bypass drain_all_pages");
MODULE_LICENSE("GPL");
