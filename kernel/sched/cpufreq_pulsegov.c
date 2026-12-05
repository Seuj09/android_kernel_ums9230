// SPDX-License-Identifier: GPL-2.0
/*
 * PulseGov (PulseCore v1.3.0) — Scheduler-driven, closed-loop mobile CPUFreq
 * governor for big.LITTLE Android kernels (100% GKI 5.4 KMI-safe).
 *
 * Innovations & v1.3.0 Upgrades:
 *  1. PulseLead (Noise-Gated PELT Acceleration Predictor): computes positive
 *     util velocity ONLY on the updating CPU over [1 ms .. 16 ms] windows with
 *     delta >= 32 (~3.1%), eliminating 6-core cross-CPU thrashing & jitter.
 *  2. AudioShield Reflex: caches per-CPU audio/media feeder state under local
 *     rq->lock and grants 0 us ReflexRamp without raising idle floors.
 *  3. FEAS-Lite GPU-Sync: when PulseGPU signals sustained GPU saturation AND
 *     the SoC is warming (budget < 920), gently sheds big-cluster margin (-8%,
 *     floor 10%) and delays knee snap (+6%, cap 85%) so thermal headroom stays
 *     with Mali-G57 instead of wasting power on CPU stalls.
 *  4. ClusterMorph + Margin-Aware PulseKick: proactive touch/launch pre-warm
 *     applies scaled cluster margin so Cortex-A75 actually steps above 768 MHz.
 *  5. Native FrameIdle Coupling: stamps active RenderSprint/Binder VIP CPUs so
 *     cpuidle skips 8 ms deep power-down between 30/60/90 FPS frames.
 */
#define pr_fmt(fmt) "pulsegov: " fmt

#include "sched.h"

#include <linux/sched/cpufreq.h>
#include <linux/sched/signal.h>
#include <linux/sched/clock.h>
#include <linux/pulsecore.h>
#include <trace/events/power.h>

#define PGOV_IOWAIT_MIN		(SCHED_CAPACITY_SCALE / 8)
#define PGOV_SLOPE_MIN_NS	(1ULL * NSEC_PER_MSEC)
#define PGOV_SLOPE_WINDOW_NS	(16ULL * NSEC_PER_MSEC)
#define PGOV_SLOPE_MIN_DELTA	32UL
#define PGOV_FG_ACTIVE_UTIL	32UL
#define PGOV_IDLE_DROP_UTIL	32UL
#define PGOV_MAX_POLICIES	4U

struct pgov_tunables {
	struct gov_attr_set	attr_set;
	unsigned int		up_rate_limit_us;
	unsigned int		down_rate_limit_us;
	int			big_margin;
	int			little_margin;
	unsigned int		slope_gain;
	unsigned int		big_knee_pct;
	unsigned int		fg_floor_util;
	unsigned int		synced_gen;
	bool			user_override;
};

struct pgov_policy {
	struct cpufreq_policy	*policy;
	struct pgov_tunables	*tunables;
	struct list_head	tunables_hook;

	raw_spinlock_t		update_lock;
	u64			last_freq_update_time;
	unsigned int		next_freq;
	unsigned int		cached_raw_freq;
	bool			is_big_cluster;

	/* Slow-switch worker path (for drivers like sprd-cpufreq-v2): */
	struct irq_work		irq_work;
	struct kthread_work	work;
	struct mutex		work_lock;
	struct kthread_worker	worker;
	struct task_struct	*thread;
	bool			work_in_progress;

	bool			limits_changed;
	bool			need_freq_update;
};

struct pgov_cpu {
	struct update_util_data	update_util;
	struct pgov_policy	*pg_policy;
	unsigned int		cpu;

	bool			iowait_boost_pending;
	unsigned int		iowait_boost;
	u64			last_update;

	/* Cached under local rq->lock (safe to read from sibling CPUs). */
	bool			curr_is_vip;
	bool			curr_is_audio;
	bool			curr_is_top;
	unsigned int		curr_bp_floor;

	unsigned long		prev_util;
	u64			prev_util_time;
	unsigned long		bw_dl;
	unsigned long		max;
};

static DEFINE_PER_CPU(struct pgov_cpu, pgov_cpu);
static DEFINE_PER_CPU(unsigned long, pgov_stat_ups);
static DEFINE_PER_CPU(unsigned long, pgov_stat_downs);
static DEFINE_PER_CPU(unsigned long, pgov_stat_reflex);
static DEFINE_PER_CPU(unsigned long, pgov_stat_leads);
static DEFINE_PER_CPU(unsigned long, pgov_stat_kicks);
static atomic_t pgov_active_policies = ATOMIC_INIT(0);
static struct pgov_policy __rcu *pgov_active_list[PGOV_MAX_POLICIES];
static atomic_long_t pgov_last_kick_jiffies = ATOMIC_LONG_INIT(0);

static DEFINE_MUTEX(pgov_global_lock);
static struct pgov_tunables *pgov_global_tunables;

