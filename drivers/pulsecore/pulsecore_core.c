/* SPDX-License-Identifier: GPL-2.0 */
/*
 * PulseCore core (v0.9.0): /sys/kernel/pulsecore/ registry, live 6-profile
 * state machine (balanced, battery, smooth, bypass, gaming, ultra), unified
 * CASS steering helpers, PulseGov & PulseGPU parameter sync, late_initcall
 * safe activation, and unified single-syscall telemetry snapshot.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kobject.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include "pulsecore_internal.h"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("PulseCore");
MODULE_DESCRIPTION("PulseCore kernel QoL, governor & stability engine (v" PULSECORE_VERSION ")");

#define PC_ROOT_NAME	"pulsecore"

struct kobject *pc_root_kobj;
/* Stay dormant during early boot until late_initcall finishes all subsystem init. */
static atomic_t pc_state_enabled = ATOMIC_INIT(0);
static atomic_t pc_state_profile = ATOMIC_INIT(PC_PROFILE_BALANCED);
static atomic_t pc_state_prof_gen = ATOMIC_INIT(1);

const struct pc_profile_data pc_profiles[PC_PROFILE_MAX] = {
	[PC_PROFILE_BALANCED] = {
		.tf_max_current_ua	= 2000000,
		.tf_throttle_current_ua	= 1100000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= false,
		.tf_hw_bypass		= false,
		.mp_swappiness_bias	= 0,
		.mp_mglru_min_ttl_ms	= 1500,
		.mp_touch_ttl_boost_ms	= 500,
		.mp_fg_chain_depth	= 3,
		.mp_fg_swap_cluster	= 2,
		.mp_zram_comp		= "lz4kd",
		.ms_penalty_scale	= 1024,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 85,
		.fp_scroll_boost_ms	= 110,
		.fp_launch_boost_ms	= 450,
		.fp_util_clamp_min	= 256,
		.fp_launch_util_min	= 460,
		.fp_launch_cass_uclamp	= 560,
		.fp_fg_cass_uclamp	= 0,
		.fp_devfreq_floor_pct	= 35,
		.fp_idle_latency_cap_us	= 300,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 150,
		.io_bg_ra_cap_pct	= 60,
		.bp_boost_ms		= 25,
		.bp_util_floor		= 256,
		.bp_cass_uclamp_min	= 520,
		.pgov = {
			.up_rate_limit_us	= 1000,
			.down_rate_limit_us	= 8000,
			.big_margin		= 22,
			.little_margin		= 16,
			.slope_gain		= 96,
			.big_knee_pct		= 75,
			.fg_floor_util		= 0,
		},
		.pgpu = {
			.upthreshold		= 80,
			.downdiff		= 12,
			.slope_gain		= 96,
			.hold_ms		= 40,
			.floor_pct		= 35,
		},
	},
	[PC_PROFILE_BATTERY] = {
		.tf_max_current_ua	= 1500000,
		.tf_throttle_current_ua	= 850000,
		.tf_bypass_current_ua	= 1500000,
		.tf_charge_cap		= true,
		.tf_hw_bypass		= false,
		.mp_swappiness_bias	= -20,
		.mp_mglru_min_ttl_ms	= 1000,
		.mp_touch_ttl_boost_ms	= 250,
		.mp_fg_chain_depth	= 2,
		.mp_fg_swap_cluster	= 1,
		.mp_zram_comp		= "lzo-rle",
		.ms_penalty_scale	= 1280,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 45,
		.fp_scroll_boost_ms	= 60,
		.fp_launch_boost_ms	= 250,
		.fp_util_clamp_min	= 128,
		.fp_launch_util_min	= 280,
		.fp_launch_cass_uclamp	= 0,
		.fp_fg_cass_uclamp	= 0,
		.fp_devfreq_floor_pct	= 15,
		.fp_idle_latency_cap_us	= 0,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 125,
		.io_bg_ra_cap_pct	= 50,
		.bp_boost_ms		= 15,
		.bp_util_floor		= 160,
		.bp_cass_uclamp_min	= 0,
		.pgov = {
			.up_rate_limit_us	= 2000,
			.down_rate_limit_us	= 4000,
			.big_margin		= 12,
			.little_margin		= 8,
			.slope_gain		= 0,
			.big_knee_pct		= 85,
			.fg_floor_util		= 0,
		},
		.pgpu = {
			.upthreshold		= 88,
			.downdiff		= 8,
			.slope_gain		= 0,
			.hold_ms		= 15,
			.floor_pct		= 15,
		},
	},
	[PC_PROFILE_SMOOTH] = {
		.tf_max_current_ua	= 1900000,
		.tf_throttle_current_ua	= 1050000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= false,
		.tf_hw_bypass		= false,
		.mp_swappiness_bias	= 0,
		.mp_mglru_min_ttl_ms	= 1000,
		.mp_touch_ttl_boost_ms	= 250,
		.mp_fg_chain_depth	= 3,
		.mp_fg_swap_cluster	= 3,
		.mp_zram_comp		= "lz4kd",
		.ms_penalty_scale	= 1280,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 135,
		.fp_scroll_boost_ms	= 170,
		.fp_launch_boost_ms	= 620,
		.fp_util_clamp_min	= 448,
		.fp_launch_util_min	= 640,
		.fp_launch_cass_uclamp	= 660,
		.fp_fg_cass_uclamp	= 384,
		.fp_devfreq_floor_pct	= 60,
		.fp_idle_latency_cap_us	= 120,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 200,
		.io_bg_ra_cap_pct	= 45,
		.bp_boost_ms		= 35,
		.bp_util_floor		= 384,
		.bp_cass_uclamp_min	= 620,
		.pgov = {
			.up_rate_limit_us	= 250,
			.down_rate_limit_us	= 16000,
			.big_margin		= 30,
			.little_margin		= 22,
			.slope_gain		= 144,
			.big_knee_pct		= 66,
			.fg_floor_util		= 224,
		},
		.pgpu = {
			.upthreshold		= 70,
			.downdiff		= 16,
			.slope_gain		= 144,
			.hold_ms		= 65,
			.floor_pct		= 60,
		},
	},
	[PC_PROFILE_BYPASS] = {
		.tf_max_current_ua	= 2000000,
		.tf_throttle_current_ua	= 1000000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= true,
		.tf_hw_bypass		= true,
		.mp_swappiness_bias	= 10,
		.mp_mglru_min_ttl_ms	= 1500,
		.mp_touch_ttl_boost_ms	= 500,
		.mp_fg_chain_depth	= 3,
		.mp_fg_swap_cluster	= 2,
		.mp_zram_comp		= "lz4kd",
		.ms_penalty_scale	= 1152,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 110,
		.fp_scroll_boost_ms	= 140,
		.fp_launch_boost_ms	= 500,
		.fp_util_clamp_min	= 384,
		.fp_launch_util_min	= 560,
		.fp_launch_cass_uclamp	= 600,
		.fp_fg_cass_uclamp	= 0,
		.fp_devfreq_floor_pct	= 50,
		.fp_idle_latency_cap_us	= 200,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 175,
		.io_bg_ra_cap_pct	= 50,
		.bp_boost_ms		= 30,
		.bp_util_floor		= 320,
		.bp_cass_uclamp_min	= 560,
		.pgov = {
			.up_rate_limit_us	= 500,
			.down_rate_limit_us	= 12000,
			.big_margin		= 26,
			.little_margin		= 18,
			.slope_gain		= 112,
			.big_knee_pct		= 72,
			.fg_floor_util		= 128,
		},
		.pgpu = {
			.upthreshold		= 75,
			.downdiff		= 14,
			.slope_gain		= 112,
			.hold_ms		= 50,
			.floor_pct		= 50,
		},
	},
	[PC_PROFILE_GAMING] = {
		.tf_max_current_ua	= 1800000,
		.tf_throttle_current_ua	= 900000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= true,
		.tf_hw_bypass		= true,
		.mp_swappiness_bias	= -25,
		.mp_mglru_min_ttl_ms	= 900,
		.mp_touch_ttl_boost_ms	= 150,
		.mp_fg_chain_depth	= 1,
		.mp_fg_swap_cluster	= 3,
		.mp_zram_comp		= "lz4kd",
		.ms_penalty_scale	= 1408,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 150,
		.fp_scroll_boost_ms	= 180,
		.fp_launch_boost_ms	= 650,
		.fp_util_clamp_min	= 512,
		.fp_launch_util_min	= 700,
		.fp_launch_cass_uclamp	= 700,
		.fp_fg_cass_uclamp	= 520,
		.fp_devfreq_floor_pct	= 70,
		.fp_idle_latency_cap_us	= 80,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 200,
		.io_bg_ra_cap_pct	= 35,
		.bp_boost_ms		= 40,
		.bp_util_floor		= 448,
		.bp_cass_uclamp_min	= 660,
		.pgov = {
			.up_rate_limit_us	= 0,
			.down_rate_limit_us	= 20000,
			.big_margin		= 34,
			.little_margin		= 24,
			.slope_gain		= 160,
			.big_knee_pct		= 62,
			.fg_floor_util		= 384,
		},
		.pgpu = {
			.upthreshold		= 62,
			.downdiff		= 18,
			.slope_gain		= 176,
			.hold_ms		= 90,
			.floor_pct		= 70,
		},
	},
	[PC_PROFILE_ULTRA] = {
		.tf_max_current_ua	= 1800000,
		.tf_throttle_current_ua	= 900000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= true,
		.tf_hw_bypass		= true,
		.mp_swappiness_bias	= -35,
		.mp_mglru_min_ttl_ms	= 800,
		.mp_touch_ttl_boost_ms	= 0,
		.mp_fg_chain_depth	= 1,
		.mp_fg_swap_cluster	= 3,
		.mp_zram_comp		= "lz4kd",
		.ms_penalty_scale	= 1536,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 160,
		.fp_scroll_boost_ms	= 200,
		.fp_launch_boost_ms	= 750,
		.fp_util_clamp_min	= 600,
		.fp_launch_util_min	= 820,
		.fp_launch_cass_uclamp	= 768,
		.fp_fg_cass_uclamp	= 580,
		.fp_devfreq_floor_pct	= 80,
		.fp_idle_latency_cap_us	= 50,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 225,
		.io_bg_ra_cap_pct	= 25,
		.bp_boost_ms		= 45,
		.bp_util_floor		= 512,
		.bp_cass_uclamp_min	= 700,
		.pgov = {
			.up_rate_limit_us	= 0,
			.down_rate_limit_us	= 24000,
			.big_margin		= 40,
			.little_margin		= 28,
			.slope_gain		= 192,
			.big_knee_pct		= 58,
			.fg_floor_util		= 480,
		},
		.pgpu = {
			.upthreshold		= 55,
			.downdiff		= 20,
			.slope_gain		= 208,
			.hold_ms		= 110,
			.floor_pct		= 80,
		},
	},
};

