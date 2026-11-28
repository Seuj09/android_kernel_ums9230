/* SPDX-License-Identifier: GPL-2.0 */
/*
 * IOFlow (v0.5.0): foreground-aware readahead accelerator.
 *
 * Hooks mm/readahead.c:ondemand_readahead() with a purely read-only window
 * size hint (zero filesystem writeback/barrier/metadata modifications):
 * - Interactive foreground tasks (oom_score_adj <= 100, nice < 5) get an
 *   adaptive readahead boost during touch/app-launch windows so APK/DEX/SO
 *   pages load in fewer eMMC/UFS transactions.
 * - Background tasks (oom_score_adj > 200 or nice >= 5) get their readahead
 *   window gently trimmed when FramePulse touch boost or MemSched memory
 *   pressure is active, preventing cache thrashing and I/O contention.
 */
#define pr_fmt(fmt) "ioflow: " fmt

#include <linux/module.h>
#include <linux/atomic.h>
#include <linux/sysfs.h>
#include <linux/percpu.h>
#include <linux/sched/signal.h>
#include "pulsecore_internal.h"

#define IO_RA_FLOOR_PAGES	4UL
#define IO_RA_CEIL_PAGES	256UL	/* 1 MiB max readahead cap */

static atomic_t io_enabled		= ATOMIC_INIT(1);
static unsigned int fg_ra_boost_pct	= 150;	/* 100..250% */
static unsigned int bg_ra_cap_pct	= 60;	/* 25..100% */
static unsigned int max_ra_pages	= 128;	/* 512 KiB default ceiling */

static DEFINE_PER_CPU(unsigned long, io_stat_fg_boosted);
static DEFINE_PER_CPU(unsigned long, io_stat_bg_trimmed);

static void io_apply_profile(const struct pc_profile_data *cfg)
{
	WRITE_ONCE(fg_ra_boost_pct, clamp(cfg->io_fg_ra_boost_pct, 100U, 250U));
	WRITE_ONCE(bg_ra_cap_pct, clamp(cfg->io_bg_ra_cap_pct, 25U, 100U));
}

/*
 * Compute adjusted max_pages for ondemand_readahead().
 * Always returns a sane value in [min(max_pages, 4) .. min(io_pages, max_ra_pages)].
 * Lock-free, safe in preemptible context.
 */
unsigned long pulsecore_ioflow_adjust_ra(struct task_struct *task,
					 unsigned long max_pages,
					 unsigned long io_pages)
{
	bool is_fg = false;
	bool is_bg = false;

	if (!pc_running() || !atomic_read(&io_enabled) || !task ||
	    max_pages < IO_RA_FLOOR_PAGES)
		return max_pages;

	if (task->flags & (PF_KTHREAD | PF_KSWAPD | PF_MEMALLOC | PF_EXITING))
		return max_pages;

	if (pulsecore_binderpulse_is_boosted(task)) {
		is_fg = true;
	} else if (task->policy == SCHED_BATCH || task->policy == SCHED_IDLE ||
		   task_nice(task) >= 5) {
		is_bg = true;
	} else if (likely(task->signal)) {
		short adj = READ_ONCE(task->signal->oom_score_adj);

		if (adj <= 100)
			is_fg = true;
		else if (adj > 200)
			is_bg = true;
	}

	if (is_fg && !pulsecore_guard_is_degraded() &&
	    (pulsecore_framepulse_boost_active() ||
	     pulsecore_binderpulse_is_boosted(task))) {
		unsigned int pct = READ_ONCE(fg_ra_boost_pct);
		unsigned long ceil = READ_ONCE(max_ra_pages);

		if (io_pages && io_pages < ceil)
			ceil = io_pages;
		if (ceil > IO_RA_CEIL_PAGES)
			ceil = IO_RA_CEIL_PAGES;

		if (pct > 100 && max_pages < ceil) {
			unsigned long boosted = (max_pages * pct) / 100UL;

			if (boosted > ceil)
				boosted = ceil;
			if (boosted > max_pages) {
				raw_cpu_inc(io_stat_fg_boosted);
				return boosted;
			}
		}
		return max_pages;
	}

	if (is_bg && (pulsecore_framepulse_boost_active() ||
		      pulsecore_memsched_pressure() >= 256)) {
		unsigned int pct = READ_ONCE(bg_ra_cap_pct);

		if (pct < 100) {
			unsigned long trimmed = (max_pages * pct) / 100UL;

			if (trimmed < IO_RA_FLOOR_PAGES)
				trimmed = IO_RA_FLOOR_PAGES;
			if (trimmed < max_pages) {
				raw_cpu_inc(io_stat_bg_trimmed);
				return trimmed;
			}
		}
	}

	return max_pages;
}
EXPORT_SYMBOL_GPL(pulsecore_ioflow_adjust_ra);