static void pgov_load_profile_params(struct pgov_tunables *t, unsigned int gen)
{
	struct pulsecore_gov_params cfg;

	pulsecore_get_gov_params(&cfg);
	WRITE_ONCE(t->up_rate_limit_us, cfg.up_rate_limit_us);
	WRITE_ONCE(t->down_rate_limit_us, cfg.down_rate_limit_us);
	WRITE_ONCE(t->big_margin, cfg.big_margin);
	WRITE_ONCE(t->little_margin, cfg.little_margin);
	WRITE_ONCE(t->slope_gain, cfg.slope_gain);
	WRITE_ONCE(t->big_knee_pct, cfg.big_knee_pct);
	WRITE_ONCE(t->fg_floor_util, cfg.fg_floor_util);
	WRITE_ONCE(t->user_override, false);
	WRITE_ONCE(t->synced_gen, gen);
}

static inline void pgov_sync_profile_if_needed(struct pgov_tunables *t)
{
	unsigned int gen = pulsecore_profile_gen();

	if (unlikely(READ_ONCE(t->synced_gen) != gen))
		pgov_load_profile_params(t, gen);
}

static inline unsigned int pgov_budget_scale(void)
{
	unsigned int hr = pulsecore_thermflow_headroom();
	unsigned int gs = pulsecore_guard_boost_scale();

	return min(hr, gs);
}

static inline bool pgov_task_is_top_app(struct task_struct *p)
{
	if (!p || (p->flags & (PF_KTHREAD | PF_EXITING)))
		return false;
	if (p->policy == SCHED_BATCH || p->policy == SCHED_IDLE)
		return false;
	if (task_nice(p) >= 5)
		return false;
	return likely(p->signal) && READ_ONCE(p->signal->oom_score_adj) == 0;
}

/*
 * Must ONLY be called on the local updating CPU whose rq->lock is held.
 * Caches task classification so sibling CPUs never dereference remote rq->curr.
 */
static inline void pgov_update_local_meta(struct pgov_cpu *pg_cpu)
{
	struct rq *rq = cpu_rq(pg_cpu->cpu);
	struct task_struct *curr = rq->curr;

	if (rq->cfs.h_nr_running > 0 && curr &&
	    !(curr->flags & (PF_KTHREAD | PF_EXITING))) {
		bool is_vip = pulsecore_is_render_thread(curr) ||
			      pulsecore_binderpulse_is_vip(curr);

		pg_cpu->curr_is_vip = is_vip;
		pg_cpu->curr_is_audio = pulsecore_is_audio_thread(curr);
		pg_cpu->curr_is_top = is_vip || pgov_task_is_top_app(curr);
		pg_cpu->curr_bp_floor = pulsecore_binderpulse_util_floor(curr);
		if (is_vip)
			pulsecore_framepulse_note_vip_cpu(pg_cpu->cpu);
	} else {
		pg_cpu->curr_is_vip = false;
		pg_cpu->curr_is_audio = false;
		pg_cpu->curr_is_top = false;
		pg_cpu->curr_bp_floor = 0;
	}
}

/* Self-contained PELT+UCLAMP+RT+DL+IRQ util (zero dependency on schedutil.o). */
static unsigned long pgov_cpu_util(int cpu, unsigned long util_cfs,
				   unsigned long max)
{
	unsigned long dl_util, util, irq;
	struct rq *rq = cpu_rq(cpu);

	if (!uclamp_is_used() && rt_rq_is_runnable(&rq->rt))
		return max;

	irq = cpu_util_irq(rq);
	if (unlikely(irq >= max))
		return max;

	util = util_cfs + cpu_util_rt(rq);
	util = uclamp_rq_util_with(rq, util, NULL);

	dl_util = cpu_util_dl(rq);
	if (util + dl_util >= max)
		return max;

	util = scale_irq_capacity(util, irq, max);
	util += irq;
	util += cpu_bw_dl(rq);

	return min(max, util);
}