static const char * const pc_profile_names[PC_PROFILE_MAX] = {
	"balanced", "battery", "smooth", "bypass", "gaming", "ultra",
};

struct pc_subsys_node pc_subsystems[PC_SUBSYS_MAX] = {
	[PC_SUBSYS_THERMFLOW]	= { .name = "thermflow" },
	[PC_SUBSYS_MEMPULSE]	= { .name = "mempulse" },
	[PC_SUBSYS_MEMSCHED]	= { .name = "sched" },
	[PC_SUBSYS_FRAMEPULSE]	= { .name = "framepulse" },
	[PC_SUBSYS_IOFLOW]	= { .name = "ioflow" },
	[PC_SUBSYS_BINDERPULSE]	= { .name = "binder" },
	[PC_SUBSYS_PULSEGUARD]	= { .name = "guard" },
};

void pc_static_kobj_release(struct kobject *kobj)
{
	/* Statically allocated inside pc_subsystems[]; nothing to free. */
}

bool pc_running(void)
{
	return atomic_read(&pc_state_enabled) != 0;
}

bool pulsecore_enabled(void)
{
	return pc_running();
}
EXPORT_SYMBOL_GPL(pulsecore_enabled);

enum pulsecore_profile pulsecore_profile(void)
{
	return (enum pulsecore_profile)atomic_read(&pc_state_profile);
}
EXPORT_SYMBOL_GPL(pulsecore_profile);

