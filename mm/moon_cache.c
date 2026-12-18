// SPDX-License-Identifier: GPL-2.0-only
/*
 * moon_cache - low-memory readahead/readaround throttle.
 */
#include <linux/module.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/pagemap.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/rt.h>
#include <linux/seq_file.h>
#include <linux/vmstat.h>
#include <trace/hooks/mm.h>

static bool moon_cache_enabled = true;
static unsigned long moon_high_wm;

static inline bool moon_cache_active(void)
{
	return READ_ONCE(moon_cache_enabled) &&
	       global_zone_page_state(NR_FREE_PAGES) <
	       READ_ONCE(moon_high_wm) &&
	       !rt_task(current) && task_nice(current) >= 0;
}

static void moon_tune_max_page(void *unused, struct readahead_control *ractl,
			       unsigned long *max_pages)
{
	unsigned long half;

	if (!ractl || !ractl->ra || !max_pages || !moon_cache_active())
		return;

	half = max_t(unsigned long, 1, ractl->ra->ra_pages / 2);
	if (*max_pages > half)
		*max_pages = half;
}

static void moon_tune_readaround(void *unused, unsigned int ra_pages,
				 pgoff_t pgoff, pgoff_t *start,
				 unsigned int *size, unsigned int *async_size)
{
	unsigned int half;
	unsigned int quarter;

	if (!start || !size || !async_size || !ra_pages || !moon_cache_active())
		return;

	half = max(1U, ra_pages / 2);
	quarter = max(1U, ra_pages / 4);

	if (*size > half)
		*size = half;
	if (*async_size > max(1U, half / 4))
		*async_size = max(1U, half / 4);
	*start = pgoff - min_t(pgoff_t, pgoff, quarter);
}

static int moon_cache_show(struct seq_file *m, void *v)
{
	seq_printf(m, "enable=%u high_wm=%lu\n",
		   READ_ONCE(moon_cache_enabled) ? 1U : 0U,
		   READ_ONCE(moon_high_wm));
	return 0;
}

static int __init moon_cache_init(void)
{
	struct zone *zone;
	int ret;

	moon_high_wm = 0;
	for_each_populated_zone(zone)
		moon_high_wm += high_wmark_pages(zone);

	ret = register_trace_android_vh_ra_tuning_max_page(moon_tune_max_page, NULL);
	if (ret) {
		pr_err("moon_cache: failed to register ra_tuning_max_page hook: %d\n", ret);
		return ret;
	}

	ret = register_trace_android_vh_tune_mmap_readaround(moon_tune_readaround, NULL);
	if (ret) {
		pr_err("moon_cache: failed to register tune_mmap_readaround hook: %d\n", ret);
		unregister_trace_android_vh_ra_tuning_max_page(moon_tune_max_page, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}

	if (!proc_create_single("moon_cache", 0444, NULL, moon_cache_show)) {
		pr_err("moon_cache: failed to create /proc/moon_cache\n");
		unregister_trace_android_vh_tune_mmap_readaround(moon_tune_readaround, NULL);
		unregister_trace_android_vh_ra_tuning_max_page(moon_tune_max_page, NULL);
		tracepoint_synchronize_unregister();
		return -ENOMEM;
	}

	return 0;
}

static void __exit moon_cache_exit(void)
{
	remove_proc_entry("moon_cache", NULL);
	unregister_trace_android_vh_ra_tuning_max_page(moon_tune_max_page, NULL);
	unregister_trace_android_vh_tune_mmap_readaround(moon_tune_readaround, NULL);
	tracepoint_synchronize_unregister();
}

module_init(moon_cache_init);
module_exit(moon_cache_exit);

MODULE_DESCRIPTION("moon-rom smart cache helper");
MODULE_LICENSE("GPL");
