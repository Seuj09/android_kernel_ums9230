/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MemSched (v0.7.0): RAM-tier & PSI memory-pressure coupled CFS scheduler aid
 * + EEVDF-inspired latency-nice wakeup preemption & lag-bounded sleeper placement
 * + soft big.LITTLE background little-core containment for CASS.
 *
 * - Coexists cleanly with BORE and uclamp (zero struct sched_entity edits).
 * - Discounts kswapd / PF_MEMALLOC (boosted to max 0.5x if PulseGuard degrades).
 * - Treats BinderPulse-boosted IPC workers as transient foreground tasks.
 * - Recreates Linux 6.6+ EEVDF tight-deadline preemption for foreground/IPC
 *   tasks and long-slice / lag-bounded placement for background tasks.
 * - Softly steers noisy background user tasks toward little cores in CASS when
 *   interactive boost or memory pressure is active (keeping big cores clean).
 */
#define pr_fmt(fmt) "memsched: " fmt

#include <linux/module.h>
#include <linux/mm.h>
#include <linux/atomic.h>
#include <linux/sysfs.h>
#include <linux/jiffies.h>
#include <linux/percpu.h>
#include <linux/sched/signal.h>
#include "pulsecore_internal.h"

enum pc_ram_tier {
	PC_TIER_2GB = 0,
	PC_TIER_4GB,
	PC_TIER_6GB,
	PC_TIER_8GB,
	PC_TIER_MAX,
};

static const char * const tier_names[PC_TIER_MAX] = {
	"2gb", "4gb", "6gb", "8gb+",
};

struct ms_tier_cfg {
	unsigned int burst_threshold_us;
	unsigned int bg_burst_penalty;
	unsigned int bg_pressure_extra;
	unsigned int reclaim_discount;
	unsigned int pressure_decay_ms;
	bool protect_fg_preempt;
};

#define MS_PENALTY_MAX		2560U	/* 2.5x */
#define MS_DISCOUNT_MIN		512U	/* 0.5x */
#define MS_PRESSURE_STEP	32
#define MS_DECAY_STEP		32

static const struct ms_tier_cfg ms_tiers[PC_TIER_MAX] = {
	[PC_TIER_2GB] = { 2500, 320, 320, 320, 1200, true  },
	[PC_TIER_4GB] = { 3500, 224, 256, 256,  900, true  },
	[PC_TIER_6GB] = { 5000, 144, 160, 192,  700, true  },
	[PC_TIER_8GB] = { 8000,  80,  96, 128,  500, false },
};

static atomic_t ms_enabled		= ATOMIC_INIT(1);
static atomic_t ms_tier			= ATOMIC_INIT(PC_TIER_4GB);
static atomic_t ms_pressure_level	= ATOMIC_INIT(0); /* 0..1024 */
static atomic_long_t ms_last_decay_jiffies = ATOMIC_LONG_INIT(0);

static unsigned int burst_threshold_us	= 3500;
static unsigned int bg_burst_penalty	= 224;
static unsigned int bg_pressure_extra	= 256;
static unsigned int reclaim_discount	= 256;
static unsigned int pressure_decay_ms	= 900;
static unsigned int protect_fg_preempt	= 1;
static unsigned int bg_little_contain	= 1;
static unsigned int eevdf_latency	= 1;
static unsigned int cache_anchor	= 1;
static unsigned int profile_penalty_scale = PC_FP_ONE;

static DEFINE_PER_CPU(unsigned long, ms_stat_penalized);
static DEFINE_PER_CPU(unsigned long, ms_stat_discounted);
static DEFINE_PER_CPU(unsigned long, ms_stat_shielded);
static DEFINE_PER_CPU(unsigned long, ms_stat_memstalls);
static DEFINE_PER_CPU(unsigned long, ms_stat_little_steers);
static DEFINE_PER_CPU(unsigned long, ms_stat_eevdf_fast);
static DEFINE_PER_CPU(unsigned long, ms_stat_eevdf_defer);
static DEFINE_PER_CPU(unsigned long, ms_stat_anchored);