const char *pulsecore_profile_name(enum pulsecore_profile p)
{
	if (p < 0 || p >= PC_PROFILE_MAX)
		return "invalid";
	return pc_profile_names[p];
}
EXPORT_SYMBOL_GPL(pulsecore_profile_name);

void pulsecore_get_gov_params(struct pulsecore_gov_params *out)
{
	enum pulsecore_profile p = pulsecore_profile();

	if (!out)
		return;
	if (p < 0 || p >= PC_PROFILE_MAX)
		p = PC_PROFILE_BALANCED;
	*out = pc_profiles[p].pgov;
}
EXPORT_SYMBOL_GPL(pulsecore_get_gov_params);

void pulsecore_get_gpu_params(struct pulsecore_gpu_params *out)
{
	enum pulsecore_profile p = pulsecore_profile();

	if (!out)
		return;
	if (p < 0 || p >= PC_PROFILE_MAX)
		p = PC_PROFILE_BALANCED;
	*out = pc_profiles[p].pgpu;
}
EXPORT_SYMBOL_GPL(pulsecore_get_gpu_params);

unsigned int pulsecore_profile_gen(void)
{
	return (unsigned int)atomic_read(&pc_state_prof_gen);
}
EXPORT_SYMBOL_GPL(pulsecore_profile_gen);

