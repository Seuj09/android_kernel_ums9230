/* SPDX-License-Identifier: GPL-2.0 */
/*
 * PulseCore - public kernel hook API (v1.3.0 — "AudioShield / GPU-Sync")
 *
 * Seven coordinated, KMI-safe Android QoL subsystems + PulseGov CPU &
 * PulseGPU devfreq governors, with zero-overhead compile-time stubs:
 *   ThermFlow (+DualTherm SoC+Battery fusion & ThermalPredict),
 *   MemPulse (+CompactGuard, SwapFlow, SlabShield, UID-clean fg_chain),
 *   MemSched (+TruePSI, LAVD-Lite BORE latency-criticality, EEVDF latency,
 *             AudioShield preemption immunity, CASS containment, non-starving CacheAnchor),
 *   FramePulse (+USAP LaunchPulse, FrameIdle VSync guard, RenderSprint VIP,
 *               AudioShield zero-XRUN media/audio classifier, CASS tier separation, PulseKick),
 *   IOFlow (+TruePSI IO congestion, WriteFlow, iowait gate),
 *   BinderPulse (+1-hop bounded VIP), PulseGuard, PulseGov (+FEAS-Lite GPU-Sync),
 *   and PulseGPU (+FrameSmooth asymmetric EMA & GPU-bound detector).
 */
#ifndef _LINUX_PULSECORE_H
#define _LINUX_PULSECORE_H

#include <linux/types.h>
#include <linux/errno.h>

#define PULSECORE_VERSION	"1.3.1"

struct task_struct;
struct power_supply;
union power_supply_propval;

enum pulsecore_profile {
	PC_PROFILE_BALANCED = 0,
	PC_PROFILE_BATTERY,
	PC_PROFILE_SMOOTH,
	PC_PROFILE_BYPASS,
	PC_PROFILE_GAMING,
	PC_PROFILE_ULTRA,
	PC_PROFILE_MAX,
};

struct pulsecore_gov_params {
	unsigned int up_rate_limit_us;
	unsigned int down_rate_limit_us;
	int big_margin;
	int little_margin;
	unsigned int slope_gain;	/* 0..256 PELT acceleration lead */
	unsigned int big_knee_pct;	/* 40..95% big-core snap knee */
	unsigned int fg_floor_util;	/* 0..1024 sustained top-app floor */
};

struct pulsecore_gpu_params {
	unsigned int upthreshold;	/* 40..95% busy -> step up */
	unsigned int downdiff;		/* 5..30% hysteresis band */
	unsigned int slope_gain;	/* 0..256 GPU load derivative lead */
	unsigned int hold_ms;		/* 0..200 ms frame-drop anti-yo-yo hold */
	unsigned int floor_pct;		/* 0..90% interactive GPU floor */
};

enum pulsecore_subsys {
	PC_SUBSYS_THERMFLOW = 0,
	PC_SUBSYS_MEMPULSE,
	PC_SUBSYS_MEMSCHED,
	PC_SUBSYS_FRAMEPULSE,
	PC_SUBSYS_IOFLOW,
	PC_SUBSYS_BINDERPULSE,
	PC_SUBSYS_PULSEGUARD,
	PC_SUBSYS_MAX,
};

#ifdef CONFIG_PULSECORE
bool pulsecore_enabled(void);
enum pulsecore_profile pulsecore_profile(void);
const char *pulsecore_profile_name(enum pulsecore_profile p);

/* Unified CASS placement helpers (combine LaunchPulse, BinderPulse, MemSched). */
unsigned int pulsecore_cass_uclamp_min(struct task_struct *p);
bool pulsecore_cass_prefer_little(struct task_struct *p);
void pulsecore_get_gov_params(struct pulsecore_gov_params *out);
void pulsecore_get_gpu_params(struct pulsecore_gpu_params *out);
unsigned int pulsecore_profile_gen(void);

