// SPDX-License-Identifier: GPL-2.0
/*
 * PulseGPU (PulseCore v0.9.0) — Closed-loop GPU/devfreq governor with
 * predictive FrameLead load velocity, FrameLock anti-yo-yo hold, interactive
 * FramePulse/LaunchPulse/BinderPulse floor coupling, and ThermFlow x PulseGuard
 * thermal/stability self-scaling.
 *
 * 100% GKI 5.4 KMI-safe: zero changes to struct devfreq (tracks per-device
 * state in a small internal slot table). Strictly opt-in per devfreq node —
 * never overrides Unisoc hardware DVFS governors (sprd_vote, dpu/vsp/gsp).
 */
#define pr_fmt(fmt) "pulsegpu: " fmt

#include <linux/errno.h>
#include <linux/module.h>
#include <linux/devfreq.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/atomic.h>
#include <linux/percpu.h>
#include <linux/pulsecore.h>
#include "governor.h"

#define PGPU_MAX_DEVS	8U

struct pgpu_slot {
	struct devfreq	*df;
	unsigned int	prev_busy_pct;
	unsigned long	hold_until_jiffies;
	unsigned long	held_freq;
};

static struct pgpu_slot pgpu_slots[PGPU_MAX_DEVS];
static atomic_t pgpu_active_devs = ATOMIC_INIT(0);
static DEFINE_PER_CPU(unsigned long, pgpu_stat_polls);
static DEFINE_PER_CPU(unsigned long, pgpu_stat_boosts);
static DEFINE_PER_CPU(unsigned long, pgpu_stat_leads);

/* Optional live sysfs overrides (/sys/module/governor_pulsegpu/parameters/); 0 = follow profile. */
static unsigned int upthreshold_override;
static unsigned int downdiff_override;
static unsigned int slope_gain_override;
static unsigned int hold_ms_override;
static unsigned int floor_pct_override;

module_param(upthreshold_override, uint, 0644);
module_param(downdiff_override, uint, 0644);
module_param(slope_gain_override, uint, 0644);
module_param(hold_ms_override, uint, 0644);
module_param(floor_pct_override, uint, 0644);

static struct pgpu_slot *pgpu_find_or_alloc_slot(struct devfreq *df)
{
	unsigned int i;
	struct pgpu_slot *empty = NULL;

	for (i = 0; i < PGPU_MAX_DEVS; i++) {
		if (READ_ONCE(pgpu_slots[i].df) == df)
			return &pgpu_slots[i];
		if (!empty && !READ_ONCE(pgpu_slots[i].df))
			empty = &pgpu_slots[i];
	}
	if (empty) {
		empty->prev_busy_pct = 0;
		empty->hold_until_jiffies = jiffies;
		empty->held_freq = 0;
		WRITE_ONCE(empty->df, df);
	}
	return empty;
}

static void pgpu_release_slot(struct devfreq *df)
{
	unsigned int i;

	for (i = 0; i < PGPU_MAX_DEVS; i++) {
		if (READ_ONCE(pgpu_slots[i].df) == df) {
			WRITE_ONCE(pgpu_slots[i].df, NULL);
			pgpu_slots[i].prev_busy_pct = 0;
			pgpu_slots[i].held_freq = 0;
			return;
		}
	}
}

static unsigned long pgpu_interactive_floor(struct devfreq *df,
					    unsigned int floor_pct,
					    unsigned int budget)
{
	unsigned long min_f, max_f, span;
	unsigned int eff_pct;

	if (!floor_pct || !budget)
		return 0;

	eff_pct = (floor_pct * budget) >> 10;
	if (!eff_pct)
		return 0;
	if (eff_pct > 95)
		eff_pct = 95;

	min_f = df->min_freq;
	max_f = df->max_freq;
	if (!max_f || max_f <= min_f || max_f >= (ULONG_MAX / 100UL))
		return 0;

	span = max_f - min_f;
	return min_f + (span * eff_pct) / 100UL;
}

