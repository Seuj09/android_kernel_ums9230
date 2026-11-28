/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MemPulse (v0.7.0): MGLRU working-set TTL (with PulseLink touch-scroll boost),
 * swappiness bias (wired to both MGLRU and classic LRU), ZRAM compression
 * preference, post-badness foreground-chain OOM protection, and CompactGuard
 * (interaction- and thermal-gated Linux 5.9+ proactive compaction).
 */
#define pr_fmt(fmt) "mempulse: " fmt

#include <linux/module.h>
#include <linux/mm.h>
#include <linux/swap.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>
#include <linux/string.h>
#include <linux/percpu.h>
#include <linux/sched/signal.h>
#include "pulsecore_internal.h"

/* MGLRU doc: 1000-2500 ms kills thrash jank; > 3000 ms risks early OOMs. */
#define MP_MGLRU_TTL_MAX_MS	5000U
#define MP_TOUCH_TTL_CAP_MS	3000U
#define MP_FG_COMM_LEN		TASK_COMM_LEN

static atomic_t mp_enabled		= ATOMIC_INIT(1);
static int swappiness_bias;
static unsigned int mglru_min_ttl_ms	= 1500;
static unsigned int touch_ttl_boost_ms	= 500;
static unsigned int fg_chain_depth	= 3;
static unsigned int compact_gate	= 1;

static DEFINE_MUTEX(mp_zram_lock);
static char zram_comp_algo[16]		= "lz4kd";

/* Deduplicated foreground-chain ring buffer (lock-free cmpxchg guard). */
static atomic_t fg_chain_busy		= ATOMIC_INIT(0);
static char fg_chain[MP_FG_CHAIN_MAX][MP_FG_COMM_LEN];
static unsigned int fg_chain_pos;

static DEFINE_PER_CPU(unsigned long, mp_oom_protections);
static DEFINE_PER_CPU(unsigned long, mp_compact_deferred);

static void mp_apply_profile(const struct pc_profile_data *cfg)
{
	WRITE_ONCE(swappiness_bias, cfg->mp_swappiness_bias);
	WRITE_ONCE(mglru_min_ttl_ms, cfg->mp_mglru_min_ttl_ms);
	WRITE_ONCE(touch_ttl_boost_ms, cfg->mp_touch_ttl_boost_ms);
	WRITE_ONCE(fg_chain_depth,
		   min_t(unsigned int, cfg->mp_fg_chain_depth, MP_FG_CHAIN_MAX));
	if (cfg->mp_zram_comp) {
		mutex_lock(&mp_zram_lock);
		strlcpy(zram_comp_algo, cfg->mp_zram_comp, sizeof(zram_comp_algo));
		mutex_unlock(&mp_zram_lock);
	}
}

bool mp_task_in_fg_chain(const char *comm)
{
	unsigned int depth = READ_ONCE(fg_chain_depth);
	unsigned int pos, i;
	bool found = false;

	if (!comm || !comm[0] || !depth)
		return false;

	if (depth > MP_FG_CHAIN_MAX)
		depth = MP_FG_CHAIN_MAX;

	if (atomic_cmpxchg_acquire(&fg_chain_busy, 0, 1) != 0)
		return false;

	pos = READ_ONCE(fg_chain_pos);
	for (i = 0; i < depth; i++) {
		unsigned int idx = (pos + MP_FG_CHAIN_MAX - 1 - i) %
				   MP_FG_CHAIN_MAX;

		if (fg_chain[idx][0] &&
		    !strncmp(fg_chain[idx], comm, MP_FG_COMM_LEN - 1)) {
			found = true;
			break;
		}
	}
	atomic_set_release(&fg_chain_busy, 0);
	return found;
}

/*
 * Record a foreground task's comm into the deduplicated fg chain.
 * Completely lock-free (no spinlocks / IRQ-flag ops inside scheduler rq->lock).
 */