static unsigned long pgov_get_util(struct pgov_cpu *pg_cpu, u64 time,
				   bool is_self, bool *reflex_out)
{
	struct pgov_policy *pg_policy = pg_cpu->pg_policy;
	struct pgov_tunables *tun = pg_policy->tunables;
	struct rq *rq = cpu_rq(pg_cpu->cpu);
	unsigned long util_cfs = cpu_util_cfs(rq);
	unsigned long max = arch_scale_cpu_capacity(pg_cpu->cpu);
	unsigned long raw_util, util, floor_util = 0;
	unsigned int budget = pgov_budget_scale();
	bool reflex = false;

	pg_cpu->max = max;
	pg_cpu->bw_dl = cpu_bw_dl(rq);

	raw_util = pgov_cpu_util(pg_cpu->cpu, util_cfs, max);
	util = raw_util;

	/*
	 * 1. PulseLead: PELT acceleration derivative predictor.
	 * Only evaluated on the updating CPU (is_self) over [1ms..16ms] windows
	 * with du >= 16 so sibling cluster callbacks never clobber prev_util or
	 * spam leads on 1-unit PELT jitter.
	 */
	if (is_self) {
		if (rq->cfs.h_nr_running > 0 && budget > 0) {
			unsigned int gain = READ_ONCE(tun->slope_gain);
			s64 dt = (s64)(time - pg_cpu->prev_util_time);

			if (gain && dt >= (s64)PGOV_SLOPE_MIN_NS &&
			    dt <= (s64)PGOV_SLOPE_WINDOW_NS &&
			    raw_util > pg_cpu->prev_util + PGOV_SLOPE_MIN_DELTA) {
				unsigned long du = raw_util - pg_cpu->prev_util;
				unsigned long lead = (du * gain) >> 8;

				lead = (lead * budget) >> 10;
				if (lead > (max >> 2))
					lead = max >> 2;
				if (lead) {
					util = min(max, raw_util + lead);
					raw_cpu_inc(pgov_stat_leads);
				}
			}
		}
		if ((s64)(time - pg_cpu->prev_util_time) >= (s64)PGOV_SLOPE_MIN_NS ||
		    pg_cpu->prev_util_time == 0) {
			pg_cpu->prev_util = raw_util;
			pg_cpu->prev_util_time = time;
		}
	}

	/* 2. FramePulse + LaunchPulse + BinderPulse + active VIP/Top-App floor. */
	if (rq->cfs.h_nr_running > 0) {
		unsigned int fp_floor = pulsecore_framepulse_util_floor();
		unsigned int bp_floor = pg_cpu->curr_bp_floor;
		unsigned int pc_floor = max(fp_floor, bp_floor);

		if (fp_floor || bp_floor || pg_cpu->curr_is_vip ||
		    pg_cpu->curr_is_audio)
			reflex = true;

		/*
		 * Apply sustained fg_floor_util to active VIP render/game/IPC
		 * threads unconditionally, and to generic top-app threads only
		 * when actively loaded (raw_util >= 32) so idle wakeups rest.
		 */
		if (budget > 0 &&
		    (pg_cpu->curr_is_vip ||
		     (pg_cpu->curr_is_top && raw_util >= PGOV_FG_ACTIVE_UTIL))) {
			unsigned int fg_fl = (READ_ONCE(tun->fg_floor_util) *
					      budget) >> 10;

			if (fg_fl > pc_floor)
				pc_floor = fg_fl;
		}

		if (pc_floor) {
			floor_util = (max * pc_floor) >> 10;
			if (util < floor_util)
				util = floor_util;
		}
	}

	if (reflex_out)
		*reflex_out = reflex;
	return util;
}

static bool pgov_iowait_reset(struct pgov_cpu *pg_cpu, u64 time, bool set)
{
	s64 delta_ns = time - pg_cpu->last_update;

	if (delta_ns <= TICK_NSEC)
		return false;

	pg_cpu->iowait_boost = set ? PGOV_IOWAIT_MIN : 0;
	pg_cpu->iowait_boost_pending = set;
	return true;
}

static void pgov_iowait_boost(struct pgov_cpu *pg_cpu, u64 time,
			      unsigned int flags)
{
	bool set = flags & SCHED_CPUFREQ_IOWAIT;

	if (pg_cpu->iowait_boost && pgov_iowait_reset(pg_cpu, time, set))
		return;
	if (!set)
		return;
	if (pg_cpu->iowait_boost_pending)
		return;
	pg_cpu->iowait_boost_pending = true;

	if (pg_cpu->iowait_boost) {
		pg_cpu->iowait_boost = min_t(unsigned int,
					     pg_cpu->iowait_boost << 1,
					     SCHED_CAPACITY_SCALE);
		return;
	}
	pg_cpu->iowait_boost = PGOV_IOWAIT_MIN;
}

static unsigned long pgov_iowait_apply(struct pgov_cpu *pg_cpu, u64 time,
				       unsigned long util, unsigned long max,
				       bool is_self)
{
	unsigned long boost;
	struct rq *rq;

	if (!pg_cpu->iowait_boost)
		return util;
	if (pgov_iowait_reset(pg_cpu, time, false))
		return util;

	if (!pg_cpu->iowait_boost_pending) {
		pg_cpu->iowait_boost >>= 1;
		if (pg_cpu->iowait_boost < PGOV_IOWAIT_MIN) {
			pg_cpu->iowait_boost = 0;
			return util;
		}
	}
	pg_cpu->iowait_boost_pending = false;

	boost = (pg_cpu->iowait_boost * max) >> SCHED_CAPACITY_SHIFT;
	rq = cpu_rq(pg_cpu->cpu);
#ifdef CONFIG_UCLAMP_TASK
	if (uclamp_is_used() && !(rq->uclamp_flags & UCLAMP_FLAG_IDLE)) {
		unsigned long umax = READ_ONCE(rq->uclamp[UCLAMP_MAX].value);

		if (umax && boost > umax)
			boost = umax;
	}
#endif
	if (is_self)
		boost = pulsecore_ioflow_cap_iowait_boost(rq->curr, boost, max);
	else if (!pg_cpu->curr_is_top && !pulsecore_framepulse_boost_active())
		boost = min(boost, max >> 2);
	return max(boost, util);
}

