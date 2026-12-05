/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MemSched (v1.2.0): TruePSI memory/IO pressure engine + LAVD-Lite (scx_lavd +
 * BORE) latency-criticality + EEVDF wakeup/sleeper engine + soft big.LITTLE
 * background containment + non-starving CacheAnchor.
 *
 * - Coexists cleanly with BORE and uclamp (zero struct sched_entity edits).
 * - TruePSI: combines real kernel PSI 10s EWMA (psi_system.avg[PSI_MEM_SOME/FULL])
 *   with sustained tick-spanning memstall spikes (psi_memstall_tick), ending
 *   false 1024/1024 livelocks from 5-us ZRAM page faults.
 * - LAVD-Lite: combines RenderSprint/BinderPulse VIP status with BORE burst
 *   behavior so genuinely interactive short-burst threads preempt quickly while
 *   long foreground CPU hogs (JIT/GC/shader compile) don't starve frame loops.
 * - Non-starving CacheAnchor: protects warm VIP threads from busy little cores
 *   while allowing idle cores to rescue any thread waiting >= 500 us.
 */
#define pr_fmt(fmt) "memsched: " fmt

#include <linux/module.h>
#include <linux/mm.h>
#include <linux/atomic.h>
#include <linux/sysfs.h>
#include <linux/jiffies.h>
#include <linux/percpu.h>
#include <linux/sched/signal.h>
#ifdef CONFIG_PSI
#include <linux/cgroup.h>
#include <linux/psi.h>
#include <linux/sched/loadavg.h>
#endif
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
#define MS_SPIKE_CAP		512	/* transient spike cap (real PSI fills rest) */
#define MS_SPIKE_STEP		24	/* per real tick-spanning stall (>= 3.3ms) */
#define MS_DECAY_STEP		32
#define MS_ANCHOR_IDLE_MAX_NS	500000ULL /* allow idle rescue once waiting >= 0.5ms */

static const struct ms_tier_cfg ms_tiers[PC_TIER_MAX] = {
	[PC_TIER_2GB] = { 2500, 320, 320, 320, 1200, true  },
	[PC_TIER_4GB] = { 3500, 224, 256, 256,  900, true  },
	[PC_TIER_6GB] = { 5000, 144, 160, 192,  700, true  },
	[PC_TIER_8GB] = { 8000,  80,  96, 128,  500, false },
};

static atomic_t ms_enabled		= ATOMIC_INIT(1);
static atomic_t ms_tier			= ATOMIC_INIT(PC_TIER_4GB);
static atomic_t ms_spike_level		= ATOMIC_INIT(0); /* 0..MS_SPIKE_CAP */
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
static DEFINE_PER_CPU(unsigned long, ms_stat_audio_shielded);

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

/*
 * Legacy entry hook kept for API compatibility (counts entries without
 * inflating pressure on 5-us ZRAM faults). Real spike tracking runs via
 * pulsecore_memsched_on_memstall_tick() in psi_memstall_tick().
 */
void pulsecore_memsched_on_memstall(void)
{
	if (!pc_running() || !atomic_read(&ms_enabled))
		return;
	raw_cpu_inc(ms_stat_memstalls);
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_on_memstall);

/*
 * TruePSI spike hook: called from kernel/sched/psi.c:psi_memstall_tick() ONLY
 * when a task remains stalled in memory across a full scheduler tick (~3.3ms).
 */
void pulsecore_memsched_on_memstall_tick(void)
{
	int old, next;

	if (!pc_running() || !atomic_read(&ms_enabled))
		return;

	raw_cpu_inc(ms_stat_memstalls);

	do {
		old = atomic_read(&ms_spike_level);
		if (old >= MS_SPIKE_CAP)
			break;
		next = min(old + MS_SPIKE_STEP, MS_SPIKE_CAP);
	} while (atomic_cmpxchg(&ms_spike_level, old, next) != old);

	if (old == 0)
		atomic_long_set(&ms_last_decay_jiffies, (long)jiffies);
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_on_memstall_tick);

static int ms_spike_now(void)
{
	int level = atomic_read(&ms_spike_level);
	unsigned long now, last, step_jiffies, elapsed;
	unsigned int steps;

	if (level <= 0)
		return 0;

	now = jiffies;
	last = (unsigned long)atomic_long_read(&ms_last_decay_jiffies);
	step_jiffies = msecs_to_jiffies(READ_ONCE(pressure_decay_ms) >> 4);
	if (!step_jiffies)
		step_jiffies = 1;

	if (!time_after_eq(now, last + step_jiffies))
		return level;

	elapsed = now - last;
	steps = (unsigned int)min_t(unsigned long, elapsed / step_jiffies, 16UL);
	if (!steps)
		return level;

	if (atomic_long_cmpxchg(&ms_last_decay_jiffies, (long)last,
				(long)(steps >= 16U ? now :
				       (last + steps * step_jiffies))) == (long)last) {
		int drop = (int)(steps * MS_DECAY_STEP);
		int old, next;

		do {
			old = atomic_read(&ms_spike_level);
			next = (old > drop) ? (old - drop) : 0;
		} while (atomic_cmpxchg(&ms_spike_level, old, next) != old);
		return next;
	}

	return atomic_read(&ms_spike_level);
}