static void ms_apply_tier(int tier)
{
	if (tier < 0 || tier >= PC_TIER_MAX)
		return;
	WRITE_ONCE(burst_threshold_us, ms_tiers[tier].burst_threshold_us);
	WRITE_ONCE(bg_burst_penalty, ms_tiers[tier].bg_burst_penalty);
	WRITE_ONCE(bg_pressure_extra, ms_tiers[tier].bg_pressure_extra);
	WRITE_ONCE(reclaim_discount, ms_tiers[tier].reclaim_discount);
	WRITE_ONCE(pressure_decay_ms, ms_tiers[tier].pressure_decay_ms);
	WRITE_ONCE(protect_fg_preempt,
		   ms_tiers[tier].protect_fg_preempt ? 1U : 0U);
	atomic_set(&ms_tier, tier);
}

static void ms_apply_profile(const struct pc_profile_data *cfg)
{
	int tier = atomic_read(&ms_tier);

	WRITE_ONCE(profile_penalty_scale,
		   clamp(cfg->ms_penalty_scale, 256U, 2048U));
	WRITE_ONCE(bg_little_contain, cfg->ms_bg_little_contain ? 1U : 0U);
	if (tier >= 0 && tier < PC_TIER_8GB)
		WRITE_ONCE(protect_fg_preempt,
			   cfg->ms_protect_fg_preempt ? 1U : 0U);
}

static int ms_detect_tier(void)
{
	u64 mb = ((u64)pc_totalram_pages() << (PAGE_SHIFT - 10)) >> 10;

	if (mb <= 2304)
		return PC_TIER_2GB;
	if (mb <= 4608)
		return PC_TIER_4GB;
	if (mb <= 6656)
		return PC_TIER_6GB;
	return PC_TIER_8GB;
}

void pulsecore_memsched_on_memstall(void)
{
	int old, next;

	if (!pc_running() || !atomic_read(&ms_enabled))
		return;

	raw_cpu_inc(ms_stat_memstalls);

	do {
		old = atomic_read(&ms_pressure_level);
		if (old >= (int)PC_FP_ONE)
			break;
		next = min(old + MS_PRESSURE_STEP, (int)PC_FP_ONE);
	} while (atomic_cmpxchg(&ms_pressure_level, old, next) != old);

	/* Only arm the decay anchor when transitioning out of zero pressure so
	 * continuous minor ZRAM swap-ins never livelock decay at 1024. */
	if (old == 0)
		atomic_long_set(&ms_last_decay_jiffies, (long)jiffies);
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_on_memstall);

static int ms_pressure_now(void)
{
	int level = atomic_read(&ms_pressure_level);
	unsigned long now, last, step_jiffies, elapsed;
	unsigned int steps;

	if (level <= 0)
		return 0;

	now = jiffies;
	last = (unsigned long)atomic_long_read(&ms_last_decay_jiffies);
	step_jiffies = msecs_to_jiffies(READ_ONCE(pressure_decay_ms) >> 5);
	if (!step_jiffies)
		step_jiffies = 1;

	if (!time_after_eq(now, last + step_jiffies))
		return level;

	elapsed = now - last;
	steps = (unsigned int)min_t(unsigned long, elapsed / step_jiffies, 32UL);
	if (!steps)
		return level;

	if (atomic_long_cmpxchg(&ms_last_decay_jiffies, (long)last,
				(long)(last + steps * step_jiffies)) == (long)last) {
		int drop = (int)(steps * MS_DECAY_STEP);
		int old, next;

		do {
			old = atomic_read(&ms_pressure_level);
			next = (old > drop) ? (old - drop) : 0;
		} while (atomic_cmpxchg(&ms_pressure_level, old, next) != old);
		return next;
	}

	return atomic_read(&ms_pressure_level);
}

int pulsecore_memsched_pressure(void)
{
	if (!pc_running() || !atomic_read(&ms_enabled))
		return 0;
	return ms_pressure_now();
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_pressure);

static inline bool ms_user_task_is_fg(struct task_struct *t)
{
	if (pulsecore_binderpulse_is_boosted(t))
		return true;
	if (t->policy == SCHED_BATCH || t->policy == SCHED_IDLE)
		return false;
	if (task_nice(t) >= 5)
		return false;
	if (likely(t->signal)) {
		short adj = READ_ONCE(t->signal->oom_score_adj);

		if (adj > 200)
			return false;
	}
	return true;
}