static unsigned int pgov_get_next_freq(struct pgov_policy *pg_policy,
				       unsigned long util, unsigned long max)
{
	struct cpufreq_policy *policy = pg_policy->policy;
	struct pgov_tunables *tun = pg_policy->tunables;
	unsigned int freq = arch_scale_freq_invariant() ?
				policy->cpuinfo.max_freq : policy->cur;
	unsigned int budget = pgov_budget_scale();
	int margin;
	unsigned long knee_util;
	bool force_update, gpu_bound;

	margin = pg_policy->is_big_cluster ?
		 READ_ONCE(tun->big_margin) : READ_ONCE(tun->little_margin);

	/* Scale headroom margin smoothly when thermally or stability constrained. */
	if (margin > 10 && budget < 1024U)
		margin = 10 + (((margin - 10) * (int)budget) >> 10);

	/*
	 * FEAS-Lite GPU-Sync: when Mali-G57 is pegged (>= 85% busy @ >= 90%
	 * max OPP) AND the SoC is warming (budget < 920), trim excess big-core
	 * margin so thermal budget goes to GPU clocks rather than CPU stalls.
	 */
	gpu_bound = pg_policy->is_big_cluster &&
		    budget < 920U &&
		    pulsecore_pulsegpu_is_gpu_bound();
	if (gpu_bound && margin > 10)
		margin = max(margin - 8, 10);
	margin = clamp(margin, -50, 80);

	/* ClusterMorph big-core knee snap: eliminate slow mid-OPP dwell on A75. */
	if (pg_policy->is_big_cluster && budget >= 512U) {
		unsigned int knee = clamp(READ_ONCE(tun->big_knee_pct), 40U, 95U);

		if (gpu_bound)
			knee = min(knee + 6U, 85U);

		knee_util = (max * knee) / 100UL;
		if (util >= knee_util && max > knee_util) {
			unsigned long extra = ((max - util) * 3UL) >> 2;

			util = min(max, util + extra);
		}
	}

	freq = (unsigned int)div64_u64((u64)(100 + margin) * (u64)freq *
				       (u64)util, (u64)max * 100ULL);
	if (freq < policy->min)
		freq = policy->min;
	if (freq > policy->max)
		freq = policy->max;

	/* Honor limits_changed immediately instead of returning a stale cache. */
	force_update = READ_ONCE(pg_policy->limits_changed) ||
		       pg_policy->need_freq_update;
	if (freq == pg_policy->cached_raw_freq && !force_update)
		return pg_policy->next_freq;

	pg_policy->need_freq_update = false;
	pg_policy->cached_raw_freq = freq;
	return cpufreq_driver_resolve_freq(policy, freq);
}

static bool pgov_should_commit(struct pgov_policy *pg_policy, u64 time,
			       unsigned int next_freq, bool reflex,
			       unsigned long max_util)
{
	struct pgov_tunables *tun = pg_policy->tunables;
	s64 delta_ns = (s64)(time - pg_policy->last_freq_update_time);
	s64 up_delay_ns = (s64)READ_ONCE(tun->up_rate_limit_us) * NSEC_PER_USEC;
	s64 down_delay_ns = (s64)READ_ONCE(tun->down_rate_limit_us) * NSEC_PER_USEC;

	if (unlikely(delta_ns < 0))
		delta_ns = 0;

	if (unlikely(READ_ONCE(pg_policy->limits_changed))) {
		WRITE_ONCE(pg_policy->limits_changed, false);
		pg_policy->need_freq_update = true;
		smp_mb();
		pg_policy->next_freq = next_freq;
		pg_policy->last_freq_update_time = time;
		return true;
	}

	if (next_freq == pg_policy->next_freq)
		return false;

	if (next_freq > pg_policy->next_freq) {
		/* ReflexRamp: bypass up_rate_limit on touch/launch/Binder/VIP. */
		if (reflex) {
			raw_cpu_inc(pgov_stat_reflex);
		} else if (delta_ns < up_delay_ns) {
			return false;
		}
		raw_cpu_inc(pgov_stat_ups);
	} else {
		/* GraceDrop: halve hold delay when the whole cluster is idle. */
		s64 eff_down = (max_util < PGOV_IDLE_DROP_UTIL && !reflex) ?
			       (down_delay_ns >> 1) : down_delay_ns;

		if (delta_ns < eff_down)
			return false;
		raw_cpu_inc(pgov_stat_downs);
	}

	pg_policy->next_freq = next_freq;
	pg_policy->last_freq_update_time = time;
	return true;
}

static void pgov_commit(struct pgov_policy *pg_policy, u64 time,
			unsigned int next_freq, bool reflex,
			unsigned long max_util)
{
	struct cpufreq_policy *policy = pg_policy->policy;

	if (!pgov_should_commit(pg_policy, time, next_freq, reflex, max_util))
		return;

	if (policy->fast_switch_enabled) {
		next_freq = cpufreq_driver_fast_switch(policy, next_freq);
		if (next_freq)
			policy->cur = next_freq;
		return;
	}

	if (!pg_policy->work_in_progress) {
		pg_policy->work_in_progress = true;
		irq_work_queue(&pg_policy->irq_work);
	}
}