#ifdef CONFIG_PSI
static inline int ms_psi_pair_score(enum psi_states some_st,
				    enum psi_states full_st)
{
	unsigned long avg_some, avg_full;
	unsigned int some_t, full_t, s_pen, f_pen;

	if (static_branch_unlikely(&psi_disabled))
		return 0;

	avg_some = READ_ONCE(psi_system.avg[some_st][0]);
	avg_full = READ_ONCE(psi_system.avg[full_st][0]);

	/* Convert FIXED_1 (2048) percent to tenths of a percent (0..1000). */
	some_t = (unsigned int)min_t(unsigned long,
				     (avg_some * 10UL) >> FSHIFT, 1000UL);
	full_t = (unsigned int)min_t(unsigned long,
				     (avg_full * 10UL) >> FSHIFT, 1000UL);

	/* some: 0..40% -> 0..512; full: 0..20% -> 0..512. */
	s_pen = min_t(unsigned int, (some_t * 512U) / 400U, 512U);
	f_pen = min_t(unsigned int, (full_t * 512U) / 200U, 512U);
	return (int)min_t(unsigned int, s_pen + f_pen, PC_FP_ONE);
}
#else
static inline int ms_psi_pair_score(int some_st, int full_st)
{
	return 0;
}
#endif

static int ms_pressure_now(void)
{
	int psi_mem = 0;
	int spike = ms_spike_now();

#ifdef CONFIG_PSI
	psi_mem = ms_psi_pair_score(PSI_MEM_SOME, PSI_MEM_FULL);
#endif
	return min_t(int, max(psi_mem, spike) + (min(psi_mem, spike) >> 1),
		     (int)PC_FP_ONE);
}

int pulsecore_memsched_pressure(void)
{
	if (!pc_running() || !atomic_read(&ms_enabled))
		return 0;
	return ms_pressure_now();
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_pressure);

int pulsecore_memsched_io_pressure(void)
{
	if (!pc_running() || !atomic_read(&ms_enabled))
		return 0;
#ifdef CONFIG_PSI
	return ms_psi_pair_score(PSI_IO_SOME, PSI_IO_FULL);
#else
	return 0;
#endif
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_io_pressure);

static inline bool ms_user_task_is_fg(struct task_struct *t)
{
	if (pulsecore_binderpulse_is_boosted(t) ||
	    pulsecore_is_render_thread(t) ||
	    pulsecore_is_audio_thread(t))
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
 * or real memory pressure is active so 2x A75 big cores stay clean for VIPs.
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

	/* 3. Stamp FrameIdle for active VIPs so cpuidle skips 8 ms power-down. */
	if (pulsecore_is_render_thread(t) || pulsecore_binderpulse_is_vip(t))
		pulsecore_framepulse_note_vip_cpu(raw_smp_processor_id());

	/* 4. Foreground + BinderPulse-boosted tasks run unpenalized. */
	if (ms_user_task_is_fg(t)) {
		if (likely(t->signal) &&
		    READ_ONCE(t->signal->oom_score_adj) == 0)
			pulsecore_mempulse_note_fg_task(t);
		return vdelta;
	}

	/* 5. Background user task: burst + TruePSI pressure dampening. */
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

	/*
	 * AudioShield (v1.3.0): always shield running audio/media decoder
	 * feeders from background preemption (even at pressure == 0) to
	 * eliminate ALSA/AGDSP DMA buffer underruns ("trrrttt" buzz).
	 */
	if (pulsecore_is_audio_thread(curr)) {
		raw_cpu_inc(ms_stat_audio_shielded);
		raw_cpu_inc(ms_stat_shielded);
		return false;
	}

	if (ms_pressure_now() >= (int)(PC_FP_ONE / 2)) {
		raw_cpu_inc(ms_stat_shielded);
		return false;
	}
	return true;
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_allow_preempt);

/*
 * LAVD-Lite latency-criticality classifier (inspired by scx_lavd + BORE):
 * - Always critical: RenderSprint VIPs and sync BinderPulse workers.
 * - Foreground threads: dynamically classified using BORE burst behavior so
 *   short-burst interactive UI/input/audio loops preempt immediately, while
 *   long CPU-bound foreground workers (>= 8 ms continuous burst, e.g. ART JIT,
 *   HeapTaskDaemon, shader compile) don't preempt active render threads.
 */
