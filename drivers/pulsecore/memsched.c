/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MemSched (v0.5.0): RAM-tier & PSI memory-pressure coupled CFS scheduler aid.
 *
 * Designed to coexist cleanly with BORE and uclamp:
 * - Scales ONLY vruntime delta (never mutates delta_exec / cgroup accounting).
 * - Discounts kswapd / PF_MEMALLOC reclaimers so memory recovery stays fast.
 * - Never penalizes general kernel threads (kworker, mmcqd, IRQ, f2fs).
 * - Classifies Android foreground vs background via oom_score_adj + nice/policy.
 * - Exports lock-free memory pressure (0..1024) for PulseLink / IOFlow.
 * - All hot-path operations are lock-free with per-CPU telemetry counters.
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
	unsigned int bg_burst_penalty;	/* per-1024 vruntime add when burst > thresh */
	unsigned int bg_pressure_extra;	/* per-1024 vruntime add at max PSI pressure */
	unsigned int reclaim_discount;	/* per-1024 vruntime discount for reclaim */
	unsigned int pressure_decay_ms;	/* time to decay pressure from 1024 -> 0 */
	bool protect_fg_preempt;
};

/*
 * Bounded multipliers so every runnable task guarantees forward progress:
 * - reclaim discount >= 0.5x (512/1024)
 * - background penalty <= 2.5x (2560/1024)
 */
#define MS_PENALTY_MAX		2560U	/* 2.5x */
#define MS_DISCOUNT_MIN		512U	/* 0.5x */
#define MS_PRESSURE_STEP	64
#define MS_DECAY_STEP		32

static const struct ms_tier_cfg ms_tiers[PC_TIER_MAX] = {
	/* burst_us  bg_pen  extra  discount  decay_ms  fg_shield */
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
static unsigned int profile_penalty_scale = PC_FP_ONE;

/* Lock-free per-CPU telemetry counters (zero cacheline bouncing in CFS). */
static DEFINE_PER_CPU(unsigned long, ms_stat_penalized);
static DEFINE_PER_CPU(unsigned long, ms_stat_discounted);
static DEFINE_PER_CPU(unsigned long, ms_stat_shielded);
static DEFINE_PER_CPU(unsigned long, ms_stat_memstalls);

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

/* ---- PSI hook: called from psi_memstall_enter() (preemptible context!) ---- */
void pulsecore_memsched_on_memstall(void)
{
	int old, next;

	if (!pc_running() || !atomic_read(&ms_enabled))
		return;

	atomic_long_set(&ms_last_decay_jiffies, (long)jiffies);
	raw_cpu_inc(ms_stat_memstalls);

	do {
		old = atomic_read(&ms_pressure_level);
		if (old >= (int)PC_FP_ONE)
			break;
		next = min(old + MS_PRESSURE_STEP, (int)PC_FP_ONE);
	} while (atomic_cmpxchg(&ms_pressure_level, old, next) != old);
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_on_memstall);

/*
 * Lock-free lazy pressure decay. Advances ms_last_decay_jiffies atomically
 * via cmpxchg so concurrent CPUs never double-decay or underflow negative.
 */
static int ms_pressure_now(void)
{
	int level = atomic_read(&ms_pressure_level);
	unsigned long now, last, step_jiffies, elapsed;
	unsigned int steps;

	if (level <= 0)
		return 0;

	now = jiffies;
	last = (unsigned long)atomic_long_read(&ms_last_decay_jiffies);
	/* 32 steps of 32 = 1024 over pressure_decay_ms. */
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

/*
 * Android-aware foreground classification (KMI-safe, lock-free).
 * Caller handles PF_KSWAPD / PF_MEMALLOC / PF_KTHREAD / PF_EXITING first.
 * Foreground = normal policy, nice < 5, and Android oom_score_adj <= 200.
 */
static inline bool ms_user_task_is_fg(struct task_struct *t)
{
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
 * ---- CFS hook 1: scale ONLY vruntime increment in update_curr() ----
 * Runs under rq->lock (atomic context). Never modifies delta_exec.
 */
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

	/* 1. Reclaimers (kswapd or direct-reclaim tasks): discount vruntime. */
	if (unlikely(t->flags & (PF_KSWAPD | PF_MEMALLOC))) {
		unsigned int disc = min(READ_ONCE(reclaim_discount),
					PC_FP_ONE - MS_DISCOUNT_MIN);

		if (!disc)
			return vdelta;
		mult = PC_FP_ONE - disc;
		raw_cpu_inc(ms_stat_discounted);
		scaled = (vdelta * mult) >> 10;
		return scaled ? scaled : 1;
	}

	/* 2. Never penalize general kernel threads (kworker, IO, IRQ, GPU). */
	if (t->flags & PF_KTHREAD)
		return vdelta;

	/* 3. Foreground userspace tasks run unpenalized and feed MemPulse fg chain. */
	if (ms_user_task_is_fg(t)) {
		if (likely(t->signal) &&
		    READ_ONCE(t->signal->oom_score_adj) == 0)
			pulsecore_mempulse_note_fg_task(t);
		return vdelta;
	}

	/* 4. Background userspace task: apply burst & PSI-pressure dampening. */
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

/*
 * ---- CFS hook 2: wake-preemption shield in check_preempt_wakeup() ----
 * Prevents background userspace wakees from preempting a running foreground
 * task while memory pressure is elevated.
 */
bool pulsecore_memsched_allow_preempt(struct task_struct *wakee,
				      struct task_struct *curr)
{
	if (!pc_running() || !atomic_read(&ms_enabled) ||
	    !READ_ONCE(protect_fg_preempt) || !wakee || !curr)
		return true;

	/* Never block kernel threads, reclaimers, or exiting tasks. */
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

int ms_telemetry_snprint(char *buf, size_t size)
{
	int t = atomic_read(&ms_tier);

	return scnprintf(buf, size,
			 "ms_enabled=%d\nms_tier=%s\nms_pressure=%d\n",
			 atomic_read(&ms_enabled),
			 (t >= 0 && t < PC_TIER_MAX) ? tier_names[t] : "unknown",
			 ms_pressure_now());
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

static ssize_t stats_show(struct kobject *k, struct kobj_attribute *a,
			  char *buf)
{
	unsigned long pen = 0, disc = 0, shield = 0, stalls = 0;
	int t = atomic_read(&ms_tier);
	int cpu;

	for_each_possible_cpu(cpu) {
		pen += per_cpu(ms_stat_penalized, cpu);
		disc += per_cpu(ms_stat_discounted, cpu);
		shield += per_cpu(ms_stat_shielded, cpu);
		stalls += per_cpu(ms_stat_memstalls, cpu);
	}

	return scnprintf(buf, PAGE_SIZE,
			 "tier=%s pressure=%d burst_us=%u penalty=%u extra=%u discount=%u penalized=%lu discounted=%lu shielded=%lu memstalls=%lu\n",
			 (t >= 0 && t < PC_TIER_MAX) ? tier_names[t] : "unknown",
			 ms_pressure_now(),
			 READ_ONCE(burst_threshold_us),
			 READ_ONCE(bg_burst_penalty),
			 READ_ONCE(bg_pressure_extra),
			 READ_ONCE(reclaim_discount),
			 pen, disc, shield, stalls);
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