static void pgov_update_single(struct update_util_data *hook, u64 time,
			       unsigned int flags)
{
	struct pgov_cpu *pg_cpu = container_of(hook, struct pgov_cpu, update_util);
	struct pgov_policy *pg_policy = pg_cpu->pg_policy;
	unsigned long util, max;
	unsigned int next_f;
	bool reflex = false;

	if (!cpufreq_this_cpu_can_update(pg_policy->policy))
		return;

	pgov_sync_profile_if_needed(pg_policy->tunables);
	pgov_update_local_meta(pg_cpu);
	pgov_iowait_boost(pg_cpu, time, flags);
	pg_cpu->last_update = time;

	util = pgov_get_util(pg_cpu, time, true, &reflex);
	max = pg_cpu->max;
	util = pgov_iowait_apply(pg_cpu, time, util, max, true);

	if (cpu_bw_dl(cpu_rq(pg_cpu->cpu)) > pg_cpu->bw_dl)
		WRITE_ONCE(pg_policy->limits_changed, true);

	next_f = pgov_get_next_freq(pg_policy, util, max);
	pgov_commit(pg_policy, time, next_f, reflex, util);
}

static void pgov_update_shared(struct update_util_data *hook, u64 time,
			       unsigned int flags)
{
	struct pgov_cpu *pg_cpu = container_of(hook, struct pgov_cpu, update_util);
	struct pgov_policy *pg_policy = pg_cpu->pg_policy;
	struct cpufreq_policy *policy = pg_policy->policy;
	unsigned long max_util = 0, max_cap = 1;
	unsigned int j, next_f;
	bool reflex = false;

	if (!cpufreq_this_cpu_can_update(policy))
		return;

	raw_spin_lock(&pg_policy->update_lock);

	pgov_sync_profile_if_needed(pg_policy->tunables);
	pgov_update_local_meta(pg_cpu);
	pgov_iowait_boost(pg_cpu, time, flags);
	pg_cpu->last_update = time;

	for_each_cpu(j, policy->cpus) {
		struct pgov_cpu *j_cpu = &per_cpu(pgov_cpu, j);
		bool is_self = (j_cpu == pg_cpu);
		bool j_ref = false;
		unsigned long j_util, j_max;
		s64 delta_ns = (s64)(time - j_cpu->last_update);

		if (delta_ns > TICK_NSEC) {
			j_cpu->iowait_boost = 0;
			j_cpu->iowait_boost_pending = false;
			if (!is_self && idle_cpu(j)) {
				j_cpu->curr_is_vip = false;
				j_cpu->curr_is_audio = false;
				j_cpu->curr_is_top = false;
				j_cpu->curr_bp_floor = 0;
				continue;
			}
		}

		j_util = pgov_get_util(j_cpu, time, is_self, &j_ref);
		j_max = j_cpu->max;
		j_util = pgov_iowait_apply(j_cpu, time, j_util, j_max, is_self);

		if (j_ref)
			reflex = true;
		if (j_util > max_util) {
			max_util = j_util;
			max_cap = j_max;
		}
	}

	if (cpu_bw_dl(cpu_rq(pg_cpu->cpu)) > pg_cpu->bw_dl)
		WRITE_ONCE(pg_policy->limits_changed, true);

	next_f = pgov_get_next_freq(pg_policy, max_util, max_cap);
	pgov_commit(pg_policy, time, next_f, reflex, max_util);

	raw_spin_unlock(&pg_policy->update_lock);
}

static void pgov_work(struct kthread_work *work)
{
	struct pgov_policy *pg_policy = container_of(work, struct pgov_policy, work);
	unsigned int freq;
	unsigned long flags;

	raw_spin_lock_irqsave(&pg_policy->update_lock, flags);
	freq = pg_policy->next_freq;
	pg_policy->work_in_progress = false;
	raw_spin_unlock_irqrestore(&pg_policy->update_lock, flags);

	mutex_lock(&pg_policy->work_lock);
	__cpufreq_driver_target(pg_policy->policy, freq, CPUFREQ_RELATION_L);
	mutex_unlock(&pg_policy->work_lock);
}

static void pgov_irq_work(struct irq_work *irq_work)
{
	struct pgov_policy *pg_policy =
		container_of(irq_work, struct pgov_policy, irq_work);

	kthread_queue_work(&pg_policy->worker, &pg_policy->work);
}

/*
 * PulseKick (v1.2.0): IRQ-safe, lock-free proactive cross-cluster frequency
 * pre-warm triggered on touch-down and cold/USAP app launch so the 2x A75
 * big cluster is already spun up before RenderThread's first instruction.
 * Uses sched_clock() to match rq_clock(rq) domain cleanly.
 */