static int devfreq_pulsegpu_func(struct devfreq *df, unsigned long *freq)
{
	struct devfreq_dev_status *stat;
	struct pulsecore_gpu_params cfg;
	struct pgpu_slot *slot;
	unsigned int busy_pct, eff_busy, up_th, down_diff, budget;
	unsigned long target, floor_f = 0;
	bool interactive;
	int err;

	err = devfreq_update_stats(df);
	if (err)
		return err;

	raw_cpu_inc(pgpu_stat_polls);
	stat = &df->last_status;
	slot = pgpu_find_or_alloc_slot(df);

	pulsecore_get_gpu_params(&cfg);
	if (READ_ONCE(upthreshold_override))
		cfg.upthreshold = READ_ONCE(upthreshold_override);
	if (READ_ONCE(downdiff_override))
		cfg.downdiff = READ_ONCE(downdiff_override);
	if (READ_ONCE(slope_gain_override))
		cfg.slope_gain = min(READ_ONCE(slope_gain_override), 256U);
	if (READ_ONCE(hold_ms_override))
		cfg.hold_ms = min(READ_ONCE(hold_ms_override), 300U);
	if (READ_ONCE(floor_pct_override))
		cfg.floor_pct = min(READ_ONCE(floor_pct_override), 95U);

	budget = min(pulsecore_thermflow_headroom(),
		     pulsecore_guard_boost_scale());

	up_th = clamp(cfg.upthreshold, 40U, 95U);
	down_diff = clamp(cfg.downdiff, 5U, 30U);
	if (down_diff >= up_th)
		down_diff = up_th / 4;

	/* Relax GPU aggression smoothly when thermally or stability constrained. */
	if (budget < 1024U) {
		unsigned int relax = ((92U - min(up_th, 92U)) *
				      (1024U - budget)) >> 10;

		up_th = min(up_th + relax, 95U);
	}

	/*
	 * When Mali resets counters between polls (total_time == 0), hold the
	 * current frequency (or min_freq if uninitialized) instead of slamming
	 * DEVFREQ_MAX_FREQ, which otherwise causes 40 Hz 384<->650 MHz voltage
	 * ping-pong when polling_interval approaches Mali's dvfs_period.
	 */
	if (stat->total_time == 0) {
		*freq = stat->current_frequency ? stat->current_frequency :
						  df->min_freq;
		return 0;
	}
	if (stat->current_frequency == 0) {
		*freq = df->min_freq ? df->min_freq : DEVFREQ_MAX_FREQ;
		return 0;
	}

	if (stat->busy_time >= (1UL << 24) || stat->total_time >= (1UL << 24)) {
		stat->busy_time >>= 7;
		stat->total_time >>= 7;
	}
	if (stat->total_time == 0) {
		*freq = stat->current_frequency;
		return 0;
	}

	busy_pct = (unsigned int)min_t(unsigned long,
				       (stat->busy_time * 100UL) / stat->total_time,
				       100UL);
	eff_busy = busy_pct;

	/* 1. FrameLead: predictive GPU load derivative boost on rising frames. */
	if (slot && cfg.slope_gain && budget > 0 &&
	    busy_pct > slot->prev_busy_pct) {
		unsigned int delta = busy_pct - slot->prev_busy_pct;
		unsigned int lead = (delta * cfg.slope_gain) >> 8;

		lead = (lead * budget) >> 10;
		if (lead > 30U)
			lead = 30U;
		if (lead) {
			eff_busy = min(busy_pct + lead, 100U);
			raw_cpu_inc(pgpu_stat_leads);
		}
	}
	if (slot)
		slot->prev_busy_pct = busy_pct;

	/* 2. Target frequency calculation with asymmetric hysteresis. */
	if (eff_busy >= up_th) {
		target = DEVFREQ_MAX_FREQ;
	} else if (eff_busy >= up_th - down_diff) {
		target = stat->current_frequency;
	} else {
		unsigned long long a = (unsigned long long)eff_busy *
				       (unsigned long long)stat->current_frequency;
		unsigned int denom = max(up_th - (down_diff / 2U), 20U);

		target = (unsigned long)div_u64(a, denom);
	}

	/* 3. Interactive FramePulse / LaunchPulse / Sustained Gaming floor. */
	interactive = pulsecore_framepulse_boost_active() ||
		      pulsecore_framepulse_launch_active() ||
		      ((pulsecore_profile() == PC_PROFILE_GAMING ||
			pulsecore_profile() == PC_PROFILE_ULTRA) &&
		       busy_pct >= 15U);
	if (interactive) {
		floor_f = pgpu_interactive_floor(df, cfg.floor_pct, budget);
		if (floor_f && target < floor_f) {
			target = floor_f;
			raw_cpu_inc(pgpu_stat_boosts);
		}
	}

	/* 4. FrameLock: anti-yo-yo hold prevents mid-frame GPU clock drops. */
	if (slot && cfg.hold_ms && budget >= 512U) {
		unsigned long now = jiffies;
		unsigned long hold_j = msecs_to_jiffies(cfg.hold_ms);

		if (target >= stat->current_frequency && target > df->min_freq) {
			slot->held_freq = (target == DEVFREQ_MAX_FREQ &&
					   df->max_freq) ? df->max_freq : target;
			slot->hold_until_jiffies = now + hold_j;
		} else if (slot->held_freq &&
			   time_before(now, slot->hold_until_jiffies)) {
			if (target < slot->held_freq)
				target = slot->held_freq;
		}
	}

	*freq = target;
	return 0;
}