int io_telemetry_snprint(char *buf, size_t size)
{
	unsigned long fg = 0, bg = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		fg += per_cpu(io_stat_fg_boosted, cpu);
		bg += per_cpu(io_stat_bg_trimmed, cpu);
	}

	return scnprintf(buf, size,
			 "io_enabled=%d\nio_fg_boosted=%lu\nio_bg_trimmed=%lu\n",
			 atomic_read(&io_enabled), fg, bg);
}

static ssize_t enabled_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&io_enabled));
}
static ssize_t enabled_store(struct kobject *k, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	bool v;

	if (kstrtobool(buf, &v))
		return -EINVAL;
	atomic_set(&io_enabled, v ? 1 : 0);
	return count;
}
static struct kobj_attribute io_attr_enabled =
	__ATTR(enabled, 0644, enabled_show, enabled_store);

#define IO_UINT_RW(_name, _var, _min, _max)				\
static ssize_t _name##_show(struct kobject *k, struct kobj_attribute *a, \
			    char *buf)					\
{									\
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(_var));	\
}									\
static ssize_t _name##_store(struct kobject *k, struct kobj_attribute *a, \
			     const char *buf, size_t count)		\
{									\
	unsigned int v;							\
	if (kstrtouint(buf, 0, &v) || v < _min || v > _max)		\
		return -EINVAL;						\
	WRITE_ONCE(_var, v);						\
	return count;							\
}									\
static struct kobj_attribute io_attr_##_name = __ATTR(_name, 0644,	\
		_name##_show, _name##_store);

IO_UINT_RW(fg_ra_boost_pct, fg_ra_boost_pct, 100, 250)
IO_UINT_RW(bg_ra_cap_pct, bg_ra_cap_pct, 25, 100)
IO_UINT_RW(max_ra_pages, max_ra_pages, 16, IO_RA_CEIL_PAGES)

static ssize_t stats_show(struct kobject *k, struct kobj_attribute *a,
			  char *buf)
{
	unsigned long fg = 0, bg = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		fg += per_cpu(io_stat_fg_boosted, cpu);
		bg += per_cpu(io_stat_bg_trimmed, cpu);
	}

	return scnprintf(buf, PAGE_SIZE,
			 "fg_boost_pct=%u bg_cap_pct=%u max_ra_pages=%u fg_boosted=%lu bg_trimmed=%lu\n",
			 READ_ONCE(fg_ra_boost_pct),
			 READ_ONCE(bg_ra_cap_pct),
			 READ_ONCE(max_ra_pages),
			 fg, bg);
}
static struct kobj_attribute io_attr_stats = __ATTR_RO(stats);

static struct attribute *io_attrs[] = {
	&io_attr_enabled.attr,
	&io_attr_fg_ra_boost_pct.attr,
	&io_attr_bg_ra_cap_pct.attr,
	&io_attr_max_ra_pages.attr,
	&io_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(io);

static struct kobj_type io_ktype = {
	.sysfs_ops	= &kobj_sysfs_ops,
	.release	= pc_static_kobj_release,
	.default_groups = io_groups,
};

int __init ioflow_init(void)
{
	int ret;

	pc_subsystems[PC_SUBSYS_IOFLOW].apply_profile = io_apply_profile;
	ret = kobject_init_and_add(&pc_subsystems[PC_SUBSYS_IOFLOW].kobj,
				   &io_ktype, pc_root_kobj, "%s",
				   pc_subsystems[PC_SUBSYS_IOFLOW].name);
	if (!ret)
		pc_subsystems[PC_SUBSYS_IOFLOW].registered = true;
	return ret;
}

void ioflow_exit(void)
{
	if (pc_subsystems[PC_SUBSYS_IOFLOW].registered) {
		kobject_put(&pc_subsystems[PC_SUBSYS_IOFLOW].kobj);
		pc_subsystems[PC_SUBSYS_IOFLOW].registered = false;
	}
}