void pulsecore_mempulse_note_fg_task(struct task_struct *task)
{
	unsigned int last, pos;
	int i;

	if (!pc_running() || !atomic_read(&mp_enabled) || !task)
		return;
	if (!READ_ONCE(fg_chain_depth))
		return;

	/* Fast lock-free check against the most recent entry. */
	last = (READ_ONCE(fg_chain_pos) + MP_FG_CHAIN_MAX - 1) % MP_FG_CHAIN_MAX;
	if (fg_chain[last][0] &&
	    !strncmp(fg_chain[last], task->comm, MP_FG_COMM_LEN - 1))
		return;

	if (atomic_cmpxchg_acquire(&fg_chain_busy, 0, 1) != 0)
		return;

	/* Deduplicate across the active chain. */
	for (i = 0; i < MP_FG_CHAIN_MAX; i++) {
		if (fg_chain[i][0] &&
		    !strncmp(fg_chain[i], task->comm, MP_FG_COMM_LEN - 1))
			goto out_release;
	}

	pos = READ_ONCE(fg_chain_pos);
	strlcpy(fg_chain[pos], task->comm, MP_FG_COMM_LEN);
	smp_wmb();
	WRITE_ONCE(fg_chain_pos, (pos + 1) % MP_FG_CHAIN_MAX);

out_release:
	atomic_set_release(&fg_chain_busy, 0);
}
EXPORT_SYMBOL_GPL(pulsecore_mempulse_note_fg_task);

/*
 * Wired into MGLRU lru_gen_age_node() in mm/vmscan.c.
 * PulseLink: temporarily boosts working-set TTL while FramePulse touch/scroll
 * window is active (capped <= MP_TOUCH_TTL_CAP_MS) to prevent mid-scroll jank.
 */
unsigned int pulsecore_mempulse_mglru_ttl_ms(unsigned int fallback_ms)
{
	unsigned int ttl;

	if (!pc_running() || !atomic_read(&mp_enabled))
		return fallback_ms;

	ttl = READ_ONCE(mglru_min_ttl_ms);
	if (pulsecore_framepulse_boost_active()) {
		unsigned int extra = READ_ONCE(touch_ttl_boost_ms);

		if (extra && ttl < MP_TOUCH_TTL_CAP_MS)
			ttl = min(ttl + extra, MP_TOUCH_TTL_CAP_MS);
	}
	return ttl;
}
EXPORT_SYMBOL_GPL(pulsecore_mempulse_mglru_ttl_ms);

/*
 * Wired into both MGLRU get_swappiness() and classic get_scan_count().
 */
int pulsecore_mempulse_effective_swappiness(int base)
{
	int sw;

	if (!pc_running() || !atomic_read(&mp_enabled))
		return base;
	sw = base + READ_ONCE(swappiness_bias);
	return clamp(sw, 0, 200);
}
EXPORT_SYMBOL_GPL(pulsecore_mempulse_effective_swappiness);

/*
 * Wired into mm/oom_kill.c AFTER oom_badness() (runs in preemptible context).
 * Protects Android foreground/visible tasks (oom_score_adj <= 100) and
 * recently-active foreground-chain tasks from premature OOM selection.
 */
bool pulsecore_mempulse_task_is_protected(struct task_struct *task)
{
	bool prot = false;

	if (!pc_running() || !atomic_read(&mp_enabled) || !task)
		return false;

	if (task->signal) {
		short adj = READ_ONCE(task->signal->oom_score_adj);

		if (adj <= 100)
			prot = true;
	}

	if (!prot && mp_task_in_fg_chain(task->comm))
		prot = true;

	if (prot)
		raw_cpu_inc(mp_oom_protections);

	/* Notify PulseGuard that an OOM evaluation occurred so health adapts. */
	pulsecore_guard_note_oom();

	return prot;
}
EXPORT_SYMBOL_GPL(pulsecore_mempulse_task_is_protected);

/*
 * CompactGuard: gates Linux 5.9+ proactive compaction (mm/compaction.c) so
 * kcompactd yields during touch/scroll/app-launch bursts, thermal throttling
 * (< 50% ThermFlow headroom), or PulseGuard guarded/degraded states, and
 * resumes cleanly during quiet idle windows.
 */