/*
 * Soft big.LITTLE containment hint for CASS (kernel/sched/cass.c).
 * Steers background user tasks toward little cores while interactive boost
 * or memory pressure is active so 2x A75 big cores stay clean for foreground.
 */
bool pulsecore_memsched_task_prefer_little(struct task_struct *p)
{
	if (!pc_running() || !atomic_read(&ms_enabled) ||
	    !READ_ONCE(bg_little_contain) || !p)
		return false;
	if (p->flags & (PF_KTHREAD | PF_KSWAPD | PF_MEMALLOC | PF_EXITING))
		return false;
	if (ms_user_task_is_fg(p))
		return false;
	if (pulsecore_framepulse_boost_active() || ms_pressure_now() >= 128) {
		raw_cpu_inc(ms_stat_little_steers);
		return true;
	}
	return false;
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_task_prefer_little);

u64 pulsecore_memsched_scale_vruntime(struct task_struct *t, u64 vdelta,
				      u64 burst_ns)
{
	int pressure;
	unsigned int add_pen = 0, mult;
	u64 scaled;

	if (!pc_running() || !atomic_read(&ms_enabled) || !t || !vdelta)
		return vdelta;
	if (unlikely(t->flags & PF_EXITING))
		return vdelta;

	/* 1. Reclaimers (kswapd / direct reclaim): discount vruntime (max 0.5x in degraded). */
	if (unlikely(t->flags & (PF_KSWAPD | PF_MEMALLOC))) {
		unsigned int disc = pulsecore_guard_is_degraded() ?
			(PC_FP_ONE - MS_DISCOUNT_MIN) :
			min(READ_ONCE(reclaim_discount), PC_FP_ONE - MS_DISCOUNT_MIN);

		if (!disc)
			return vdelta;
		mult = PC_FP_ONE - disc;
		raw_cpu_inc(ms_stat_discounted);
		scaled = (vdelta * mult) >> 10;
		return scaled ? scaled : 1;
	}

	/* 2. Never penalize general kernel threads. */
	if (t->flags & PF_KTHREAD)
		return vdelta;

	/* 3. Foreground + BinderPulse-boosted tasks run unpenalized. */
	if (ms_user_task_is_fg(t)) {
		if (likely(t->signal) &&
		    READ_ONCE(t->signal->oom_score_adj) == 0)
			pulsecore_mempulse_note_fg_task(t);
		return vdelta;
	}

	/* 4. Background user task: burst + PSI pressure dampening. */
	if (burst_ns >= (u64)READ_ONCE(burst_threshold_us) * 1000ULL)
		add_pen += READ_ONCE(bg_burst_penalty);

	pressure = ms_pressure_now();
	if (pressure >= 128)
		add_pen += (READ_ONCE(bg_pressure_extra) *
			    (unsigned int)pressure) >> 10;

	if (!add_pen)
		return vdelta;

	add_pen = (add_pen * READ_ONCE(profile_penalty_scale)) >> 10;
	mult = min(PC_FP_ONE + add_pen, MS_PENALTY_MAX);
	if (mult <= PC_FP_ONE)
		return vdelta;

	raw_cpu_inc(ms_stat_penalized);
	scaled = (vdelta * mult) >> 10;
	return scaled ? scaled : 1;
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_scale_vruntime);

bool pulsecore_memsched_allow_preempt(struct task_struct *wakee,
				      struct task_struct *curr)
{
	if (!pc_running() || !atomic_read(&ms_enabled) ||
	    !READ_ONCE(protect_fg_preempt) || !wakee || !curr)
		return true;

	if (wakee->flags & (PF_KTHREAD | PF_KSWAPD | PF_MEMALLOC | PF_EXITING))
		return true;
	if (curr->flags & (PF_KTHREAD | PF_KSWAPD | PF_MEMALLOC | PF_EXITING))
		return true;

	if (ms_user_task_is_fg(wakee) || !ms_user_task_is_fg(curr))
		return true;

