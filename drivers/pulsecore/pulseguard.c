/* SPDX-License-Identifier: GPL-2.0 */
/*
 * PulseGuard (v1.2.0): self-healing stability supervisor & panic blackbox.
 *
 * Computes a lock-free stability health score (0..100) lazily from ThermFlow
 * DualTherm headroom, MemSched TruePSI memory pressure, and recent OOM events:
 *   NORMAL   (>= 70): 100% boost scale (1024)
 *   GUARDED  (35..69, exit >= 74): 50% boost scale (512)
 *   DEGRADED (< 35, exit >= 45):    0% boost scale (0) — sheds all boosts and
 *                                   maximizes kswapd reclaim discount.
 *
 * Also registers a zero-allocation panic_notifier_list flight recorder so any
 * kernel panic dumps a 1-line PulseCore telemetry summary into dmesg/ramoops.
 */
#define pr_fmt(fmt) "pulseguard: " fmt

#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/jiffies.h>
#include <linux/atomic.h>
#include <linux/sysfs.h>
#include <linux/ratelimit.h>
#include "pulsecore_internal.h"

enum pg_state {
	PG_STATE_NORMAL = 0,
	PG_STATE_GUARDED,
	PG_STATE_DEGRADED,
	PG_STATE_MAX,
};

static const char * const pg_state_names[PG_STATE_MAX] = {
	"normal", "guarded", "degraded",
};

static atomic_t pg_enabled		= ATOMIC_INIT(1);
static atomic_t pg_state		= ATOMIC_INIT(PG_STATE_NORMAL);
static atomic_t pg_last_score		= ATOMIC_INIT(100);
static atomic_t pg_guard_trips		= ATOMIC_INIT(0);
static atomic_t pg_oom_total		= ATOMIC_INIT(0);
static atomic_t pg_oom_recent		= ATOMIC_INIT(0);
static atomic_long_t pg_oom_decay_jiffies = ATOMIC_LONG_INIT(0);

static unsigned int pg_guarded_thresh	= 70;
static unsigned int pg_degraded_thresh	= 35;

static int pg_oom_penalty_now(void)
{
	int recent = atomic_read(&pg_oom_recent);
	unsigned long now, last, step = 10 * HZ;

	if (recent <= 0)
		return 0;

	now = jiffies;
	last = (unsigned long)atomic_long_read(&pg_oom_decay_jiffies);
	if (time_after_eq(now, last + step)) {
		unsigned int dec = (unsigned int)min_t(unsigned long,
						       (now - last) / step, 4UL);

		if (dec && atomic_long_cmpxchg(&pg_oom_decay_jiffies, (long)last,
					       (long)(last + dec * step)) == (long)last) {
			int old, next;

			do {
				old = atomic_read(&pg_oom_recent);
				next = (old > (int)dec) ? (old - (int)dec) : 0;
			} while (atomic_cmpxchg(&pg_oom_recent, old, next) != old);
			recent = next;
		}
	}

	return min(recent * 20, 40);
}

void pulsecore_guard_note_oom(void)
{
	int old, next;

	atomic_inc(&pg_oom_total);
	atomic_long_set(&pg_oom_decay_jiffies, (long)jiffies);
	do {
		old = atomic_read(&pg_oom_recent);
		if (old >= 4)
			break;
		next = old + 1;
	} while (atomic_cmpxchg(&pg_oom_recent, old, next) != old);
}
EXPORT_SYMBOL_GPL(pulsecore_guard_note_oom);

static int pg_evaluate_locked_free(void)
{
	unsigned int headroom = pulsecore_thermflow_headroom();
	int pressure = pulsecore_memsched_pressure();
	int therm_pen = (int)(((PC_FP_ONE - min(headroom, PC_FP_ONE)) * 50U) >> 10);
	int pres_pen = (int)((clamp(pressure, 0, (int)PC_FP_ONE) * 25) >> 10);
	int oom_pen = pg_oom_penalty_now();
	int score = clamp(100 - therm_pen - pres_pen - oom_pen, 0, 100);
	int prev = atomic_read(&pg_state);
	int next = prev;
	int deg_th = (int)READ_ONCE(pg_degraded_thresh);
	int grd_th = (int)READ_ONCE(pg_guarded_thresh);

	atomic_set(&pg_last_score, score);

	if (score < deg_th) {
		next = PG_STATE_DEGRADED;
	} else if (prev == PG_STATE_DEGRADED) {
		if (score >= deg_th + 10)
			next = (score < grd_th) ? PG_STATE_GUARDED : PG_STATE_NORMAL;
	} else if (score < grd_th) {
		next = PG_STATE_GUARDED;
	} else if (prev == PG_STATE_GUARDED) {
		/*
		 * Exit hysteresis of +4 (score >= 74) guarantees recovery from
		 * GUARDED whenever thermal headroom & OOM are clean, even if
		 * memory pressure momentarily hits its 25-point cap (100-25=75).
		 */
		if (score >= grd_th + 4)
			next = PG_STATE_NORMAL;
	} else {
		next = PG_STATE_NORMAL;
	}

	if (next != prev && atomic_cmpxchg(&pg_state, prev, next) == prev) {
		if (next == PG_STATE_DEGRADED) {
			atomic_inc(&pg_guard_trips);
			pr_warn_ratelimited("degraded (health=%d headroom=%u pressure=%d oom=%d), shedding boosts\n",
					    score, headroom, pressure,
					    atomic_read(&pg_oom_recent));
		} else if (prev == PG_STATE_DEGRADED) {
			pr_info_ratelimited("recovered to %s (health=%d)\n",
					    pg_state_names[next], score);
		}
	}

	return next;
}

