/* SPDX-License-Identifier: GPL-2.0 */
/*
 * FramePulse (v0.5.0): thermal-coupled touch/scroll micro-boosts for schedutil
 * CPU utilization, simple_ondemand devfreq floor, and cpuidle exit-latency cap.
 *
 * PulseLink: automatically scales boost floors by ThermFlow thermal headroom
 * (0..1024) when thermal_derate=1, so touch boosts never fight thermal limits.
 *
 * No kernel timers, no wakelocks: boost windows use wrap-safe jiffies stamps
 * initialized at framepulse_init() and expire lazily on consumer hot paths.
 */
#define pr_fmt(fmt) "framepulse: " fmt

#include <linux/module.h>
#include <linux/sched.h>
#include <linux/jiffies.h>
#include <linux/atomic.h>
#include <linux/sysfs.h>
#include <linux/percpu.h>
#include <uapi/linux/input-event-codes.h>
#include "pulsecore_internal.h"

static atomic_t fp_enabled		= ATOMIC_INIT(1);
static atomic_t fp_thermal_derate	= ATOMIC_INIT(1);
static unsigned int input_boost_ms	= 85;
static unsigned int scroll_boost_ms	= 110;
static unsigned int util_clamp_min	= 256;	/* per-1024 of cluster capacity */
static unsigned int devfreq_floor_pct	= 35;	/* percent of [min..max] */
static unsigned int idle_latency_cap_us	= 300;	/* max cpuidle exit latency while boosting */

/* Wrap-safe jiffies stamps (written from input IRQ/softirq, read lock-free). */
static unsigned long fp_boost_until_jiffies;
static unsigned long fp_last_touch_jiffies;
static atomic_t fp_has_touched		= ATOMIC_INIT(0);

static DEFINE_PER_CPU(unsigned long, fp_boost_events);

static void fp_apply_profile(const struct pc_profile_data *cfg)
{
	WRITE_ONCE(input_boost_ms, cfg->fp_input_boost_ms);
	WRITE_ONCE(scroll_boost_ms, cfg->fp_scroll_boost_ms);
	WRITE_ONCE(util_clamp_min, cfg->fp_util_clamp_min);
	WRITE_ONCE(devfreq_floor_pct, cfg->fp_devfreq_floor_pct);
	WRITE_ONCE(idle_latency_cap_us, cfg->fp_idle_latency_cap_us);
	atomic_set(&fp_thermal_derate, cfg->fp_thermal_derate ? 1 : 0);
}

static inline void fp_arm_window(unsigned int ms)
{
	unsigned long now = jiffies;
	unsigned long until = now + msecs_to_jiffies(ms);
	unsigned long prev_until = READ_ONCE(fp_boost_until_jiffies);
	bool first = !atomic_read(&fp_has_touched);

	if (!ms)
		return;

	WRITE_ONCE(fp_last_touch_jiffies, now);
	if (first)
		atomic_set(&fp_has_touched, 1);

	/* Count a new boost window when transitioning from idle -> active. */
	if (first || !time_before(now, prev_until))
		raw_cpu_inc(fp_boost_events);

	/* Extend the boost window forward (always write on first touch or expiry). */
	if (first || !time_before(now, prev_until) || time_after(until, prev_until))
		WRITE_ONCE(fp_boost_until_jiffies, until);
}

/*
 * Called from drivers/input/input.c:input_handle_event().
 * Filters strictly to real touchscreen & interactive physical keys so
 * accelerometers, gyroscopes, hall/proximity sensors never wake-boost CPUs.
 */
void pulsecore_framepulse_input_event(unsigned int type, unsigned int code,
				      int value)
{
	if (!pc_running() || !atomic_read(&fp_enabled))
		return;

	if (type == EV_ABS) {
		if (code == ABS_MT_TRACKING_ID && value >= 0) {
			fp_arm_window(READ_ONCE(input_boost_ms));
		} else if (code == ABS_MT_POSITION_X ||
			   code == ABS_MT_POSITION_Y) {
			fp_arm_window(READ_ONCE(scroll_boost_ms));
		}
		return;
	}

	if (type == EV_KEY && value > 0) {
		switch (code) {
		case BTN_TOUCH:
		case KEY_POWER:
		case KEY_VOLUMEUP:
		case KEY_VOLUMEDOWN:
		case KEY_HOME:
		case KEY_BACK:
			fp_arm_window(READ_ONCE(input_boost_ms));
			break;
		default:
			break;
		}
	}
}
EXPORT_SYMBOL_GPL(pulsecore_framepulse_input_event);