static int devfreq_pulsegpu_handler(struct devfreq *devfreq,
				    unsigned int event, void *data)
{
	switch (event) {
	case DEVFREQ_GOV_START:
		pgpu_find_or_alloc_slot(devfreq);
		atomic_inc(&pgpu_active_devs);
		devfreq_monitor_start(devfreq);
		break;
	case DEVFREQ_GOV_STOP:
		devfreq_monitor_stop(devfreq);
		pgpu_release_slot(devfreq);
		atomic_dec(&pgpu_active_devs);
		break;
	case DEVFREQ_GOV_INTERVAL:
		devfreq_interval_update(devfreq, (unsigned int *)data);
		break;
	case DEVFREQ_GOV_SUSPEND:
		devfreq_monitor_suspend(devfreq);
		break;
	case DEVFREQ_GOV_RESUME:
		devfreq_monitor_resume(devfreq);
		break;
	default:
		break;
	}
	return 0;
}

int pulsecore_pulsegpu_telemetry(char *buf, size_t size)
{
	unsigned long polls = 0, boosts = 0, leads = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		polls += per_cpu(pgpu_stat_polls, cpu);
		boosts += per_cpu(pgpu_stat_boosts, cpu);
		leads += per_cpu(pgpu_stat_leads, cpu);
	}

	return scnprintf(buf, size,
			 "pgpu_devs=%d\npgpu_polls=%lu\npgpu_boosts=%lu\npgpu_leads=%lu\n",
			 atomic_read(&pgpu_active_devs),
			 polls, boosts, leads);
}
EXPORT_SYMBOL_GPL(pulsecore_pulsegpu_telemetry);

static struct devfreq_governor devfreq_pulsegpu = {
	.name		= "pulsegpu",
	.get_target_freq = devfreq_pulsegpu_func,
	.event_handler	= devfreq_pulsegpu_handler,
};

static int __init devfreq_pulsegpu_init(void)
{
	return devfreq_add_governor(&devfreq_pulsegpu);
}
subsys_initcall(devfreq_pulsegpu_init);

static void __exit devfreq_pulsegpu_exit(void)
{
	int ret = devfreq_remove_governor(&devfreq_pulsegpu);

	if (ret)
		pr_err("failed to remove pulsegpu governor: %d\n", ret);
}
module_exit(devfreq_pulsegpu_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PulseGPU closed-loop devfreq GPU governor");
