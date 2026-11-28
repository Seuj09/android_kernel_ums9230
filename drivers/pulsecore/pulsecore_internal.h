/* SPDX-License-Identifier: GPL-2.0 */
/*
 * PulseCore - internal shared types, profile table, cross-subsystem telemetry,
 * and subsystem lifecycle. Internal to drivers/pulsecore/.
 */
#ifndef _PULSECORE_INTERNAL_H
#define _PULSECORE_INTERNAL_H

#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/sched.h>
#include <linux/atomic.h>
#include <linux/mm.h>
#include <linux/pulsecore.h>

/* ---- Linux 4.xx / 5.0+ totalram_pages compat ---- */
#if defined(totalram_pages)
static inline unsigned long pc_totalram_pages(void)
{
	return totalram_pages;
}
#else
static inline unsigned long pc_totalram_pages(void)
{
	return totalram_pages();
}
#endif

/* ---- fixed point: per-1024 multipliers, 64-bit safe shift math ---- */
#define PC_FP_ONE		1024U
#define pc_mul1024_u64(v, p)	(((u64)(v) * (u64)(p)) >> 10)

/* MemPulse foreground-chain capacity (most recent N foreground comms). */
#define MP_FG_CHAIN_MAX		4

/* ---- profile parameter set applied live to every subsystem ---- */
struct pc_profile_data {
	/* ThermFlow: currents in uA */
	unsigned int tf_max_current_ua;
	unsigned int tf_throttle_current_ua;
	unsigned int tf_bypass_current_ua;
	bool tf_charge_cap;		/* enable SOC cap */
	bool tf_hw_bypass;		/* engage hardware charge-bypass at cap */
	/* MemPulse */
	int mp_swappiness_bias;
	unsigned int mp_mglru_min_ttl_ms;
	unsigned int mp_touch_ttl_boost_ms;
	unsigned int mp_fg_chain_depth;
	const char *mp_zram_comp;	/* "lz4kd" | "lzo-rle" | "zstd" */
	/* MemSched */
	unsigned int ms_penalty_scale;	/* per-1024 scale on tier penalties */
	bool ms_protect_fg_preempt;
	/* FramePulse */
	unsigned int fp_input_boost_ms;
	unsigned int fp_scroll_boost_ms;
	unsigned int fp_util_clamp_min;		/* 0..1024 */
	unsigned int fp_devfreq_floor_pct;	/* 0..100 */
	unsigned int fp_idle_latency_cap_us;	/* 0 = no cap */
	bool fp_thermal_derate;			/* scale boosts by ThermFlow headroom */
	/* IOFlow */
	unsigned int io_fg_ra_boost_pct;	/* 100..250% foreground readahead */
	unsigned int io_bg_ra_cap_pct;		/* 25..100% background cap under load */
};

extern const struct pc_profile_data pc_profiles[PC_PROFILE_MAX];

/* ---- shared subsystem registry ---- */
struct pc_subsys_node {
	const char *name;
	struct kobject kobj;
	bool registered;
	void (*apply_profile)(const struct pc_profile_data *cfg);
};

extern struct pc_subsys_node pc_subsystems[PC_SUBSYS_MAX];
extern struct kobject *pc_root_kobj;	/* /sys/kernel/pulsecore */

/* Core state read by all modules. */
bool pc_running(void);

/* Shared no-op release for statically embedded subsystem kobjects. */
void pc_static_kobj_release(struct kobject *kobj);

/* ---- Subsystem init/exit + telemetry snapshot helpers ---- */
#ifdef CONFIG_PULSECORE_THERMFLOW
int __init thermflow_init(void);
void thermflow_exit(void);
int tf_telemetry_snprint(char *buf, size_t size);
#else
static inline int __init thermflow_init(void) { return 0; }
static inline void thermflow_exit(void) { }
static inline int tf_telemetry_snprint(char *buf, size_t size) { return 0; }
#endif

#ifdef CONFIG_PULSECORE_MEMPULSE
int __init mempulse_init(void);
void mempulse_exit(void);
bool mp_task_in_fg_chain(const char *comm);
int mp_telemetry_snprint(char *buf, size_t size);
#else
static inline int __init mempulse_init(void) { return 0; }
static inline void mempulse_exit(void) { }
static inline bool mp_task_in_fg_chain(const char *comm) { return false; }
static inline int mp_telemetry_snprint(char *buf, size_t size) { return 0; }
#endif

#ifdef CONFIG_PULSECORE_MEMSCHED
int __init memsched_init(void);
void memsched_exit(void);
int ms_telemetry_snprint(char *buf, size_t size);
#else
static inline int __init memsched_init(void) { return 0; }
static inline void memsched_exit(void) { }
static inline int ms_telemetry_snprint(char *buf, size_t size) { return 0; }
#endif

#ifdef CONFIG_PULSECORE_FRAMEPULSE
int __init framepulse_init(void);
void framepulse_exit(void);
int fp_telemetry_snprint(char *buf, size_t size);
#else
static inline int __init framepulse_init(void) { return 0; }
static inline void framepulse_exit(void) { }
static inline int fp_telemetry_snprint(char *buf, size_t size) { return 0; }
#endif

#ifdef CONFIG_PULSECORE_IOFLOW
int __init ioflow_init(void);
void ioflow_exit(void);
int io_telemetry_snprint(char *buf, size_t size);
#else
static inline int __init ioflow_init(void) { return 0; }
static inline void ioflow_exit(void) { }
static inline int io_telemetry_snprint(char *buf, size_t size) { return 0; }
#endif

#endif /* _PULSECORE_INTERNAL_H */