/*
 * Unified CASS virtual uclamp.min floor for critical-path wakes
 * (BinderPulse sync IPC + LaunchPulse cold launch + CASS Turbo top-app).
 */
unsigned int pulsecore_cass_uclamp_min(struct task_struct *p)
{
	unsigned int bp_uc, fp_uc;

	if (!pc_running() || !p)
		return 0;

	bp_uc = pulsecore_binderpulse_cass_uclamp_min(p);
	fp_uc = pulsecore_framepulse_cass_uclamp_min(p);
	return max(bp_uc, fp_uc);
}
EXPORT_SYMBOL_GPL(pulsecore_cass_uclamp_min);

bool pulsecore_cass_prefer_little(struct task_struct *p)
{
	if (!pc_running() || !p)
		return false;
	return pulsecore_memsched_task_prefer_little(p);
}
EXPORT_SYMBOL_GPL(pulsecore_cass_prefer_little);

static void pc_apply_profile_all(enum pulsecore_profile p)
{
	int i;

	if (p < 0 || p >= PC_PROFILE_MAX)
		return;

	for (i = 0; i < PC_SUBSYS_MAX; i++) {
		if (pc_subsystems[i].registered &&
		    pc_subsystems[i].apply_profile)
			pc_subsystems[i].apply_profile(&pc_profiles[p]);
	}
	atomic_inc(&pc_state_prof_gen);
}

static ssize_t version_show(struct kobject *kobj, struct kobj_attribute *a,
			    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n", PULSECORE_VERSION);
}

static ssize_t enabled_show(struct kobject *kobj, struct kobj_attribute *a,
			    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", pc_running() ? 1 : 0);
}

static ssize_t enabled_store(struct kobject *kobj, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;
	atomic_set(&pc_state_enabled, val ? 1 : 0);
	return count;
}

static ssize_t profile_show(struct kobject *kobj, struct kobj_attribute *a,
			    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			 pulsecore_profile_name(pulsecore_profile()));
}

static ssize_t profile_store(struct kobject *kobj, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	int i;
	size_t len = strcspn(buf, " \t\r\n");

	for (i = 0; i < PC_PROFILE_MAX; i++) {
		if (strlen(pc_profile_names[i]) == len &&
		    !strncmp(buf, pc_profile_names[i], len)) {
			atomic_set(&pc_state_profile, i);
			pc_apply_profile_all((enum pulsecore_profile)i);
			pr_info("profile set to %s\n", pc_profile_names[i]);
			return count;
		}
	}
	return -EINVAL;
}

static ssize_t available_profiles_show(struct kobject *k,
				       struct kobj_attribute *a, char *buf)
{
	int i;
	ssize_t len = 0;

	for (i = 0; i < PC_PROFILE_MAX; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%s%s",
				 i ? " " : "", pc_profile_names[i]);
	len += scnprintf(buf + len, PAGE_SIZE - len, "\n");
	return len;
}

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *a,
			   char *buf)
{
	return scnprintf(buf, PAGE_SIZE,
			"enabled=%d profile=%s version=%s subsys=%d%d%d%d%d%d%d\n",
			pc_running() ? 1 : 0,
			pulsecore_profile_name(pulsecore_profile()),
			PULSECORE_VERSION,
			pc_subsystems[PC_SUBSYS_THERMFLOW].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_MEMPULSE].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_MEMSCHED].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_FRAMEPULSE].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_IOFLOW].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_BINDERPULSE].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_PULSEGUARD].registered ? 1 : 0);
}

static ssize_t telemetry_show(struct kobject *kobj, struct kobj_attribute *a,
			      char *buf)
{
	ssize_t len = 0;

	len += scnprintf(buf + len, PAGE_SIZE - len,
			 "version=%s\nenabled=%d\nprofile=%s\n",
			 PULSECORE_VERSION,
			 pc_running() ? 1 : 0,
			 pulsecore_profile_name(pulsecore_profile()));
	len += tf_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += mp_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += ms_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += fp_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += io_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += bp_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += pg_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += pulsecore_pulsegov_telemetry(buf + len, PAGE_SIZE - len);
	len += pulsecore_pulsegpu_telemetry(buf + len, PAGE_SIZE - len);
	return len;
}

static struct kobj_attribute pc_attr_version = __ATTR_RO(version);
static struct kobj_attribute pc_attr_enabled = __ATTR(enabled, 0644,
			enabled_show, enabled_store);
static struct kobj_attribute pc_attr_profile = __ATTR(profile, 0644,
			profile_show, profile_store);
static struct kobj_attribute pc_attr_available = __ATTR_RO(available_profiles);
static struct kobj_attribute pc_attr_status = __ATTR_RO(status);
static struct kobj_attribute pc_attr_telemetry = __ATTR_RO(telemetry);