static inline int pulsecore_decidegc_to_mc(int decidegc)
{
	return decidegc * 100;
}
#else
static inline bool pulsecore_enabled(void) { return false; }
static inline enum pulsecore_profile pulsecore_profile(void)
{
	return PC_PROFILE_BALANCED;
}
static inline const char *pulsecore_profile_name(enum pulsecore_profile p)
{
	return "balanced";
}
static inline unsigned int pulsecore_cass_uclamp_min(struct task_struct *p)
{
	return 0;
}
static inline bool pulsecore_cass_prefer_little(struct task_struct *p)
{
	return false;
}
static inline void pulsecore_get_gov_params(struct pulsecore_gov_params *out)
{
	if (!out)
		return;
	out->up_rate_limit_us = 1000;
	out->down_rate_limit_us = 8000;
	out->big_margin = 22;
	out->little_margin = 15;
	out->slope_gain = 96;
	out->big_knee_pct = 75;
	out->fg_floor_util = 0;
}
static inline void pulsecore_get_gpu_params(struct pulsecore_gpu_params *out)
{
	if (!out)
		return;
	out->upthreshold = 80;
	out->downdiff = 12;
	out->slope_gain = 88;
	out->hold_ms = 35;
	out->floor_pct = 30;
}
static inline unsigned int pulsecore_profile_gen(void) { return 0; }
static inline int pulsecore_decidegc_to_mc(int decidegc)
{
	return decidegc * 100;
}
#endif /* CONFIG_PULSECORE */

/* ---- PulseGov & PulseGPU (custom CPU & GPU governors) ---- */
#ifdef CONFIG_CPU_FREQ_GOV_PULSEGOV
int pulsecore_pulsegov_telemetry(char *buf, size_t size);
void pulsecore_pulsegov_kick(unsigned int util_floor);
#else
static inline int pulsecore_pulsegov_telemetry(char *buf, size_t size)
{
	return 0;
}
static inline void pulsecore_pulsegov_kick(unsigned int util_floor) { }
#endif

#ifdef CONFIG_DEVFREQ_GOV_PULSEGPU
int pulsecore_pulsegpu_telemetry(char *buf, size_t size);
bool pulsecore_pulsegpu_is_gpu_bound(void);
#else
static inline int pulsecore_pulsegpu_telemetry(char *buf, size_t size)
{
	return 0;
}
static inline bool pulsecore_pulsegpu_is_gpu_bound(void) { return false; }
#endif

/* ---- ThermFlow (power_supply hook + DualTherm battery/SoC headroom) ---- */
#ifdef CONFIG_PULSECORE_THERMFLOW
int pulsecore_thermflow_filter_prop(struct power_supply *psy,
				    int psp,
				    const union power_supply_propval *val,
				    union power_supply_propval *out_val);
unsigned int pulsecore_thermflow_headroom(void);
#else
static inline int
pulsecore_thermflow_filter_prop(struct power_supply *psy,
				int psp,
				const union power_supply_propval *val,
				union power_supply_propval *out_val)
{
	return 0;
}
static inline unsigned int pulsecore_thermflow_headroom(void) { return 1024; }
#endif

/* ---- MemPulse (MGLRU / vmscan / OOM / CompactGuard / SwapFlow / SlabShield) ---- */
#ifdef CONFIG_PULSECORE_MEMPULSE
int pulsecore_mempulse_effective_swappiness(int base);
unsigned int pulsecore_mempulse_mglru_ttl_ms(unsigned int fallback_ms);
bool pulsecore_mempulse_task_is_protected(struct task_struct *task);
void pulsecore_mempulse_note_fg_task(struct task_struct *task);
bool pulsecore_mempulse_allow_proactive_compact(void);
unsigned int pulsecore_mempulse_swap_cluster(struct task_struct *task,
					     unsigned int base_cluster);
unsigned long long pulsecore_mempulse_scale_slab_scan(unsigned long long delta,
						      int priority);
#else
static inline int pulsecore_mempulse_effective_swappiness(int base)
{
	return base;
}
static inline unsigned int
pulsecore_mempulse_mglru_ttl_ms(unsigned int fallback_ms)
{
	return fallback_ms;
}
static inline bool pulsecore_mempulse_task_is_protected(struct task_struct *t)
{
	return false;
}
static inline void pulsecore_mempulse_note_fg_task(struct task_struct *t) { }
static inline bool pulsecore_mempulse_allow_proactive_compact(void)
{
	return true;
}
static inline unsigned int
pulsecore_mempulse_swap_cluster(struct task_struct *task,
				unsigned int base_cluster)
{
	return base_cluster;
}
static inline unsigned long long
pulsecore_mempulse_scale_slab_scan(unsigned long long delta, int priority)
{
	return delta;
}
#endif

