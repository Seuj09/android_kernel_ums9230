/* SPDX-License-Identifier: GPL-2.0 */
/*
 * BinderPulse (v0.6.0): zero-allocation synchronous Binder IPC critical-path
 * accelerator.
 *
 * When a foreground task (oom_score_adj <= 100) or an already BinderPulse-
 * boosted thread dispatches a synchronous Binder RPC, the waking target worker
 * thread PID is stamped in a lock-free 8-slot ring buffer for a short window
 * (15-40 ms). While active, the target receives coordinated acceleration:
 *   - CASS big-core / fast-core placement via virtual uclamp.min
 *   - schedutil utilization floor while running on the CPU
 *   - MemSched transient-foreground protection (no penalty, preempt shield)
 *   - IOFlow foreground readahead priority
 *
 * All floors are automatically scaled by ThermFlow headroom x PulseGuard scale.
 */
#define pr_fmt(fmt) "binderpulse: " fmt

#include <linux/module.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/jiffies.h>
#include <linux/atomic.h>
#include <linux/sysfs.h>
#include <linux/percpu.h>
#include "pulsecore_internal.h"

#define BP_SLOTS		16U
#define BP_SLOT_MASK		(BP_SLOTS - 1U)

struct bp_slot {
	atomic_t pid;
	unsigned long until_jiffies;
};

static struct bp_slot bp_slots[BP_SLOTS];
static atomic_t bp_cursor		= ATOMIC_INIT(0);
static atomic_t bp_enabled		= ATOMIC_INIT(1);
static unsigned int bp_boost_ms		= 25;
static unsigned int bp_util_floor	= 256;
static unsigned int bp_cass_uclamp_min	= 520;

static DEFINE_PER_CPU(unsigned long, bp_stat_boosts);
static DEFINE_PER_CPU(unsigned long, bp_stat_cass_steers);
static DEFINE_PER_CPU(unsigned long, bp_stat_sugov_hits);

static void bp_apply_profile(const struct pc_profile_data *cfg)
{
	WRITE_ONCE(bp_boost_ms, cfg->bp_boost_ms);
	WRITE_ONCE(bp_util_floor, cfg->bp_util_floor);
	WRITE_ONCE(bp_cass_uclamp_min, cfg->bp_cass_uclamp_min);
}

static inline bool bp_pid_active(pid_t pid)
{
	unsigned long now = jiffies;
	unsigned int i;

	if (pid <= 0)
		return false;

	for (i = 0; i < BP_SLOTS; i++) {
		if (atomic_read(&bp_slots[i].pid) == pid &&
		    time_before(now, READ_ONCE(bp_slots[i].until_jiffies)))
			return true;
	}
	return false;
}

static inline unsigned int bp_effective_scale(unsigned int val)
{
	unsigned int headroom, gscale, eff;

	if (!val)
		return 0;
	gscale = pulsecore_guard_boost_scale();
	if (!gscale)
		return 0;
	headroom = pulsecore_thermflow_headroom();
	eff = min(headroom, gscale);
	return (unsigned int)(((u64)val * eff) >> 10);
}

static inline bool bp_caller_is_interactive(struct task_struct *caller)
{
	if (!caller || (caller->flags & (PF_KTHREAD | PF_EXITING)))
		return false;
	if (caller->policy == SCHED_BATCH || caller->policy == SCHED_IDLE)
		return false;
	if (task_nice(caller) >= 5)
		return false;
	if (likely(caller->signal) &&
	    READ_ONCE(caller->signal->oom_score_adj) <= 100)
		return true;
	return bp_pid_active(caller->pid);
}

/*
 * Called from drivers/android/binder.c:binder_wakeup_thread_ilocked() under
 * proc->inner_lock (atomic spinlock context). 100% lock-free, O(8) scan.
 */
void pulsecore_binderpulse_on_sync(struct task_struct *caller,
				   struct task_struct *target)
{
	unsigned int ms, i, idx;
	unsigned long now, until;
	pid_t tpid;

	if (!pc_running() || !atomic_read(&bp_enabled) || !caller || !target)
		return;
	if (target->flags & (PF_KTHREAD | PF_EXITING))
		return;
	if (pulsecore_guard_is_degraded())
		return;
	if (!bp_caller_is_interactive(caller))
		return;

	ms = READ_ONCE(bp_boost_ms);
	if (!ms)
		return;

	tpid = target->pid;
	if (tpid <= 0)
		return;

	now = jiffies;
	until = now + msecs_to_jiffies(ms);

	/* Refresh existing slot or claim an expired slot before evicting live ones. */
	idx = BP_SLOTS;
	for (i = 0; i < BP_SLOTS; i++) {
		pid_t spid = atomic_read(&bp_slots[i].pid);

		if (spid == tpid) {
			WRITE_ONCE(bp_slots[i].until_jiffies, until);
			raw_cpu_inc(bp_stat_boosts);
			return;
		}
		if (idx == BP_SLOTS &&
		    (spid == 0 || !time_before(now, READ_ONCE(bp_slots[i].until_jiffies))))
			idx = i;
	}

	if (idx == BP_SLOTS)
		idx = (unsigned int)(atomic_inc_return(&bp_cursor) - 1) & BP_SLOT_MASK;

