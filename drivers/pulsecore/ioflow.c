/* SPDX-License-Identifier: GPL-2.0 */
/*
 * IOFlow (v0.8.0): foreground-aware readahead accelerator (with MultiTask
 * fg_chain warmth) + schedutil iowait_boost thermal/workload gating +
 * WriteFlow eMMC-friendly background dirty-writeback pacing.
 *
 * 1. Hooks mm/readahead.c:ondemand_readahead() with a purely read-only window
 *    size hint (zero filesystem writeback/barrier/metadata modifications):
 *    - Interactive foreground, recent multitasking-chain, launching, and
 *      BinderPulse tasks get an adaptive readahead boost so APK/DEX/SO pages
 *      load in fewer eMMC/UFS transactions.
 *    - Background tasks get their readahead window gently trimmed during touch
 *      or memory pressure to prevent cache thrashing.
 * 2. Hooks kernel/sched/cpufreq_schedutil.c:sugov_iowait_apply() (inspired by
 *    Linux 5.10-6.8 schedutil iowait/uclamp refinements):
 *    - Caps background task iowait_boost to 25% of cluster capacity outside
 *      interactive bursts so dex2oat/backups don't spike big cores to max OPP.
 *    - Smoothly scales foreground iowait_boost by ThermFlow headroom x
 *      PulseGuard scale (25% floor) to eliminate thermal spikes during I/O.
 * 3. Hooks mm/page-writeback.c:domain_dirty_limits() (WriteFlow):
 *    - Gently lifts foreground dirty thresholds (+12.5%) during interaction
 *      and trims background dirty thresholds (-25%, safe against stalls) so
 *      background writes pace early without starving half-duplex eMMC reads.
 */
#define pr_fmt(fmt) "ioflow: " fmt

#include <linux/module.h>
#include <linux/atomic.h>
#include <linux/sysfs.h>
#include <linux/percpu.h>
#include <linux/sched/rt.h>
#include <linux/sched/signal.h>
#include "pulsecore_internal.h"

#define IO_RA_FLOOR_PAGES	4UL
#define IO_RA_CEIL_PAGES	256UL	/* 1 MiB max readahead cap */

static atomic_t io_enabled		= ATOMIC_INIT(1);
static unsigned int fg_ra_boost_pct	= 150;	/* 100..250% */
static unsigned int bg_ra_cap_pct	= 60;	/* 25..100% */
static unsigned int max_ra_pages	= 128;	/* 512 KiB default ceiling */
static unsigned int iowait_gate		= 1;
static unsigned int writeflow_enabled	= 1;

static DEFINE_PER_CPU(unsigned long, io_stat_fg_boosted);
static DEFINE_PER_CPU(unsigned long, io_stat_bg_trimmed);
static DEFINE_PER_CPU(unsigned long, io_stat_iowait_capped);
static DEFINE_PER_CPU(unsigned long, io_stat_wb_fg_lifted);
static DEFINE_PER_CPU(unsigned long, io_stat_wb_bg_paced);