void pulsecore_pulsegov_kick(unsigned int util_floor)
{
	unsigned long now = jiffies;
	unsigned long last = (unsigned long)atomic_long_read(&pgov_last_kick_jiffies);
	unsigned long min_gap = max_t(unsigned long, msecs_to_jiffies(8), 1UL);
	unsigned int budget, eff_floor, i;
	u64 now_ns;

	if (!util_floor || !atomic_read(&pgov_active_policies))
		return;
	if (!time_after_eq(now, last + min_gap))
		return;

	budget = pgov_budget_scale();
	if (!budget)
		return;
	eff_floor = (min(util_floor, 1024U) * budget) >> 10;
	if (!eff_floor)
		return;

	if (atomic_long_cmpxchg(&pgov_last_kick_jiffies, (long)last,
				(long)now) != (long)last)
		return;

	now_ns = sched_clock();

	rcu_read_lock();
	for (i = 0; i < PGOV_MAX_POLICIES; i++) {
		struct pgov_policy *pg_policy = rcu_dereference(pgov_active_list[i]);
		struct cpufreq_policy *policy;
		struct pgov_tunables *tun;
		unsigned long flags;
		unsigned int raw_f, target;
		int margin;

		if (!pg_policy)
			continue;

		if (!raw_spin_trylock_irqsave(&pg_policy->update_lock, flags))
			continue;

		policy = pg_policy->policy;
		tun = pg_policy->tunables;
		margin = pg_policy->is_big_cluster ?
			 READ_ONCE(tun->big_margin) :
			 READ_ONCE(tun->little_margin);
		if (margin > 10 && budget < 1024U)
			margin = 10 + (((margin - 10) * (int)budget) >> 10);
		margin = clamp(margin, 0, 80);

		raw_f = (unsigned int)div64_u64((u64)(100 + margin) *
						(u64)policy->cpuinfo.max_freq *
						(u64)eff_floor, 102400ULL);
		raw_f = clamp(raw_f, policy->min, policy->max);
		target = cpufreq_driver_resolve_freq(policy, raw_f);

		if (target > pg_policy->next_freq) {
			if (policy->fast_switch_enabled) {
				if (cpufreq_this_cpu_can_update(policy)) {
					unsigned int switched =
						cpufreq_driver_fast_switch(policy, target);

					if (switched) {
						policy->cur = switched;
						pg_policy->next_freq = target;
						pg_policy->cached_raw_freq = raw_f;
						pg_policy->last_freq_update_time = now_ns;
						raw_cpu_inc(pgov_stat_kicks);
					}
				}
			} else {
				pg_policy->next_freq = target;
				pg_policy->cached_raw_freq = raw_f;
				pg_policy->last_freq_update_time = now_ns;
				if (!pg_policy->work_in_progress) {
					pg_policy->work_in_progress = true;
					irq_work_queue(&pg_policy->irq_work);
				}
				raw_cpu_inc(pgov_stat_kicks);
			}
		}
		raw_spin_unlock_irqrestore(&pg_policy->update_lock, flags);
	}
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(pulsecore_pulsegov_kick);

int pulsecore_pulsegov_telemetry(char *buf, size_t size)
{
	unsigned long ups = 0, downs = 0, reflex = 0, leads = 0, kicks = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		ups += per_cpu(pgov_stat_ups, cpu);
		downs += per_cpu(pgov_stat_downs, cpu);
		reflex += per_cpu(pgov_stat_reflex, cpu);
		leads += per_cpu(pgov_stat_leads, cpu);
		kicks += per_cpu(pgov_stat_kicks, cpu);
	}

	return scnprintf(buf, size,
			 "pgov_policies=%d\npgov_ups=%lu\npgov_downs=%lu\npgov_reflex=%lu\npgov_leads=%lu\npgov_kicks=%lu\n",
			 atomic_read(&pgov_active_policies),
			 ups, downs, reflex, leads, kicks);
}
EXPORT_SYMBOL_GPL(pulsecore_pulsegov_telemetry);

/* ---------------- Sysfs tunables ---------------- */

static inline struct pgov_tunables *to_pgov_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct pgov_tunables, attr_set);
}