/* ---- MemSched (CFS / LAVD-Lite / EEVDF-latency / TruePSI / CASS hooks) ---- */
#ifdef CONFIG_PULSECORE_MEMSCHED
u64 pulsecore_memsched_scale_vruntime(struct task_struct *t, u64 vdelta,
				      u64 burst_ns);
bool pulsecore_memsched_allow_preempt(struct task_struct *wakee,
				      struct task_struct *curr);
s64 pulsecore_memsched_scale_wakeup_gran(struct task_struct *curr,
					 struct task_struct *wakee, s64 gran);
unsigned long pulsecore_memsched_scale_sleep_thresh(struct task_struct *p,
						    unsigned long thresh,
						    unsigned long max_thresh);
void pulsecore_memsched_on_memstall(void);
void pulsecore_memsched_on_memstall_tick(void);
int pulsecore_memsched_pressure(void);
int pulsecore_memsched_io_pressure(void);
bool pulsecore_memsched_task_prefer_little(struct task_struct *p);
bool pulsecore_memsched_anchor_big(struct task_struct *p, bool dst_idle,
				   u64 delta_ns);
#else
static inline u64 pulsecore_memsched_scale_vruntime(struct task_struct *t,
						    u64 vdelta, u64 burst_ns)
{
	return vdelta;
}
static inline bool pulsecore_memsched_allow_preempt(struct task_struct *wakee,
						    struct task_struct *curr)
{
	return true;
}
static inline s64 pulsecore_memsched_scale_wakeup_gran(struct task_struct *curr,
						       struct task_struct *wakee,
						       s64 gran)
{
	return gran;
}
static inline unsigned long
pulsecore_memsched_scale_sleep_thresh(struct task_struct *p,
				      unsigned long thresh,
				      unsigned long max_thresh)
{
	return thresh;
}
static inline void pulsecore_memsched_on_memstall(void) { }
static inline void pulsecore_memsched_on_memstall_tick(void) { }
static inline int pulsecore_memsched_pressure(void) { return 0; }
static inline int pulsecore_memsched_io_pressure(void) { return 0; }
static inline bool pulsecore_memsched_task_prefer_little(struct task_struct *p)
{
	return false;
}
static inline bool pulsecore_memsched_anchor_big(struct task_struct *p,
						 bool dst_idle, u64 delta_ns)
{
	return false;
}
#endif

/* ---- FramePulse + USAP LaunchPulse + RenderSprint + FrameIdle + FrameRateSense ---- */
#ifdef CONFIG_PULSECORE_FRAMEPULSE
void pulsecore_framepulse_input_event(unsigned int type, unsigned int code,
				      int value);
void pulsecore_framepulse_on_fork(struct task_struct *parent,
				  struct task_struct *child);
void pulsecore_framepulse_on_fg_promote(struct task_struct *task,
					short prev_adj);
void pulsecore_framepulse_note_vip_cpu(int cpu);
void pulsecore_framepulse_on_vblank(u64 ts_ns);
unsigned int pulsecore_framepulse_display_hz(void);
bool pulsecore_framepulse_vblank_active(void);
bool pulsecore_framepulse_boost_active(void);
bool pulsecore_framepulse_launch_active(void);
bool pulsecore_is_render_thread(struct task_struct *p);
bool pulsecore_is_audio_thread(struct task_struct *p);
unsigned int pulsecore_framepulse_util_floor(void);
unsigned int pulsecore_framepulse_devfreq_floor_pct(void);
unsigned int pulsecore_framepulse_idle_latency_cap_us(void);
unsigned int pulsecore_framepulse_cass_uclamp_min(struct task_struct *p);
#else
static inline void pulsecore_framepulse_input_event(unsigned int type,
						    unsigned int code,
						    int value) { }
static inline void pulsecore_framepulse_on_fork(struct task_struct *parent,
						struct task_struct *child) { }
static inline void pulsecore_framepulse_on_fg_promote(struct task_struct *task,
						      short prev_adj) { }