bool pulsecore_mempulse_allow_proactive_compact(void)
{
	if (!pc_running() || !atomic_read(&mp_enabled) ||
	    !READ_ONCE(compact_gate))
		return true;

	if (pulsecore_framepulse_boost_active() ||
	    pulsecore_thermflow_headroom() < (PC_FP_ONE / 2) ||
	    pulsecore_guard_boost_scale() < PC_FP_ONE) {
		raw_cpu_inc(mp_compact_deferred);
		return false;
	}
	return true;
}
EXPORT_SYMBOL_GPL(pulsecore_mempulse_allow_proactive_compact);

int mp_telemetry_snprint(char *buf, size_t size)
{
	unsigned long oom_prot = 0, cdef = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		oom_prot += per_cpu(mp_oom_protections, cpu);
		cdef += per_cpu(mp_compact_deferred, cpu);
	}

	return scnprintf(buf, size,
			 "mp_enabled=%d\nmp_mglru_ttl_ms=%u\nmp_swappiness=%d\nmp_oom_protections=%lu\nmp_compact_deferred=%lu\n",
			 atomic_read(&mp_enabled),
			 pulsecore_mempulse_mglru_ttl_ms(READ_ONCE(mglru_min_ttl_ms)),
			 pulsecore_mempulse_effective_swappiness(vm_swappiness),
			 oom_prot, cdef);
}

static ssize_t enabled_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&mp_enabled));
}
static ssize_t enabled_store(struct kobject *k, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	bool v;

	if (kstrtobool(buf, &v))
		return -EINVAL;
	atomic_set(&mp_enabled, v ? 1 : 0);
	return count;
}
static struct kobj_attribute mp_attr_enabled =
	__ATTR(enabled, 0644, enabled_show, enabled_store);

#define MP_UINT_RW(_name, _var, _max)					\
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
static struct kobj_attribute mp_attr_##_name = __ATTR(_name, 0644,	\
		_name##_show, _name##_store);

static ssize_t swappiness_bias_show(struct kobject *k, struct kobj_attribute *a,
				    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(swappiness_bias));
}
static ssize_t swappiness_bias_store(struct kobject *k, struct kobj_attribute *a,
				     const char *buf, size_t count)
{
	int v;

	if (kstrtoint(buf, 0, &v) || v < -100 || v > 100)
		return -EINVAL;
	WRITE_ONCE(swappiness_bias, v);
	return count;
}
static struct kobj_attribute mp_attr_swappiness_bias =
	__ATTR(swappiness_bias, 0644, swappiness_bias_show, swappiness_bias_store);

MP_UINT_RW(mglru_min_ttl_ms, mglru_min_ttl_ms, MP_MGLRU_TTL_MAX_MS)
MP_UINT_RW(touch_ttl_boost_ms, touch_ttl_boost_ms, 2000)
MP_UINT_RW(fg_chain_depth, fg_chain_depth, MP_FG_CHAIN_MAX)
MP_UINT_RW(compact_gate, compact_gate, 1)

static ssize_t zram_comp_algo_show(struct kobject *k, struct kobj_attribute *a,
				   char *buf)
{
	ssize_t ret;

	mutex_lock(&mp_zram_lock);
	ret = scnprintf(buf, PAGE_SIZE, "%s\n", zram_comp_algo);
	mutex_unlock(&mp_zram_lock);
	return ret;
}
static ssize_t zram_comp_algo_store(struct kobject *k, struct kobj_attribute *a,
				    const char *buf, size_t count)
{
	static const char * const valid[] = {
		"lzo", "lzo-rle", "lz4", "lz4hc", "lz4k", "lz4kd", "zstd",
	};
	char tmp[16];
	int i;

	if (sscanf(buf, "%15s", tmp) != 1)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(valid); i++) {
		if (!strcmp(tmp, valid[i])) {
			mutex_lock(&mp_zram_lock);
			strlcpy(zram_comp_algo, tmp, sizeof(zram_comp_algo));
			mutex_unlock(&mp_zram_lock);
			return count;
		}
	}
	return -EINVAL;
}
static struct kobj_attribute mp_attr_zram_comp =
	__ATTR(zram_comp_algo, 0644, zram_comp_algo_show, zram_comp_algo_store);