static struct attribute *pc_root_attrs[] = {
	&pc_attr_version.attr,
	&pc_attr_enabled.attr,
	&pc_attr_profile.attr,
	&pc_attr_available.attr,
	&pc_attr_status.attr,
	&pc_attr_telemetry.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pc_root);

static int __init pulsecore_core_init(void)
{
	int ret;

	pc_root_kobj = kobject_create_and_add(PC_ROOT_NAME, kernel_kobj);
	if (!pc_root_kobj)
		return -ENOMEM;

	ret = sysfs_create_groups(pc_root_kobj, pc_root_groups);
	if (ret) {
		pr_err("failed to create root sysfs attrs: %d\n", ret);
		goto err_root;
	}

	ret = thermflow_init();
	if (ret)
		goto err_tf;

	ret = mempulse_init();
	if (ret)
		goto err_mp;

	ret = memsched_init();
	if (ret)
		goto err_ms;

	ret = framepulse_init();
	if (ret)
		goto err_fp;

	ret = ioflow_init();
	if (ret)
		goto err_io;

	ret = binderpulse_init();
	if (ret)
		goto err_bp;

	ret = pulseguard_init();
	if (ret)
		goto err_pg;

	pc_apply_profile_all(pulsecore_profile());
	smp_wmb();
	atomic_set(&pc_state_enabled, 1);

	pr_info("PulseCore %s loaded (7 subsystems + PulseGov/PulseGPU), profile=%s\n",
		PULSECORE_VERSION, pulsecore_profile_name(pulsecore_profile()));
	return 0;

err_pg:
	binderpulse_exit();
err_bp:
	ioflow_exit();
err_io:
	framepulse_exit();
err_fp:
	memsched_exit();
err_ms:
	mempulse_exit();
err_mp:
	thermflow_exit();
err_tf:
	sysfs_remove_groups(pc_root_kobj, pc_root_groups);
err_root:
	kobject_put(pc_root_kobj);
	pc_root_kobj = NULL;
	return ret;
}

static void __exit pulsecore_core_exit(void)
{
	atomic_set(&pc_state_enabled, 0);
	smp_mb();

	pulseguard_exit();
	binderpulse_exit();
	ioflow_exit();
	framepulse_exit();
	memsched_exit();
	mempulse_exit();
	thermflow_exit();
	if (pc_root_kobj) {
		sysfs_remove_groups(pc_root_kobj, pc_root_groups);
		kobject_put(pc_root_kobj);
		pc_root_kobj = NULL;
	}
}

#ifdef CONFIG_OF
/*
 * Fix stock qogirl6.dtsi omission where sprd,qos = <&gpu_qos> is commented out
 * while mali_kbase_config_qogirl6.c still asserts QOS_SEL=1 and programs 0.
 * Attaching sprd,qos before vendor_dlkm loads mali_kbase.ko restores hardware
 * AXI NIC400 priority (arqos=6, awqos=6) with zero vendor_boot/ko rebuild.
 */
static int __init pulsecore_gpu_qos_dt_fixup(void)
{
	struct device_node *gpu_np, *qos_np;
	struct property *prop;
	__be32 *val;

	gpu_np = of_find_compatible_node(NULL, NULL, "sprd,mali-natt");
	if (!gpu_np)
		return 0;

	if (of_find_property(gpu_np, "sprd,qos", NULL)) {
		of_node_put(gpu_np);
		return 0;
	}

	qos_np = of_find_node_by_path("/qos/qos@0");
	if (!qos_np || !qos_np->phandle) {
		of_node_put(qos_np);
		of_node_put(gpu_np);
		return 0;
	}

	prop = kzalloc(sizeof(*prop), GFP_KERNEL);
	val = kmalloc(sizeof(*val), GFP_KERNEL);
	if (prop && val) {
		*val = cpu_to_be32(qos_np->phandle);
		prop->name = "sprd,qos";
		prop->length = sizeof(*val);
		prop->value = val;
		if (!of_add_property(gpu_np, prop)) {
			pr_info("attached sprd,qos phandle 0x%x to Mali GPU (AXI QoS 0 -> 6)\n",
				qos_np->phandle);
		} else {
			kfree(val);
			kfree(prop);
		}
	} else {
		kfree(val);
		kfree(prop);
	}

	of_node_put(qos_np);
	of_node_put(gpu_np);
	return 0;
}
subsys_initcall(pulsecore_gpu_qos_dt_fixup);
#endif

late_initcall(pulsecore_core_init);
module_exit(pulsecore_core_exit);