static inline bool ms_task_is_latency_crit(struct task_struct *t)
{
	if (pulsecore_is_render_thread(t) ||
	    pulsecore_is_audio_thread(t) ||
	    pulsecore_binderpulse_is_boosted(t))
		return true;
	if (t->policy == SCHED_BATCH || t->policy == SCHED_IDLE)
		return false;
	if (task_nice(t) >= 5)
		return false;
	if (likely(t->signal) && READ_ONCE(t->signal->oom_score_adj) <= 0) {
#ifdef CONFIG_SCHED_BORE
		u64 btime = READ_ONCE(t->se.burst_time);

		if (btime >= 8000000ULL)
			return false;
		if (btime < 2000000ULL &&
		    READ_ONCE(t->se.prev_burst_penalty) <= 16U)
			return true;
#endif
		if (pulsecore_framepulse_boost_active() ||
		    pulsecore_framepulse_launch_active() ||
		    task_nice(t) < 0)
			return true;
	}
	return false;
}

/*
 * Non-starving CacheAnchor (v1.2.0):
 * Called from can_migrate_task() ONLY for non-running (wait-queued) tasks when
 * src_cap > dst_cap, src_rq->nr_running <= 2, and nr_balance_failed == 0.
 * - Protects strictly RenderSprint VIP and BinderPulse VIP threads (never
 *   random background-in-app helpers).
 * - Against a BUSY little core (!dst_idle): anchors VIP to preserve A75 L2.
 * - Against an IDLE little core (dst_idle): only anchors for < 500 us of
 *   runqueue overlap; once delta_ns >= 500 us, allows immediate idle rescue
 *   so 2 VIP threads never starve each other on the 2-core A75 cluster.
 */
bool pulsecore_memsched_anchor_big(struct task_struct *p, bool dst_idle,
				   u64 delta_ns)
{
	if (!pc_running() || !atomic_read(&ms_enabled) ||
	    !READ_ONCE(cache_anchor) || !p)
		return false;
	if (p->flags & (PF_KTHREAD | PF_KSWAPD | PF_MEMALLOC | PF_EXITING))
		return false;
	if (pulsecore_guard_is_degraded() ||
	    pulsecore_thermflow_headroom() < 512U)
		return false;

	if (!pulsecore_is_render_thread(p) &&
	    !pulsecore_binderpulse_is_vip(p))
		return false;

	if (dst_idle && delta_ns >= MS_ANCHOR_IDLE_MAX_NS)
		return false;

	raw_cpu_inc(ms_stat_anchored);
	return true;
}
EXPORT_SYMBOL_GPL(pulsecore_memsched_anchor_big);

/*
 * EEVDF-inspired wakeup granularity scaling (Linux 6.6 EEVDF + 6.2 latency_nice
 * recreation, zero struct sched_entity edits).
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
 * EEVDF-inspired lag-bounded sleeper placement (place_entity).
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
	unsigned long little = 0, eevdf_f = 0, eevdf_d = 0, anch = 0, aud = 0;
	int t = atomic_read(&ms_tier);
	int cpu;

	for_each_possible_cpu(cpu) {
		little += per_cpu(ms_stat_little_steers, cpu);
		eevdf_f += per_cpu(ms_stat_eevdf_fast, cpu);
		eevdf_d += per_cpu(ms_stat_eevdf_defer, cpu);
		anch += per_cpu(ms_stat_anchored, cpu);
		aud += per_cpu(ms_stat_audio_shielded, cpu);
	}

	return scnprintf(buf, size,
			 "ms_enabled=%d\nms_tier=%s\nms_pressure=%d\nms_io_pressure=%d\nms_little_steers=%lu\nms_eevdf_fast=%lu\nms_eevdf_defer=%lu\nms_anchored=%lu\nms_audio_shielded=%lu\n",
			 atomic_read(&ms_enabled),
			 (t >= 0 && t < PC_TIER_MAX) ? tier_names[t] : "unknown",
			 ms_pressure_now(),
			 pulsecore_memsched_io_pressure(),
			 little, eevdf_f, eevdf_d, anch, aud);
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
			 "tier=%s pressure=%d io_pressure=%d spike=%d burst_us=%u penalty=%u extra=%u discount=%u penalized=%lu discounted=%lu shielded=%lu little_steers=%lu eevdf_fast=%lu eevdf_defer=%lu anchored=%lu memstalls=%lu\n",
			 (t >= 0 && t < PC_TIER_MAX) ? tier_names[t] : "unknown",
			 ms_pressure_now(),
			 pulsecore_memsched_io_pressure(),
			 ms_spike_now(),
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
