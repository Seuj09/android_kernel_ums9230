/* SPDX-License-Identifier: GPL-2.0 */
/*
 * PulseCore core (v0.5.0): /sys/kernel/pulsecore/ registry, live 5-profile
 * state machine, late_initcall safe activation, and unified telemetry snapshot.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kobject.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include "pulsecore_internal.h"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("PulseCore");
MODULE_DESCRIPTION("PulseCore kernel QoL core (v" PULSECORE_VERSION ")");

#define PC_ROOT_NAME	"pulsecore"

struct kobject *pc_root_kobj;
/* Stay dormant during early boot until late_initcall finishes registering all subsystems. */
static atomic_t pc_state_enabled = ATOMIC_INIT(0);
static atomic_t pc_state_profile = ATOMIC_INIT(PC_PROFILE_BALANCED);

/*
 * Tuned for mid/low-RAM Android devices (e.g. Unisoc UMS9230 / T606 with
 * 2xA75 + 6xA55, MGLRU, BORE, uclamp, schedutil, lz4kd ZRAM). Every field
 * here is propagated live whenever /sys/kernel/pulsecore/profile is written.
 */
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
		.mp_zram_comp		= "lz4kd",
		.ms_penalty_scale	= 1024,		/* 1.0x tier default */
		.ms_protect_fg_preempt	= true,
		.fp_input_boost_ms	= 85,
		.fp_scroll_boost_ms	= 110,
		.fp_util_clamp_min	= 256,		/* 25% of cluster cap */
		.fp_devfreq_floor_pct	= 35,
		.fp_idle_latency_cap_us	= 300,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 150,
		.io_bg_ra_cap_pct	= 60,
	},
	[PC_PROFILE_BATTERY] = {
		.tf_max_current_ua	= 1500000,
		.tf_throttle_current_ua	= 850000,
		.tf_bypass_current_ua	= 1500000,
		.tf_charge_cap		= true,		/* 80% cap */
		.tf_hw_bypass		= false,
		.mp_swappiness_bias	= -20,
		.mp_mglru_min_ttl_ms	= 1000,
		.mp_touch_ttl_boost_ms	= 250,
		.mp_fg_chain_depth	= 2,
		.mp_zram_comp		= "lzo-rle",
		.ms_penalty_scale	= 1280,		/* 1.25x bg dampen */
		.ms_protect_fg_preempt	= true,
		.fp_input_boost_ms	= 45,
		.fp_scroll_boost_ms	= 60,
		.fp_util_clamp_min	= 128,		/* 12.5% */
		.fp_devfreq_floor_pct	= 15,
		.fp_idle_latency_cap_us	= 0,		/* allow deep idle */
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 125,
		.io_bg_ra_cap_pct	= 50,
	},
	[PC_PROFILE_SMOOTH] = {
		.tf_max_current_ua	= 1900000,
		.tf_throttle_current_ua	= 1050000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= false,
		.tf_hw_bypass		= false,
		.mp_swappiness_bias	= 20,
		.mp_mglru_min_ttl_ms	= 2000,
		.mp_touch_ttl_boost_ms	= 750,
		.mp_fg_chain_depth	= 4,
		.mp_zram_comp		= "lz4kd",
		.ms_penalty_scale	= 1280,
		.ms_protect_fg_preempt	= true,
		.fp_input_boost_ms	= 130,
		.fp_scroll_boost_ms	= 160,
		.fp_util_clamp_min	= 410,		/* 40% */
		.fp_devfreq_floor_pct	= 55,
		.fp_idle_latency_cap_us	= 150,		/* keep shallow WFI */
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 200,
		.io_bg_ra_cap_pct	= 50,
	},
	[PC_PROFILE_BYPASS] = {
		.tf_max_current_ua	= 2000000,
		.tf_throttle_current_ua	= 1000000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= true,		/* 80% cap */
		.tf_hw_bypass		= true,		/* 0 uA batt, USB powers sys */
		.mp_swappiness_bias	= 10,
		.mp_mglru_min_ttl_ms	= 1500,
		.mp_touch_ttl_boost_ms	= 500,
		.mp_fg_chain_depth	= 3,
		.mp_zram_comp		= "lz4kd",
		.ms_penalty_scale	= 1152,
		.ms_protect_fg_preempt	= true,
		.fp_input_boost_ms	= 110,
		.fp_scroll_boost_ms	= 140,
		.fp_util_clamp_min	= 384,		/* 37.5% */
		.fp_devfreq_floor_pct	= 50,
		.fp_idle_latency_cap_us	= 200,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 175,
		.io_bg_ra_cap_pct	= 50,
	},
	[PC_PROFILE_GAMING] = {
		.tf_max_current_ua	= 1800000,
		.tf_throttle_current_ua	= 900000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= true,		/* cap + bypass reduces heat */
		.tf_hw_bypass		= true,
		.mp_swappiness_bias	= 15,
		.mp_mglru_min_ttl_ms	= 2000,
		.mp_touch_ttl_boost_ms	= 750,
		.mp_fg_chain_depth	= 4,
		.mp_zram_comp		= "lz4kd",
		.ms_penalty_scale	= 1408,		/* 1.375x bg dampen */
		.ms_protect_fg_preempt	= true,
		.fp_input_boost_ms	= 150,
		.fp_scroll_boost_ms	= 180,
		.fp_util_clamp_min	= 512,		/* 50% (thermal-derated!) */
		.fp_devfreq_floor_pct	= 65,
		.fp_idle_latency_cap_us	= 100,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 200,
		.io_bg_ra_cap_pct	= 35,
	},
};

static const char * const pc_profile_names[PC_PROFILE_MAX] = {
	"balanced", "battery", "smooth", "bypass", "gaming",
};

struct pc_subsys_node pc_subsystems[PC_SUBSYS_MAX] = {
	[PC_SUBSYS_THERMFLOW]	= { .name = "thermflow" },
	[PC_SUBSYS_MEMPULSE]	= { .name = "mempulse" },
	[PC_SUBSYS_MEMSCHED]	= { .name = "sched" },
	[PC_SUBSYS_FRAMEPULSE]	= { .name = "framepulse" },
	[PC_SUBSYS_IOFLOW]	= { .name = "ioflow" },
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
			"enabled=%d profile=%s version=%s subsys=%d%d%d%d%d\n",
			pc_running() ? 1 : 0,
			pulsecore_profile_name(pulsecore_profile()),
			PULSECORE_VERSION,
			pc_subsystems[PC_SUBSYS_THERMFLOW].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_MEMPULSE].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_MEMSCHED].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_FRAMEPULSE].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_IOFLOW].registered ? 1 : 0);
}

/*
 * Unified single-read telemetry snapshot across all 5 subsystems.
 * Used by KernelSU WebUI and adb scripts to poll live state in one syscall.
 */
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

	pc_apply_profile_all(pulsecore_profile());
	smp_wmb();
	atomic_set(&pc_state_enabled, 1);

	pr_info("PulseCore %s loaded, profile=%s\n", PULSECORE_VERSION,
		pulsecore_profile_name(pulsecore_profile()));
	return 0;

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

/*
 * Run at late_initcall so platform power supplies, fuel gauges, devfreq,
 * cpufreq, and input drivers have all probed before PulseCore activates.
 */
late_initcall(pulsecore_core_init);
module_exit(pulsecore_core_exit);