static void io_apply_profile(const struct pc_profile_data *cfg)
{
	WRITE_ONCE(fg_ra_boost_pct, clamp(cfg->io_fg_ra_boost_pct, 100U, 250U));
	WRITE_ONCE(bg_ra_cap_pct, clamp(cfg->io_bg_ra_cap_pct, 25U, 100U));
	WRITE_ONCE(max_ra_pages, (cfg->io_fg_ra_boost_pct >= 200U) ? 256U : 128U);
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

	if (pulsecore_binderpulse_is_boosted(task) ||
	    pulsecore_is_audio_thread(task) ||
	    mp_task_group_in_fg_chain(task)) {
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
	     pulsecore_binderpulse_is_boosted(task) ||
	     pulsecore_is_audio_thread(task) ||
	     pulsecore_profile() == PC_PROFILE_GAMING ||
	     pulsecore_profile() == PC_PROFILE_ULTRA)) {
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
		      pulsecore_memsched_pressure() >= 256 ||
		      pulsecore_memsched_io_pressure() >= 192)) {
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

/*
 * Workload-, thermal-, and PulseGuard-aware schedutil iowait_boost cap.
 * Called under rq->lock from sugov_iowait_apply(): strictly lock-free, O(1).
 */
unsigned long pulsecore_ioflow_cap_iowait_boost(struct task_struct *curr,
						unsigned long boost,
						unsigned long max)
{
	bool is_bg = false;
	unsigned int scale, eff_scale;
	unsigned long cap;

	if (!pc_running() || !atomic_read(&io_enabled) ||
	    !READ_ONCE(iowait_gate) || !boost || !max)
		return boost;

	if (!curr ||
	    (curr->flags & (PF_KTHREAD | PF_KSWAPD | PF_MEMALLOC | PF_EXITING)))
		return boost;

	if (!pulsecore_binderpulse_is_boosted(curr) &&
	    !pulsecore_is_audio_thread(curr)) {
		if (curr->policy == SCHED_BATCH || curr->policy == SCHED_IDLE ||
		    task_nice(curr) >= 5) {
			is_bg = true;
		} else if (likely(curr->signal) &&
			   READ_ONCE(curr->signal->oom_score_adj) > 200) {
			is_bg = true;
		}
	}

	if (is_bg && !pulsecore_framepulse_boost_active()) {
		cap = max >> 2;
		if (boost > cap) {
			raw_cpu_inc(io_stat_iowait_capped);
			return cap;
		}
		return boost;
	}

	scale = min(pulsecore_thermflow_headroom(),
		    pulsecore_guard_boost_scale());
	eff_scale = max(scale, 256U);
	if (eff_scale < PC_FP_ONE) {
		cap = (boost * eff_scale) >> 10;
		if (cap < boost) {
			raw_cpu_inc(io_stat_iowait_capped);
			return cap;
		}
	}

	return boost;
}
EXPORT_SYMBOL_GPL(pulsecore_ioflow_cap_iowait_boost);

/*
 * WriteFlow: eMMC-friendly foreground/background dirty-writeback pacing
 * (mm/page-writeback.c:domain_dirty_limits).
 * - Never touches kernel threads, PF_LESS_THROTTLE, or RT tasks.
 * - Foreground / multitasking-chain writers get +12.5% headroom during touch
 *   or app launch so UI/SQLite writes don't stall prematurely.
 * - Background writers get -25% thresholds during touch/launch or memory
 *   pressure so balance_dirty_pages() wakes flushers early and paces bulk
 *   writes before they saturate half-duplex eMMC queues (safe floor prevents
 *   any long balance_dirty_pages stall).
 */
void pulsecore_ioflow_adjust_dirty_limits(struct task_struct *task,
					  unsigned long *bg_thresh,
					  unsigned long *thresh)
{
	bool is_fg = false;
	bool is_bg = false;
	unsigned long t, bg;

	if (!pc_running() || !atomic_read(&io_enabled) ||
	    !READ_ONCE(writeflow_enabled) || !task || !bg_thresh || !thresh)
		return;

	t = *thresh;
	bg = *bg_thresh;
	if (t < 64)
		return;

	if ((task->flags & (PF_KTHREAD | PF_LESS_THROTTLE | PF_KSWAPD |
			    PF_MEMALLOC | PF_EXITING)) || rt_task(task))
		return;

	if (pulsecore_binderpulse_is_boosted(task) ||
	    pulsecore_is_audio_thread(task) ||
	    mp_task_group_in_fg_chain(task)) {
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
	    pulsecore_framepulse_boost_active()) {
		*thresh = t + (t >> 3);
		*bg_thresh = bg + (bg >> 3);
		raw_cpu_inc(io_stat_wb_fg_lifted);
		return;
	}

	if (is_bg && !pulsecore_guard_is_degraded() &&
	    (pulsecore_framepulse_boost_active() ||
	     pulsecore_memsched_pressure() >= 128 ||
	     pulsecore_memsched_io_pressure() >= 192)) {
		*thresh = t - (t >> 2);
		*bg_thresh = bg - (bg >> 2);
		raw_cpu_inc(io_stat_wb_bg_paced);
	}
}
EXPORT_SYMBOL_GPL(pulsecore_ioflow_adjust_dirty_limits);

int io_telemetry_snprint(char *buf, size_t size)
{
	unsigned long fg = 0, bg = 0, iow = 0, wfg = 0, wbg = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		fg += per_cpu(io_stat_fg_boosted, cpu);
		bg += per_cpu(io_stat_bg_trimmed, cpu);
		iow += per_cpu(io_stat_iowait_capped, cpu);
		wfg += per_cpu(io_stat_wb_fg_lifted, cpu);
		wbg += per_cpu(io_stat_wb_bg_paced, cpu);
	}

	return scnprintf(buf, size,
			 "io_enabled=%d\nio_fg_boosted=%lu\nio_bg_trimmed=%lu\nio_iowait_capped=%lu\nio_wb_fg=%lu\nio_wb_bg=%lu\n",
			 atomic_read(&io_enabled), fg, bg, iow, wfg, wbg);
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
IO_UINT_RW(iowait_gate, iowait_gate, 0, 1)
IO_UINT_RW(writeflow_enabled, writeflow_enabled, 0, 1)

static ssize_t stats_show(struct kobject *k, struct kobj_attribute *a,
			  char *buf)
{
	unsigned long fg = 0, bg = 0, iow = 0, wfg = 0, wbg = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		fg += per_cpu(io_stat_fg_boosted, cpu);
		bg += per_cpu(io_stat_bg_trimmed, cpu);
		iow += per_cpu(io_stat_iowait_capped, cpu);
		wfg += per_cpu(io_stat_wb_fg_lifted, cpu);
		wbg += per_cpu(io_stat_wb_bg_paced, cpu);
	}

	return scnprintf(buf, PAGE_SIZE,
			 "fg_boost_pct=%u bg_cap_pct=%u max_ra_pages=%u iowait_gate=%u writeflow=%u fg_boosted=%lu bg_trimmed=%lu iowait_capped=%lu wb_fg=%lu wb_bg=%lu\n",
			 READ_ONCE(fg_ra_boost_pct),
			 READ_ONCE(bg_ra_cap_pct),
			 READ_ONCE(max_ra_pages),
			 READ_ONCE(iowait_gate),
			 READ_ONCE(writeflow_enabled),
			 fg, bg, iow, wfg, wbg);
}
static struct kobj_attribute io_attr_stats = __ATTR_RO(stats);

static struct attribute *io_attrs[] = {
	&io_attr_enabled.attr,
	&io_attr_fg_ra_boost_pct.attr,
	&io_attr_bg_ra_cap_pct.attr,
	&io_attr_max_ra_pages.attr,
	&io_attr_iowait_gate.attr,
	&io_attr_writeflow_enabled.attr,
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