	if (ms_pressure_now() >= (int)(PC_FP_ONE / 2)) {
		raw_cpu_inc(ms_stat_shielded);
		return false;
	}
	return true;
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_allow_preempt);

static inline bool ms_task_is_latency_crit(struct task_struct *t)
{
	if (pulsecore_binderpulse_is_boosted(t) ||
	    pulsecore_is_render_thread(t))
		return true;
	if (t->policy == SCHED_BATCH || t->policy == SCHED_IDLE)
		return false;
	if (likely(t->signal) && READ_ONCE(t->signal->oom_score_adj) <= 0) {
		if (pulsecore_framepulse_boost_active() ||
		    pulsecore_framepulse_launch_active() ||
		    task_nice(t) < 0)
			return true;
	}
	return false;
}

/*
 * CacheAnchor (v1.0.0): prevents CFS load_balance() from demoting a cache-warm
 * foreground, RenderSprint, or BinderPulse task from a Cortex-A75 big core down
 * onto an A55 little core (called from can_migrate_task() when src_cap > dst_cap
 * and src_rq->nr_running <= 2). Preserves L1/L2 cache locality without risking
 * big-core starvation.
 */
bool pulsecore_memsched_anchor_big(struct task_struct *p)
{
	if (!pc_running() || !atomic_read(&ms_enabled) ||
	    !READ_ONCE(cache_anchor) || !p)
		return false;
	if (p->flags & (PF_KTHREAD | PF_KSWAPD | PF_MEMALLOC | PF_EXITING))
		return false;
	if (pulsecore_guard_is_degraded())
		return false;

	if (pulsecore_binderpulse_is_boosted(p) ||
	    pulsecore_is_render_thread(p)) {
		raw_cpu_inc(ms_stat_anchored);
		return true;
	}

	if (likely(p->signal) && READ_ONCE(p->signal->oom_score_adj) == 0 &&
	    task_nice(p) < 5 &&
	    (pulsecore_framepulse_boost_active() ||
	     pulsecore_profile() == PC_PROFILE_SMOOTH ||
	     pulsecore_profile() == PC_PROFILE_GAMING ||
	     pulsecore_profile() == PC_PROFILE_ULTRA)) {
		raw_cpu_inc(ms_stat_anchored);
		return true;
	}
	return false;
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_anchor_big);

/*
 * EEVDF-inspired wakeup granularity scaling (Linux 6.6 EEVDF + 6.2 latency_nice
 * recreation, zero struct sched_entity edits):
 * - Latency-critical foreground / BinderPulse / LaunchPulse tasks get 1/4x
 *   wakeup_gran so they preempt non-critical tasks with sub-ms responsiveness.
 * - Background tasks waking against foreground tasks get 2x wakeup_gran so
 *   batch jobs don't cause pointless UI context switches.
 */
s64 pulsecore_memsched_scale_wakeup_gran(struct task_struct *curr,
					 struct task_struct *wakee, s64 gran)
{
	if (!pc_running() || !atomic_read(&ms_enabled) ||
	    !READ_ONCE(eevdf_latency) || !curr || !wakee || gran <= 0)
		return gran;

	if (wakee->flags & (PF_KTHREAD | PF_KSWAPD | PF_MEMALLOC | PF_EXITING))
		return gran;
	if (curr->flags & (PF_KTHREAD | PF_KSWAPD | PF_MEMALLOC | PF_EXITING))
		return gran;

	if (!pulsecore_guard_is_degraded() &&
	    ms_task_is_latency_crit(wakee) && !ms_task_is_latency_crit(curr)) {
		raw_cpu_inc(ms_stat_eevdf_fast);
		return gran >> 2;
	}

	if (!ms_user_task_is_fg(wakee) && ms_user_task_is_fg(curr)) {
		raw_cpu_inc(ms_stat_eevdf_defer);
		if (gran <= (S64_MAX >> 1))
			return gran << 1;
	}

	return gran;
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_scale_wakeup_gran);