static ssize_t fg_chain_show(struct kobject *k, struct kobj_attribute *a,
			     char *buf)
{
	unsigned int pos;
	ssize_t len = 0;
	int i;

	if (atomic_cmpxchg_acquire(&fg_chain_busy, 0, 1) == 0) {
		pos = READ_ONCE(fg_chain_pos);
		for (i = 0; i < MP_FG_CHAIN_MAX; i++) {
			unsigned int idx = (pos + MP_FG_CHAIN_MAX - 1 - i) %
					   MP_FG_CHAIN_MAX;
			if (fg_chain[idx][0])
				len += scnprintf(buf + len, PAGE_SIZE - len,
						 "%s%s", len ? " " : "",
						 fg_chain[idx]);
		}
		atomic_set_release(&fg_chain_busy, 0);
	}
	len += scnprintf(buf + len, PAGE_SIZE - len, "\n");
	return len;
}
static struct kobj_attribute mp_attr_fg_chain = __ATTR_RO(fg_chain);

static ssize_t stats_show(struct kobject *k, struct kobj_attribute *a,
			  char *buf)
{
	unsigned long ram_mb = ((u64)pc_totalram_pages() << (PAGE_SHIFT - 10)) >> 10;
	unsigned long oom_prot = 0, cdef = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		oom_prot += per_cpu(mp_oom_protections, cpu);
		cdef += per_cpu(mp_compact_deferred, cpu);
	}

	return scnprintf(buf, PAGE_SIZE,
			 "ram_mb=%lu effective_swappiness=%d mglru_ttl_ms=%u touch_boost_ms=%u fg_chain_depth=%u oom_protections=%lu compact_deferred=%lu\n",
			 ram_mb,
			 pulsecore_mempulse_effective_swappiness(vm_swappiness),
			 READ_ONCE(mglru_min_ttl_ms),
			 READ_ONCE(touch_ttl_boost_ms),
			 READ_ONCE(fg_chain_depth),
			 oom_prot, cdef);
}
static struct kobj_attribute mp_attr_stats = __ATTR_RO(stats);

static struct attribute *mp_attrs[] = {
	&mp_attr_enabled.attr,
	&mp_attr_swappiness_bias.attr,
	&mp_attr_mglru_min_ttl_ms.attr,
	&mp_attr_touch_ttl_boost_ms.attr,
	&mp_attr_fg_chain_depth.attr,
	&mp_attr_compact_gate.attr,
	&mp_attr_zram_comp.attr,
	&mp_attr_fg_chain.attr,
	&mp_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mp);

static struct kobj_type mp_ktype = {
	.sysfs_ops	= &kobj_sysfs_ops,
	.release	= pc_static_kobj_release,
	.default_groups = mp_groups,
};

int __init mempulse_init(void)
{
	int ret;

	pc_subsystems[PC_SUBSYS_MEMPULSE].apply_profile = mp_apply_profile;
	ret = kobject_init_and_add(&pc_subsystems[PC_SUBSYS_MEMPULSE].kobj,
				   &mp_ktype, pc_root_kobj, "%s",
				   pc_subsystems[PC_SUBSYS_MEMPULSE].name);
	if (!ret)
		pc_subsystems[PC_SUBSYS_MEMPULSE].registered = true;
	return ret;
}

void mempulse_exit(void)
{
	if (pc_subsystems[PC_SUBSYS_MEMPULSE].registered) {
		kobject_put(&pc_subsystems[PC_SUBSYS_MEMPULSE].kobj);
		pc_subsystems[PC_SUBSYS_MEMPULSE].registered = false;
	}
}