unsigned int pulsecore_guard_boost_scale(void)
{
	int st;

	if (!pc_running() || !atomic_read(&pg_enabled))
		return PC_FP_ONE;

	st = pg_evaluate_locked_free();
	if (st == PG_STATE_DEGRADED)
		return 0;
	if (st == PG_STATE_GUARDED)
		return PC_FP_ONE / 2;
	return PC_FP_ONE;
}
EXPORT_SYMBOL_GPL(pulsecore_guard_boost_scale);

bool pulsecore_guard_is_degraded(void)
{
	if (!pc_running() || !atomic_read(&pg_enabled))
		return false;
	return pg_evaluate_locked_free() == PG_STATE_DEGRADED;
}
EXPORT_SYMBOL_GPL(pulsecore_guard_is_degraded);

/* Zero-allocation flight recorder: logs PulseCore state into dmesg/ramoops on panic. */
static int pg_panic_cb(struct notifier_block *nb, unsigned long action, void *data)
{
	int st = atomic_read(&pg_state);

	if (st < 0 || st >= PG_STATE_MAX)
		st = PG_STATE_NORMAL;

	pr_emerg("PulseCore %s blackbox: enabled=%d profile=%s guard=%s health=%d trips=%d headroom=%u pressure=%d oom=%d launch=%d boost=%d\n",
		 PULSECORE_VERSION,
		 pc_running() ? 1 : 0,
		 pulsecore_profile_name(pulsecore_profile()),
		 pg_state_names[st],
		 atomic_read(&pg_last_score),
		 atomic_read(&pg_guard_trips),
		 pulsecore_thermflow_headroom(),
		 pulsecore_memsched_pressure(),
		 atomic_read(&pg_oom_total),
		 pulsecore_framepulse_launch_active() ? 1 : 0,
		 pulsecore_framepulse_boost_active() ? 1 : 0);
	return NOTIFY_DONE;
}

static struct notifier_block pg_panic_nb = {
	.notifier_call = pg_panic_cb,
};
static bool pg_panic_registered;

int pg_telemetry_snprint(char *buf, size_t size)
{
	int st = pg_evaluate_locked_free();

	if (st < 0 || st >= PG_STATE_MAX)
		st = PG_STATE_NORMAL;

	return scnprintf(buf, size,
			 "pg_enabled=%d\npg_state=%s\npg_health=%d\npg_trips=%d\npg_oom_total=%d\npg_oom_recent=%d\n",
			 atomic_read(&pg_enabled),
			 pg_state_names[st],
			 atomic_read(&pg_last_score),
			 atomic_read(&pg_guard_trips),
			 atomic_read(&pg_oom_total),
			 atomic_read(&pg_oom_recent));
}

static ssize_t enabled_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&pg_enabled));
}
static ssize_t enabled_store(struct kobject *k, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	bool v;

	if (kstrtobool(buf, &v))
		return -EINVAL;
	atomic_set(&pg_enabled, v ? 1 : 0);
	return count;
}
static struct kobj_attribute pg_attr_enabled =
	__ATTR(enabled, 0644, enabled_show, enabled_store);

static ssize_t health_score_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	pg_evaluate_locked_free();
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&pg_last_score));
}
static struct kobj_attribute pg_attr_health = __ATTR_RO(health_score);

static ssize_t state_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	int st = pg_evaluate_locked_free();

	if (st < 0 || st >= PG_STATE_MAX)
		st = PG_STATE_NORMAL;
	return scnprintf(buf, PAGE_SIZE, "%s\n", pg_state_names[st]);
}
static struct kobj_attribute pg_attr_state = __ATTR_RO(state);

static ssize_t stats_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	int st = pg_evaluate_locked_free();

	if (st < 0 || st >= PG_STATE_MAX)
		st = PG_STATE_NORMAL;
	return scnprintf(buf, PAGE_SIZE,
			 "state=%s health=%d scale=%u trips=%d oom_total=%d oom_recent=%d\n",
			 pg_state_names[st],
			 atomic_read(&pg_last_score),
			 pulsecore_guard_boost_scale(),
			 atomic_read(&pg_guard_trips),
			 atomic_read(&pg_oom_total),
			 atomic_read(&pg_oom_recent));
}
static struct kobj_attribute pg_attr_stats = __ATTR_RO(stats);

static struct attribute *pg_attrs[] = {
	&pg_attr_enabled.attr,
	&pg_attr_health.attr,
	&pg_attr_state.attr,
	&pg_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pg);

static struct kobj_type pg_ktype = {
	.sysfs_ops	= &kobj_sysfs_ops,
	.release	= pc_static_kobj_release,
	.default_groups = pg_groups,
};

int __init pulseguard_init(void)
{
	int ret;

	atomic_long_set(&pg_oom_decay_jiffies, (long)jiffies);
	ret = kobject_init_and_add(&pc_subsystems[PC_SUBSYS_PULSEGUARD].kobj,
				   &pg_ktype, pc_root_kobj, "%s",
				   pc_subsystems[PC_SUBSYS_PULSEGUARD].name);
	if (ret)
		return ret;

	pc_subsystems[PC_SUBSYS_PULSEGUARD].registered = true;
	if (!atomic_notifier_chain_register(&panic_notifier_list, &pg_panic_nb))
		pg_panic_registered = true;
	return 0;
}

void pulseguard_exit(void)
{
	if (pg_panic_registered) {
		atomic_notifier_chain_unregister(&panic_notifier_list, &pg_panic_nb);
		pg_panic_registered = false;
	}
	if (pc_subsystems[PC_SUBSYS_PULSEGUARD].registered) {
		kobject_put(&pc_subsystems[PC_SUBSYS_PULSEGUARD].kobj);
		pc_subsystems[PC_SUBSYS_PULSEGUARD].registered = false;
	}
}