/*
 * EEVDF-inspired lag-bounded sleeper placement (place_entity):
 * - Latency-critical tasks waking from sleep receive full sched_latency lag
 *   credit (up to max_thresh) to prevent wakeup starvation.
 * - Background tasks waking under touch/launch or memory pressure receive half
 *   sleeper credit so background wake storms don't jump ahead of UI threads.
 */
unsigned long pulsecore_memsched_scale_sleep_thresh(struct task_struct *p,
						    unsigned long thresh,
						    unsigned long max_thresh)
{
	if (!pc_running() || !atomic_read(&ms_enabled) ||
	    !READ_ONCE(eevdf_latency) || !p || !thresh)
		return thresh;

	if (p->flags & (PF_KTHREAD | PF_KSWAPD | PF_MEMALLOC | PF_EXITING))
		return thresh;

	if (!pulsecore_guard_is_degraded() && ms_task_is_latency_crit(p)) {
		unsigned long boosted = thresh << 1;

		if (boosted > max_thresh || boosted < thresh)
			boosted = max_thresh;
		return boosted;
	}

	if (!ms_user_task_is_fg(p) &&
	    (pulsecore_framepulse_boost_active() || ms_pressure_now() >= 128))
		return thresh >> 1;

	return thresh;
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_scale_sleep_thresh);

int ms_telemetry_snprint(char *buf, size_t size)
{
	unsigned long little = 0, eevdf_f = 0, eevdf_d = 0, anch = 0;
	int t = atomic_read(&ms_tier);
	int cpu;

	for_each_possible_cpu(cpu) {
		little += per_cpu(ms_stat_little_steers, cpu);
		eevdf_f += per_cpu(ms_stat_eevdf_fast, cpu);
		eevdf_d += per_cpu(ms_stat_eevdf_defer, cpu);
		anch += per_cpu(ms_stat_anchored, cpu);
	}

	return scnprintf(buf, size,
			 "ms_enabled=%d\nms_tier=%s\nms_pressure=%d\nms_little_steers=%lu\nms_eevdf_fast=%lu\nms_eevdf_defer=%lu\nms_anchored=%lu\n",
			 atomic_read(&ms_enabled),
			 (t >= 0 && t < PC_TIER_MAX) ? tier_names[t] : "unknown",
			 ms_pressure_now(), little, eevdf_f, eevdf_d, anch);
}

static ssize_t enabled_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&ms_enabled));
}
static ssize_t enabled_store(struct kobject *k, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	bool v;

	if (kstrtobool(buf, &v))
		return -EINVAL;
	atomic_set(&ms_enabled, v ? 1 : 0);
	return count;
}
static struct kobj_attribute ms_attr_enabled =
	__ATTR(enabled, 0644, enabled_show, enabled_store);

static ssize_t ram_tier_show(struct kobject *k, struct kobj_attribute *a,
			     char *buf)
{
	int t = atomic_read(&ms_tier);

	if (t < 0 || t >= PC_TIER_MAX)
		return scnprintf(buf, PAGE_SIZE, "unknown\n");
	return scnprintf(buf, PAGE_SIZE, "%s\n", tier_names[t]);
}
static struct kobj_attribute ms_attr_tier = __ATTR_RO(ram_tier);

static ssize_t pressure_level_show(struct kobject *k, struct kobj_attribute *a,
				   char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", ms_pressure_now());
}
static struct kobj_attribute ms_attr_pressure = __ATTR_RO(pressure_level);

#define MS_UINT_RW(_name, _var, _min, _max)				\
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
static struct kobj_attribute ms_attr_##_name = __ATTR(_name, 0644,	\
		_name##_show, _name##_store);

MS_UINT_RW(burst_threshold_us, burst_threshold_us, 100, 100000)
MS_UINT_RW(bg_burst_penalty, bg_burst_penalty, 0, MS_PENALTY_MAX - PC_FP_ONE)
MS_UINT_RW(bg_pressure_extra, bg_pressure_extra, 0, MS_PENALTY_MAX - PC_FP_ONE)
MS_UINT_RW(reclaim_discount, reclaim_discount, 0, PC_FP_ONE - MS_DISCOUNT_MIN)
MS_UINT_RW(pressure_decay_ms, pressure_decay_ms, 100, 10000)
MS_UINT_RW(protect_fg_preempt, protect_fg_preempt, 0, 1)
MS_UINT_RW(bg_little_contain, bg_little_contain, 0, 1)
MS_UINT_RW(eevdf_latency, eevdf_latency, 0, 1)
MS_UINT_RW(cache_anchor, cache_anchor, 0, 1)

