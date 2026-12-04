/* SPDX-License-Identifier: GPL-2.0 */
/*
 * PulseCore (v1.2.0) - internal shared types, profile table, telemetry, and
 * subsystem lifecycle. Internal to drivers/pulsecore/.
 */
#ifndef _PULSECORE_INTERNAL_H
#define _PULSECORE_INTERNAL_H

#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/sched.h>
#include <linux/atomic.h>
#include <linux/mm.h>
#include <linux/pulsecore.h>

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

#define PC_FP_ONE		1024U
#define pc_mul1024_u64(v, p)	(((u64)(v) * (u64)(p)) >> 10)
#define MP_FG_CHAIN_MAX		4

struct pc_profile_data {
	/* ThermFlow */
	unsigned int tf_max_current_ua;
	unsigned int tf_throttle_current_ua;
	unsigned int tf_bypass_current_ua;
	bool tf_charge_cap;
	bool tf_hw_bypass;
	/* MemPulse */
	int mp_swappiness_bias;
	unsigned int mp_mglru_min_ttl_ms;
	unsigned int mp_touch_ttl_boost_ms;
	unsigned int mp_fg_chain_depth;
	unsigned int mp_fg_swap_cluster;
	const char *mp_zram_comp;
	/* MemSched */
	unsigned int ms_penalty_scale;
	bool ms_protect_fg_preempt;
	bool ms_bg_little_contain;
	/* FramePulse + LaunchPulse */
	unsigned int fp_input_boost_ms;
	unsigned int fp_scroll_boost_ms;
	unsigned int fp_launch_boost_ms;
	unsigned int fp_util_clamp_min;
	unsigned int fp_launch_util_min;
	unsigned int fp_launch_cass_uclamp;
	unsigned int fp_fg_cass_uclamp;
	unsigned int fp_devfreq_floor_pct;
	unsigned int fp_idle_latency_cap_us;
	bool fp_thermal_derate;
	/* IOFlow */
	unsigned int io_fg_ra_boost_pct;
	unsigned int io_bg_ra_cap_pct;
	/* BinderPulse */
	unsigned int bp_boost_ms;
	unsigned int bp_util_floor;
	unsigned int bp_cass_uclamp_min;
	/* PulseGov & PulseGPU */
	struct pulsecore_gov_params pgov;
	struct pulsecore_gpu_params pgpu;
};

extern const struct pc_profile_data pc_profiles[PC_PROFILE_MAX];

struct pc_subsys_node {
	const char *name;
	struct kobject kobj;
	bool registered;
	void (*apply_profile)(const struct pc_profile_data *cfg);
};

extern struct pc_subsys_node pc_subsystems[PC_SUBSYS_MAX];
extern struct kobject *pc_root_kobj;

bool pc_running(void);
void pc_static_kobj_release(struct kobject *kobj);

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
bool mp_task_group_in_fg_chain(struct task_struct *task);
int mp_telemetry_snprint(char *buf, size_t size);
#else
static inline int __init mempulse_init(void) { return 0; }
static inline void mempulse_exit(void) { }
static inline bool mp_task_in_fg_chain(const char *comm) { return false; }
static inline bool mp_task_group_in_fg_chain(struct task_struct *task)
{
	return false;
}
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

#ifdef CONFIG_PULSECORE_BINDERPULSE
int __init binderpulse_init(void);
void binderpulse_exit(void);
int bp_telemetry_snprint(char *buf, size_t size);
#else
static inline int __init binderpulse_init(void) { return 0; }
static inline void binderpulse_exit(void) { }
static inline int bp_telemetry_snprint(char *buf, size_t size) { return 0; }
#endif

#ifdef CONFIG_PULSECORE_PULSEGUARD
int __init pulseguard_init(void);
void pulseguard_exit(void);
int pg_telemetry_snprint(char *buf, size_t size);
#else
static inline int __init pulseguard_init(void) { return 0; }
static inline void pulseguard_exit(void) { }
static inline int pg_telemetry_snprint(char *buf, size_t size) { return 0; }
#endif

#endif /* _PULSECORE_INTERNAL_H */