bool pulsecore_framepulse_boost_active(void)
{
	if (!pc_running() || !atomic_read(&fp_enabled))
		return false;
	if (!atomic_read(&fp_has_touched))
		return false;
	return time_before(jiffies, READ_ONCE(fp_boost_until_jiffies));
}
EXPORT_SYMBOL_GPL(pulsecore_framepulse_boost_active);

static inline unsigned int fp_apply_derate(unsigned int val)
{
	if (!val || !atomic_read(&fp_thermal_derate))
		return val;
	return (val * pulsecore_thermflow_headroom()) >> 10;
}

/* Called by schedutil (sugov_get_util): per-1024 utilization floor; 0 = off. */
unsigned int pulsecore_framepulse_util_floor(void)
{
	if (!pulsecore_framepulse_boost_active())
		return 0;
	return fp_apply_derate(READ_ONCE(util_clamp_min));
}
EXPORT_SYMBOL_GPL(pulsecore_framepulse_util_floor);

/* Called by simple_ondemand devfreq: percent of [min_freq..max_freq]; 0 = off. */
unsigned int pulsecore_framepulse_devfreq_floor_pct(void)
{
	if (!pulsecore_framepulse_boost_active())
		return 0;
	return fp_apply_derate(READ_ONCE(devfreq_floor_pct));
}
EXPORT_SYMBOL_GPL(pulsecore_framepulse_devfreq_floor_pct);

/* Called by cpuidle (menu/teo): max exit latency (us) while boosting; 0 = off. */
unsigned int pulsecore_framepulse_idle_latency_cap_us(void)
{
	if (!pulsecore_framepulse_boost_active())
		return 0;
	/* When thermally saturated (headroom < 256), allow deep idle to cool down. */
	if (atomic_read(&fp_thermal_derate) &&
	    pulsecore_thermflow_headroom() < 256U)
		return 0;
	return READ_ONCE(idle_latency_cap_us);
}
EXPORT_SYMBOL_GPL(pulsecore_framepulse_idle_latency_cap_us);

int fp_telemetry_snprint(char *buf, size_t size)
{
	unsigned long boosts = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		boosts += per_cpu(fp_boost_events, cpu);

	return scnprintf(buf, size,
			 "fp_enabled=%d\nfp_active=%d\nfp_boosts=%lu\nfp_eff_util=%u\nfp_eff_devfreq=%u\n",
			 atomic_read(&fp_enabled),
			 pulsecore_framepulse_boost_active() ? 1 : 0,
			 boosts,
			 fp_apply_derate(READ_ONCE(util_clamp_min)),
			 fp_apply_derate(READ_ONCE(devfreq_floor_pct)));
}

static ssize_t enabled_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&fp_enabled));
}
static ssize_t enabled_store(struct kobject *k, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	bool v;

	if (kstrtobool(buf, &v))
		return -EINVAL;
	atomic_set(&fp_enabled, v ? 1 : 0);
	return count;
}
static struct kobj_attribute fp_attr_enabled =
	__ATTR(enabled, 0644, enabled_show, enabled_store);

static ssize_t thermal_derate_show(struct kobject *k, struct kobj_attribute *a,
				   char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&fp_thermal_derate));
}
static ssize_t thermal_derate_store(struct kobject *k, struct kobj_attribute *a,
				    const char *buf, size_t count)
{
	bool v;

	if (kstrtobool(buf, &v))
		return -EINVAL;
	atomic_set(&fp_thermal_derate, v ? 1 : 0);
	return count;
}
static struct kobj_attribute fp_attr_derate =
	__ATTR(thermal_derate, 0644, thermal_derate_show, thermal_derate_store);

static ssize_t boost_active_show(struct kobject *k, struct kobj_attribute *a,
				 char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 pulsecore_framepulse_boost_active() ? 1 : 0);
}
static struct kobj_attribute fp_attr_active = __ATTR_RO(boost_active);