static ssize_t stats_show(struct kobject *k, struct kobj_attribute *a,
			  char *buf)
{
	unsigned long pen = 0, disc = 0, shield = 0, stalls = 0;
	unsigned long little = 0, eevdf_f = 0, eevdf_d = 0, anch = 0;
	int t = atomic_read(&ms_tier);
	int cpu;

	for_each_possible_cpu(cpu) {
		pen += per_cpu(ms_stat_penalized, cpu);
		disc += per_cpu(ms_stat_discounted, cpu);
		shield += per_cpu(ms_stat_shielded, cpu);
		stalls += per_cpu(ms_stat_memstalls, cpu);
		little += per_cpu(ms_stat_little_steers, cpu);
		eevdf_f += per_cpu(ms_stat_eevdf_fast, cpu);
		eevdf_d += per_cpu(ms_stat_eevdf_defer, cpu);
		anch += per_cpu(ms_stat_anchored, cpu);
	}

	return scnprintf(buf, PAGE_SIZE,
			 "tier=%s pressure=%d burst_us=%u penalty=%u extra=%u discount=%u penalized=%lu discounted=%lu shielded=%lu little_steers=%lu eevdf_fast=%lu eevdf_defer=%lu anchored=%lu memstalls=%lu\n",
			 (t >= 0 && t < PC_TIER_MAX) ? tier_names[t] : "unknown",
			 ms_pressure_now(),
			 READ_ONCE(burst_threshold_us),
			 READ_ONCE(bg_burst_penalty),
			 READ_ONCE(bg_pressure_extra),
			 READ_ONCE(reclaim_discount),
			 pen, disc, shield, little, eevdf_f, eevdf_d, anch, stalls);
}
static struct kobj_attribute ms_attr_stats = __ATTR_RO(stats);

static struct attribute *ms_attrs[] = {
	&ms_attr_enabled.attr,
	&ms_attr_tier.attr,
	&ms_attr_pressure.attr,
	&ms_attr_burst_threshold_us.attr,
	&ms_attr_bg_burst_penalty.attr,
	&ms_attr_bg_pressure_extra.attr,
	&ms_attr_reclaim_discount.attr,
	&ms_attr_pressure_decay_ms.attr,
	&ms_attr_protect_fg_preempt.attr,
	&ms_attr_bg_little_contain.attr,
	&ms_attr_eevdf_latency.attr,
	&ms_attr_cache_anchor.attr,
	&ms_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(ms);

static struct kobj_type ms_ktype = {
	.sysfs_ops	= &kobj_sysfs_ops,
	.release	= pc_static_kobj_release,
	.default_groups = ms_groups,
};

int __init memsched_init(void)
{
	struct kobject *parent;
	int ret;

	ms_apply_tier(ms_detect_tier());
	atomic_long_set(&ms_last_decay_jiffies, (long)jiffies);
	pc_subsystems[PC_SUBSYS_MEMSCHED].apply_profile = ms_apply_profile;

	parent = pc_subsystems[PC_SUBSYS_MEMPULSE].registered ?
		 &pc_subsystems[PC_SUBSYS_MEMPULSE].kobj : pc_root_kobj;

	ret = kobject_init_and_add(&pc_subsystems[PC_SUBSYS_MEMSCHED].kobj,
				   &ms_ktype, parent, "%s",
				   pc_subsystems[PC_SUBSYS_MEMSCHED].name);
	if (!ret)
		pc_subsystems[PC_SUBSYS_MEMSCHED].registered = true;
	return ret;
}

void memsched_exit(void)
{
	if (pc_subsystems[PC_SUBSYS_MEMSCHED].registered) {
		kobject_put(&pc_subsystems[PC_SUBSYS_MEMSCHED].kobj);
		pc_subsystems[PC_SUBSYS_MEMSCHED].registered = false;
	}
}