static inline void pulsecore_framepulse_note_vip_cpu(int cpu) { }
static inline void pulsecore_framepulse_on_vblank(u64 ts_ns) { }
static inline unsigned int pulsecore_framepulse_display_hz(void) { return 0; }
static inline bool pulsecore_framepulse_vblank_active(void) { return false; }
static inline bool pulsecore_framepulse_boost_active(void) { return false; }
static inline bool pulsecore_framepulse_launch_active(void) { return false; }
static inline bool pulsecore_is_render_thread(struct task_struct *p)
{
	return false;
}
static inline bool pulsecore_is_audio_thread(struct task_struct *p)
{
	return false;
}
static inline unsigned int pulsecore_framepulse_util_floor(void) { return 0; }
static inline unsigned int pulsecore_framepulse_devfreq_floor_pct(void)
{
	return 0;
}
static inline unsigned int pulsecore_framepulse_idle_latency_cap_us(void)
{
	return 0;
}
static inline unsigned int
pulsecore_framepulse_cass_uclamp_min(struct task_struct *p)
{
	return 0;
}
#endif

/* ---- IOFlow (FG readahead + schedutil iowait gate + WriteFlow dirty pacing) ---- */
#ifdef CONFIG_PULSECORE_IOFLOW
unsigned long pulsecore_ioflow_adjust_ra(struct task_struct *task,
					 unsigned long max_pages,
					 unsigned long io_pages);
unsigned long pulsecore_ioflow_cap_iowait_boost(struct task_struct *curr,
						unsigned long boost,
						unsigned long max);
void pulsecore_ioflow_adjust_dirty_limits(struct task_struct *task,
					  unsigned long *bg_thresh,
					  unsigned long *thresh);
#else
static inline unsigned long pulsecore_ioflow_adjust_ra(struct task_struct *task,
						       unsigned long max_pages,
						       unsigned long io_pages)
{
	return max_pages;
}
static inline unsigned long
pulsecore_ioflow_cap_iowait_boost(struct task_struct *curr,
				  unsigned long boost, unsigned long max)
{
	return boost;
}
static inline void
pulsecore_ioflow_adjust_dirty_limits(struct task_struct *task,
				     unsigned long *bg_thresh,
				     unsigned long *thresh) { }
#endif

/* ---- BinderPulse (zero-alloc sync Binder IPC critical-path + VIP transitivity) ---- */
#ifdef CONFIG_PULSECORE_BINDERPULSE
void pulsecore_binderpulse_on_sync(struct task_struct *caller,
				   struct task_struct *target);
bool pulsecore_binderpulse_is_boosted(struct task_struct *task);
bool pulsecore_binderpulse_is_vip(struct task_struct *task);
unsigned int pulsecore_binderpulse_util_floor(struct task_struct *task);
unsigned int pulsecore_binderpulse_cass_uclamp_min(struct task_struct *task);
#else
static inline void pulsecore_binderpulse_on_sync(struct task_struct *caller,
						 struct task_struct *target) { }
static inline bool pulsecore_binderpulse_is_boosted(struct task_struct *task)
{
	return false;
}
static inline bool pulsecore_binderpulse_is_vip(struct task_struct *task)
{
	return false;
}
static inline unsigned int
pulsecore_binderpulse_util_floor(struct task_struct *task)
{
	return 0;
}
static inline unsigned int
pulsecore_binderpulse_cass_uclamp_min(struct task_struct *task)
{
	return 0;
}
#endif

/* ---- PulseGuard (self-healing stability supervisor + panic blackbox) ---- */
#ifdef CONFIG_PULSECORE_PULSEGUARD
/* Returns 1024 (normal), 512 (guarded), or 0 (degraded -> shed boosts). */
unsigned int pulsecore_guard_boost_scale(void);
bool pulsecore_guard_is_degraded(void);
void pulsecore_guard_note_oom(void);
#else
static inline unsigned int pulsecore_guard_boost_scale(void) { return 1024; }
static inline bool pulsecore_guard_is_degraded(void) { return false; }
static inline void pulsecore_guard_note_oom(void) { }
#endif

#endif /* _LINUX_PULSECORE_H */