#define PGOV_UINT_ATTR(_name, _field, _min, _max)			\
static ssize_t _name##_show(struct gov_attr_set *attr_set, char *buf)	\
{									\
	struct pgov_tunables *t = to_pgov_tunables(attr_set);		\
	pgov_sync_profile_if_needed(t);					\
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(t->_field));	\
}									\
static ssize_t _name##_store(struct gov_attr_set *attr_set,		\
			     const char *buf, size_t count)		\
{									\
	struct pgov_tunables *t = to_pgov_tunables(attr_set);		\
	unsigned int v;							\
	if (kstrtouint(buf, 0, &v) || v < _min || v > _max)		\
		return -EINVAL;						\
	WRITE_ONCE(t->_field, v);					\
	WRITE_ONCE(t->user_override, true);				\
	return count;							\
}									\
static struct governor_attr pgov_attr_##_name =				\
	__ATTR(_name, 0644, _name##_show, _name##_store)

#define PGOV_INT_ATTR(_name, _field, _min, _max)			\
static ssize_t _name##_show(struct gov_attr_set *attr_set, char *buf)	\
{									\
	struct pgov_tunables *t = to_pgov_tunables(attr_set);		\
	pgov_sync_profile_if_needed(t);					\
	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(t->_field));	\
}									\
static ssize_t _name##_store(struct gov_attr_set *attr_set,		\
			     const char *buf, size_t count)		\
{									\
	struct pgov_tunables *t = to_pgov_tunables(attr_set);		\
	int v;								\
	if (kstrtoint(buf, 0, &v) || v < _min || v > _max)		\
		return -EINVAL;						\
	WRITE_ONCE(t->_field, v);					\
	WRITE_ONCE(t->user_override, true);				\
	return count;							\
}									\
static struct governor_attr pgov_attr_##_name =				\
	__ATTR(_name, 0644, _name##_show, _name##_store)

PGOV_UINT_ATTR(up_rate_limit_us, up_rate_limit_us, 0, 50000);
PGOV_UINT_ATTR(down_rate_limit_us, down_rate_limit_us, 0, 200000);
PGOV_INT_ATTR(big_margin, big_margin, -50, 80);
PGOV_INT_ATTR(little_margin, little_margin, -50, 80);
PGOV_UINT_ATTR(slope_gain, slope_gain, 0, 256);
PGOV_UINT_ATTR(big_knee_pct, big_knee_pct, 40, 95);
PGOV_UINT_ATTR(fg_floor_util, fg_floor_util, 0, 1024);

static struct attribute *pgov_attrs[] = {
	&pgov_attr_up_rate_limit_us.attr,
	&pgov_attr_down_rate_limit_us.attr,
	&pgov_attr_big_margin.attr,
	&pgov_attr_little_margin.attr,
	&pgov_attr_slope_gain.attr,
	&pgov_attr_big_knee_pct.attr,
	&pgov_attr_fg_floor_util.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pgov);

static void pgov_tunables_free(struct kobject *kobj)
{
	struct gov_attr_set *attr_set =
		container_of(kobj, struct gov_attr_set, kobj);

	kfree(to_pgov_tunables(attr_set));
}

static struct kobj_type pgov_tunables_ktype = {
	.default_groups	= pgov_groups,
	.sysfs_ops	= &governor_sysfs_ops,
	.release	= pgov_tunables_free,
};

/* ---------------- cpufreq governor lifecycle ---------------- */

static struct cpufreq_governor pulsegov_gov;

static int pgov_kthread_create(struct pgov_policy *pg_policy)
{
	struct cpufreq_policy *policy = pg_policy->policy;
	struct task_struct *thread;
	struct sched_attr attr = {
		.size		= sizeof(struct sched_attr),
		.sched_policy	= SCHED_DEADLINE,
		.sched_flags	= SCHED_FLAG_SUGOV,
		.sched_runtime	= 1000000,
		.sched_deadline	= 10000000,
		.sched_period	= 10000000,
	};
	int ret;

	if (policy->fast_switch_enabled)
		return 0;

	kthread_init_work(&pg_policy->work, pgov_work);
	kthread_init_worker(&pg_policy->worker);
	thread = kthread_create(kthread_worker_fn, &pg_policy->worker,
				"pgov:%d",
				cpumask_first(policy->related_cpus));
	if (IS_ERR(thread))
		return PTR_ERR(thread);

	ret = sched_setattr_nocheck(thread, &attr);
	if (ret) {
		kthread_stop(thread);
		return ret;
	}

	pg_policy->thread = thread;
	if (!policy->dvfs_possible_from_any_cpu)
		kthread_bind_mask(thread, policy->related_cpus);
	init_irq_work(&pg_policy->irq_work, pgov_irq_work);
	mutex_init(&pg_policy->work_lock);
	wake_up_process(thread);
	return 0;
}

static void pgov_kthread_stop(struct pgov_policy *pg_policy)
{
	if (pg_policy->policy->fast_switch_enabled)
		return;

	kthread_flush_worker(&pg_policy->worker);
	kthread_stop(pg_policy->thread);
	mutex_destroy(&pg_policy->work_lock);
}

static int pgov_init(struct cpufreq_policy *policy)
{
	struct pgov_policy *pg_policy;
	struct pgov_tunables *tunables;
	int ret;

	if (policy->governor_data)
		return -EBUSY;

	cpufreq_enable_fast_switch(policy);

	pg_policy = kzalloc(sizeof(*pg_policy), GFP_KERNEL);
	if (!pg_policy) {
		ret = -ENOMEM;
		goto err_fast;
	}
	pg_policy->policy = policy;
	raw_spin_lock_init(&pg_policy->update_lock);

	ret = pgov_kthread_create(pg_policy);
	if (ret)
		goto err_policy;

	mutex_lock(&pgov_global_lock);

	if (pgov_global_tunables) {
		if (WARN_ON(have_governor_per_policy())) {
			ret = -EINVAL;
			goto err_kthread;
		}
		policy->governor_data = pg_policy;
		pg_policy->tunables = pgov_global_tunables;
		gov_attr_set_get(&pgov_global_tunables->attr_set,
				 &pg_policy->tunables_hook);
		goto out;
	}

	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (!tunables) {
		ret = -ENOMEM;
		goto err_kthread;
	}
	gov_attr_set_init(&tunables->attr_set, &pg_policy->tunables_hook);
	if (!have_governor_per_policy())
		pgov_global_tunables = tunables;

	pgov_load_profile_params(tunables, pulsecore_profile_gen());

	policy->governor_data = pg_policy;
	pg_policy->tunables = tunables;

	ret = kobject_init_and_add(&tunables->attr_set.kobj,
				   &pgov_tunables_ktype,
				   get_governor_parent_kobj(policy),
				   "%s", pulsegov_gov.name);
	if (ret) {
		kobject_put(&tunables->attr_set.kobj);
		policy->governor_data = NULL;
		if (!have_governor_per_policy())
			pgov_global_tunables = NULL;
		goto err_kthread;
	}

out:
	mutex_unlock(&pgov_global_lock);
	return 0;

err_kthread:
	pgov_kthread_stop(pg_policy);
	mutex_unlock(&pgov_global_lock);
err_policy:
	kfree(pg_policy);
err_fast:
	cpufreq_disable_fast_switch(policy);
	return ret;
}

static void pgov_exit(struct cpufreq_policy *policy)
{
	struct pgov_policy *pg_policy = policy->governor_data;
	struct pgov_tunables *tunables = pg_policy->tunables;
	unsigned int count;

	mutex_lock(&pgov_global_lock);
	count = gov_attr_set_put(&tunables->attr_set, &pg_policy->tunables_hook);
	policy->governor_data = NULL;
	if (!count && !have_governor_per_policy())
		pgov_global_tunables = NULL;
	mutex_unlock(&pgov_global_lock);

	pgov_kthread_stop(pg_policy);
	kfree(pg_policy);
	cpufreq_disable_fast_switch(policy);
}

static int pgov_start(struct cpufreq_policy *policy)
{
	struct pgov_policy *pg_policy = policy->governor_data;
	unsigned int cpu;
	unsigned long cap = arch_scale_cpu_capacity(cpumask_first(policy->cpus));

	pg_policy->is_big_cluster = (cap >= SCHED_CAPACITY_SCALE);
	pg_policy->last_freq_update_time = 0;
	pg_policy->next_freq = 0;
	pg_policy->cached_raw_freq = 0;
	pg_policy->work_in_progress = false;
	pg_policy->limits_changed = false;
	pg_policy->need_freq_update = false;

	for_each_cpu(cpu, policy->cpus) {
		struct pgov_cpu *pg_cpu = &per_cpu(pgov_cpu, cpu);

		memset(pg_cpu, 0, sizeof(*pg_cpu));
		pg_cpu->cpu = cpu;
		pg_cpu->pg_policy = pg_policy;
	}

	for_each_cpu(cpu, policy->cpus) {
		struct pgov_cpu *pg_cpu = &per_cpu(pgov_cpu, cpu);

		cpufreq_add_update_util_hook(cpu, &pg_cpu->update_util,
					     policy_is_shared(policy) ?
					     pgov_update_shared :
					     pgov_update_single);
	}

	mutex_lock(&pgov_global_lock);
	for (cpu = 0; cpu < PGOV_MAX_POLICIES; cpu++) {
		if (!rcu_access_pointer(pgov_active_list[cpu])) {
			rcu_assign_pointer(pgov_active_list[cpu], pg_policy);
			break;
		}
	}
	mutex_unlock(&pgov_global_lock);

	atomic_inc(&pgov_active_policies);
	return 0;
}

static void pgov_stop(struct cpufreq_policy *policy)
{
	struct pgov_policy *pg_policy = policy->governor_data;
	unsigned int cpu;

	atomic_dec(&pgov_active_policies);

	mutex_lock(&pgov_global_lock);
	for (cpu = 0; cpu < PGOV_MAX_POLICIES; cpu++) {
		if (rcu_access_pointer(pgov_active_list[cpu]) == pg_policy) {
			RCU_INIT_POINTER(pgov_active_list[cpu], NULL);
			break;
		}
	}
	mutex_unlock(&pgov_global_lock);

	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);

	synchronize_rcu();

	if (!policy->fast_switch_enabled) {
		irq_work_sync(&pg_policy->irq_work);
		kthread_cancel_work_sync(&pg_policy->work);
	}
}

static void pgov_limits(struct cpufreq_policy *policy)
{
	struct pgov_policy *pg_policy = policy->governor_data;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&pg_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&pg_policy->work_lock);
	}

	smp_wmb();
	WRITE_ONCE(pg_policy->limits_changed, true);
}

static struct cpufreq_governor pulsegov_gov = {
	.name			= "pulsegov",
	.owner			= THIS_MODULE,
	.dynamic_switching	= true,
	.init			= pgov_init,
	.exit			= pgov_exit,
	.start			= pgov_start,
	.stop			= pgov_stop,
	.limits			= pgov_limits,
};

static int __init pgov_register(void)
{
	return cpufreq_register_governor(&pulsegov_gov);
}
core_initcall(pgov_register);
