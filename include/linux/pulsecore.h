/* SPDX-License-Identifier: GPL-2.0 */
/*
 * PulseCore - public kernel hook API (v0.4.0)
 *
 * Zero-overhead no-op stubs are provided whenever PulseCore or an individual
 * subsystem is disabled, keeping core kernel hook sites clean and KMI-safe.
 */
#ifndef _LINUX_PULSECORE_H
#define _LINUX_PULSECORE_H

#include <linux/types.h>
#include <linux/errno.h>

#define PULSECORE_VERSION	"0.4.1"

struct task_struct;
struct power_supply;
union power_supply_propval;

/*
 * Operational profiles. Sysfs accepts these names (echo > profile);
 * drivers/pulsecore/pulsecore_core.c propagates changes to all subsystems.
 */
enum pulsecore_profile {
	PC_PROFILE_BALANCED = 0,
	PC_PROFILE_BATTERY,
	PC_PROFILE_SMOOTH,
	PC_PROFILE_BYPASS,
	PC_PROFILE_MAX,
};

/* Subsystem identifiers used by the registry and sysfs layout. */
enum pulsecore_subsys {
	PC_SUBSYS_THERMFLOW = 0,
	PC_SUBSYS_MEMPULSE,
	PC_SUBSYS_MEMSCHED,
	PC_SUBSYS_FRAMEPULSE,
	PC_SUBSYS_MAX,
};

#ifdef CONFIG_PULSECORE
bool pulsecore_enabled(void);
enum pulsecore_profile pulsecore_profile(void);
const char *pulsecore_profile_name(enum pulsecore_profile p);

/* decidegc -> millidegree C (power_supply 350 -> 35000, -50 -> -5000) */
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
static inline int pulsecore_decidegc_to_mc(int decidegc)
{
	return decidegc * 100;
}
#endif /* CONFIG_PULSECORE */

/* ---- ThermFlow (power_supply hook) ---- */
#ifdef CONFIG_PULSECORE_THERMFLOW
/*
 * Filter a power_supply property write.
 * Returns:
 *   0  -> leave @val untouched
 *   >0 -> use @out_val instead of @val
 */
int pulsecore_thermflow_filter_prop(struct power_supply *psy,
				    int psp,
				    const union power_supply_propval *val,
				    union power_supply_propval *out_val);
#else
static inline int
pulsecore_thermflow_filter_prop(struct power_supply *psy,
				int psp,
				const union power_supply_propval *val,
				union power_supply_propval *out_val)
{
	return 0;
}
#endif

/* ---- MemPulse (MGLRU / vmscan / OOM hooks) ---- */
#ifdef CONFIG_PULSECORE_MEMPULSE
int pulsecore_mempulse_effective_swappiness(int base);
unsigned int pulsecore_mempulse_mglru_ttl_ms(unsigned int fallback_ms);
bool pulsecore_mempulse_task_is_protected(struct task_struct *task);
void pulsecore_mempulse_note_fg_task(struct task_struct *task);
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
#endif

/* ---- MemSched (CFS / PSI hooks) ---- */
#ifdef CONFIG_PULSECORE_MEMSCHED
/*
 * Scale ONLY a task's vruntime increment (never delta_exec!).
 * Lock-free: READ_ONCE / atomic_t / per-CPU counters and >> 10 fixed-point math.
 * @burst_ns: current burst runtime (e.g. BORE burst_time or delta_exec).
 */
u64 pulsecore_memsched_scale_vruntime(struct task_struct *t, u64 vdelta,
				      u64 burst_ns);
bool pulsecore_memsched_allow_preempt(struct task_struct *wakee,
				      struct task_struct *curr);
void pulsecore_memsched_on_memstall(void);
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
static inline void pulsecore_memsched_on_memstall(void) { }
#endif

/* ---- FramePulse (input / schedutil / devfreq / cpuidle hooks) ---- */
#ifdef CONFIG_PULSECORE_FRAMEPULSE
void pulsecore_framepulse_input_event(unsigned int type, unsigned int code,
				      int value);
bool pulsecore_framepulse_boost_active(void);
unsigned int pulsecore_framepulse_util_floor(void);
unsigned int pulsecore_framepulse_devfreq_floor_pct(void);
unsigned int pulsecore_framepulse_idle_latency_cap_us(void);
#else
static inline void pulsecore_framepulse_input_event(unsigned int type,
						    unsigned int code,
						    int value) { }
static inline bool pulsecore_framepulse_boost_active(void) { return false; }
static inline unsigned int pulsecore_framepulse_util_floor(void) { return 0; }
static inline unsigned int pulsecore_framepulse_devfreq_floor_pct(void)
{
	return 0;
}
static inline unsigned int pulsecore_framepulse_idle_latency_cap_us(void)
{
	return 0;
}
#endif

#endif /* _LINUX_PULSECORE_H */