static ssize_t last_touch_age_ms_show(struct kobject *k,
				      struct kobj_attribute *a, char *buf)
{
	if (!atomic_read(&fp_has_touched))
		return scnprintf(buf, PAGE_SIZE, "0\n");
	return scnprintf(buf, PAGE_SIZE, "%u\n",
			 jiffies_to_msecs(jiffies -
					  READ_ONCE(fp_last_touch_jiffies)));
}
static struct kobj_attribute fp_attr_age = __ATTR_RO(last_touch_age_ms);

static ssize_t stats_show(struct kobject *k, struct kobj_attribute *a,
			  char *buf)
{
	unsigned long boosts = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		boosts += per_cpu(fp_boost_events, cpu);

	return scnprintf(buf, PAGE_SIZE,
			 "active=%d boost_events=%lu util_floor=%u eff_util=%u devfreq_pct=%u eff_devfreq=%u idle_cap_us=%u headroom=%u\n",
			 pulsecore_framepulse_boost_active() ? 1 : 0,
			 boosts,
			 READ_ONCE(util_clamp_min),
			 fp_apply_derate(READ_ONCE(util_clamp_min)),
			 READ_ONCE(devfreq_floor_pct),
			 fp_apply_derate(READ_ONCE(devfreq_floor_pct)),
			 READ_ONCE(idle_latency_cap_us),
			 pulsecore_thermflow_headroom());
}
static struct kobj_attribute fp_attr_stats = __ATTR_RO(stats);

#define FP_UINT_RW(_name, _var, _max)					\
static ssize_t _name##_show(struct kobject *k, struct kobj_attribute *a, \
			    char *buf)					\
{									\
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(_var));	\
}									\
static ssize_t _name##_store(struct kobject *k, struct kobj_attribute *a, \
			     const char *buf, size_t count)		\
{									\
	unsigned int v;							\
	if (kstrtouint(buf, 0, &v) || v > _max)				\
		return -EINVAL;						\
	WRITE_ONCE(_var, v);						\
	return count;							\
}									\
static struct kobj_attribute fp_attr_##_name = __ATTR(_name, 0644,	\
		_name##_show, _name##_store);

FP_UINT_RW(input_boost_ms, input_boost_ms, 500)
FP_UINT_RW(scroll_boost_ms, scroll_boost_ms, 500)
FP_UINT_RW(util_clamp_min, util_clamp_min, 1024)
FP_UINT_RW(devfreq_floor_pct, devfreq_floor_pct, 100)
FP_UINT_RW(idle_latency_cap_us, idle_latency_cap_us, 10000)

static struct attribute *fp_attrs[] = {
	&fp_attr_enabled.attr,
	&fp_attr_derate.attr,
	&fp_attr_active.attr,
	&fp_attr_age.attr,
	&fp_attr_input_boost_ms.attr,
	&fp_attr_scroll_boost_ms.attr,
	&fp_attr_util_clamp_min.attr,
	&fp_attr_devfreq_floor_pct.attr,
	&fp_attr_idle_latency_cap_us.attr,
	&fp_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(fp);

static struct kobj_type fp_ktype = {
	.sysfs_ops	= &kobj_sysfs_ops,
	.release	= pc_static_kobj_release,
	.default_groups = fp_groups,
};

int __init framepulse_init(void)
{
	int ret;

	WRITE_ONCE(fp_boost_until_jiffies, jiffies);
	WRITE_ONCE(fp_last_touch_jiffies, jiffies);
	pc_subsystems[PC_SUBSYS_FRAMEPULSE].apply_profile = fp_apply_profile;
	ret = kobject_init_and_add(&pc_subsystems[PC_SUBSYS_FRAMEPULSE].kobj,
				   &fp_ktype, pc_root_kobj, "%s",
				   pc_subsystems[PC_SUBSYS_FRAMEPULSE].name);
	if (!ret)
		pc_subsystems[PC_SUBSYS_FRAMEPULSE].registered = true;
	return ret;
}

void framepulse_exit(void)
{
	if (pc_subsystems[PC_SUBSYS_FRAMEPULSE].registered) {
		kobject_put(&pc_subsystems[PC_SUBSYS_FRAMEPULSE].kobj);
		pc_subsystems[PC_SUBSYS_FRAMEPULSE].registered = false;
	}
}