	/* Clear pid before updating expiry so concurrent readers never see a torn pair. */
	atomic_set(&bp_slots[idx].pid, 0);
	smp_wmb();
	WRITE_ONCE(bp_slots[idx].until_jiffies, until);
	smp_wmb();
	atomic_set(&bp_slots[idx].pid, tpid);
	raw_cpu_inc(bp_stat_boosts);
}
EXPORT_SYMBOL_GPL(pulsecore_binderpulse_on_sync);

bool pulsecore_binderpulse_is_boosted(struct task_struct *task)
{
	if (!pc_running() || !atomic_read(&bp_enabled) || !task)
		return false;
	return bp_pid_active(task->pid);
}
EXPORT_SYMBOL_GPL(pulsecore_binderpulse_is_boosted);

unsigned int pulsecore_binderpulse_util_floor(struct task_struct *task)
{
	unsigned int floor;

	if (!pulsecore_binderpulse_is_boosted(task))
		return 0;
	floor = bp_effective_scale(READ_ONCE(bp_util_floor));
	if (floor)
		raw_cpu_inc(bp_stat_sugov_hits);
	return floor;
}
EXPORT_SYMBOL_GPL(pulsecore_binderpulse_util_floor);

unsigned int pulsecore_binderpulse_cass_uclamp_min(struct task_struct *task)
{
	unsigned int uc;

	if (!pulsecore_binderpulse_is_boosted(task))
		return 0;
	uc = bp_effective_scale(READ_ONCE(bp_cass_uclamp_min));
	if (uc)
		raw_cpu_inc(bp_stat_cass_steers);
	return uc;
}
EXPORT_SYMBOL_GPL(pulsecore_binderpulse_cass_uclamp_min);

int bp_telemetry_snprint(char *buf, size_t size)
{
	unsigned long boosts = 0, steers = 0, hits = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		boosts += per_cpu(bp_stat_boosts, cpu);
		steers += per_cpu(bp_stat_cass_steers, cpu);
		hits += per_cpu(bp_stat_sugov_hits, cpu);
	}

	return scnprintf(buf, size,
			 "bp_enabled=%d\nbp_boosts=%lu\nbp_cass_steers=%lu\nbp_sugov_hits=%lu\n",
			 atomic_read(&bp_enabled), boosts, steers, hits);
}

static ssize_t enabled_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&bp_enabled));
}
static ssize_t enabled_store(struct kobject *k, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	bool v;

	if (kstrtobool(buf, &v))
		return -EINVAL;
	atomic_set(&bp_enabled, v ? 1 : 0);
	return count;
}
static struct kobj_attribute bp_attr_enabled =
	__ATTR(enabled, 0644, enabled_show, enabled_store);

#define BP_UINT_RW(_name, _var, _max)					\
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
static struct kobj_attribute bp_attr_##_name = __ATTR(_name, 0644,	\
		_name##_show, _name##_store);

BP_UINT_RW(boost_ms, bp_boost_ms, 200)
BP_UINT_RW(util_floor, bp_util_floor, 1024)
BP_UINT_RW(cass_uclamp_min, bp_cass_uclamp_min, 1024)

static ssize_t stats_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	unsigned long boosts = 0, steers = 0, hits = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		boosts += per_cpu(bp_stat_boosts, cpu);
		steers += per_cpu(bp_stat_cass_steers, cpu);
		hits += per_cpu(bp_stat_sugov_hits, cpu);
	}

	return scnprintf(buf, PAGE_SIZE,
			 "boost_ms=%u util_floor=%u eff_util=%u cass_uclamp=%u boosts=%lu cass_steers=%lu sugov_hits=%lu\n",
			 READ_ONCE(bp_boost_ms),
			 READ_ONCE(bp_util_floor),
			 bp_effective_scale(READ_ONCE(bp_util_floor)),
			 READ_ONCE(bp_cass_uclamp_min),
			 boosts, steers, hits);
}
static struct kobj_attribute bp_attr_stats = __ATTR_RO(stats);

static struct attribute *bp_attrs[] = {
	&bp_attr_enabled.attr,
	&bp_attr_boost_ms.attr,
	&bp_attr_util_floor.attr,
	&bp_attr_cass_uclamp_min.attr,
	&bp_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(bp);

static struct kobj_type bp_ktype = {
	.sysfs_ops	= &kobj_sysfs_ops,
	.release	= pc_static_kobj_release,
	.default_groups = bp_groups,
};

int __init binderpulse_init(void)
{
	unsigned int i;
	int ret;

	for (i = 0; i < BP_SLOTS; i++) {
		atomic_set(&bp_slots[i].pid, 0);
		WRITE_ONCE(bp_slots[i].until_jiffies, jiffies);
	}
	pc_subsystems[PC_SUBSYS_BINDERPULSE].apply_profile = bp_apply_profile;
	ret = kobject_init_and_add(&pc_subsystems[PC_SUBSYS_BINDERPULSE].kobj,
				   &bp_ktype, pc_root_kobj, "%s",
				   pc_subsystems[PC_SUBSYS_BINDERPULSE].name);
	if (!ret)
		pc_subsystems[PC_SUBSYS_BINDERPULSE].registered = true;
	return ret;
}

void binderpulse_exit(void)
{
	if (pc_subsystems[PC_SUBSYS_BINDERPULSE].registered) {
		kobject_put(&pc_subsystems[PC_SUBSYS_BINDERPULSE].kobj);
		pc_subsystems[PC_SUBSYS_BINDERPULSE].registered = false;
	}
}
