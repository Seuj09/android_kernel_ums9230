/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MemPulse (v0.8.0): MGLRU working-set TTL (with PulseLink touch-scroll boost),
 * swappiness bias (wired to both MGLRU and classic LRU), ZRAM compression
 * preference, post-badness foreground-chain OOM protection, CompactGuard
 * (interaction- and thermal-gated proactive compaction), SwapFlow (task-aware
 * ZRAM swap-in readahead for fast app switching), and SlabShield (multitasking
 * VFS dentry/inode cache preservation).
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
#include <linux/cred.h>
#include <linux/sched/signal.h>
#include "pulsecore_internal.h"

/* MGLRU doc: default 0 lets Android lmkd manage pressure; > 3000 ms risks OOMs. */
#define MP_MGLRU_TTL_MAX_MS	5000U
#define MP_TOUCH_TTL_CAP_MS	3000U
#define MP_FG_COMM_LEN		TASK_COMM_LEN
#define MP_SWAP_CLUSTER_MAX	4U	/* max 16 pages = 64 KiB swap-in */
#define MP_ANDROID_APP_UID_MIN	10000U	/* AID_APP_START: exclude root/shell tools */

static atomic_t mp_enabled		= ATOMIC_INIT(1);
static int swappiness_bias;
static unsigned int mglru_min_ttl_ms;
static unsigned int touch_ttl_boost_ms;
static unsigned int fg_chain_depth	= 3;
static unsigned int compact_gate	= 1;
static unsigned int swapflow_enabled	= 1;
static unsigned int fg_swap_cluster	= 2;	/* 4 pages = 16 KiB */
static unsigned int slabshield_enabled	= 1;

static DEFINE_MUTEX(mp_zram_lock);
static char zram_comp_algo[16]		= "lz4kd";

/* Deduplicated foreground-chain ring buffer (lock-free cmpxchg guard). */
static atomic_t fg_chain_busy		= ATOMIC_INIT(0);
static atomic_t fg_last_hash		= ATOMIC_INIT(0);
static char fg_chain[MP_FG_CHAIN_MAX][MP_FG_COMM_LEN];
static unsigned int fg_chain_pos;

static inline u32 mp_comm_hash(const char *s)
{
	u32 h = 2166136261U;
	int i;

	for (i = 0; i < MP_FG_COMM_LEN - 1 && s[i]; i++) {
		h ^= (u8)s[i];
		h *= 16777619U;
	}
	return h ? h : 1U;
}

static DEFINE_PER_CPU(unsigned long, mp_oom_protections);
static DEFINE_PER_CPU(unsigned long, mp_compact_deferred);
static DEFINE_PER_CPU(unsigned long, mp_swap_fg_boosted);
static DEFINE_PER_CPU(unsigned long, mp_swap_bg_clamped);
static DEFINE_PER_CPU(unsigned long, mp_slab_shielded);
static DEFINE_PER_CPU(unsigned long, mp_fg_switches);

static void mp_apply_profile(const struct pc_profile_data *cfg)
{
	WRITE_ONCE(swappiness_bias, cfg->mp_swappiness_bias);
	WRITE_ONCE(mglru_min_ttl_ms, cfg->mp_mglru_min_ttl_ms);
	WRITE_ONCE(touch_ttl_boost_ms, cfg->mp_touch_ttl_boost_ms);
	WRITE_ONCE(fg_chain_depth,
		   min_t(unsigned int, cfg->mp_fg_chain_depth, MP_FG_CHAIN_MAX));
	WRITE_ONCE(fg_swap_cluster,
		   min_t(unsigned int, cfg->mp_fg_swap_cluster,
			 MP_SWAP_CLUSTER_MAX));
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

static inline const char *mp_task_group_comm(struct task_struct *task)
{
	return (task && task->group_leader) ?
		task->group_leader->comm : (task ? task->comm : NULL);
}

bool mp_task_group_in_fg_chain(struct task_struct *task)
{
	return mp_task_in_fg_chain(mp_task_group_comm(task));
}

/*
 * Record a foreground Android app's group-leader comm into the deduplicated
 * fg_chain. Filters out UID < 10000 shell/system helpers so cat/bash/sh never
 * evict real foreground apps. Completely lock-free (safe inside rq->lock).
 */
void pulsecore_mempulse_note_fg_task(struct task_struct *task)
{
	const char *comm;
	unsigned int pos;
	u32 h;
	int i;

	if (!pc_running() || !atomic_read(&mp_enabled) || !task)
		return;
	if (!READ_ONCE(fg_chain_depth))
		return;
	if (__kuid_val(task_uid(task)) < MP_ANDROID_APP_UID_MIN)
		return;

	comm = mp_task_group_comm(task);
	if (!comm || !comm[0])
		return;

	/* Race-free fast-path hash filter (no unlocked string read of fg_chain). */
	h = mp_comm_hash(comm);
	if ((u32)atomic_read(&fg_last_hash) == h)
		return;

	if (atomic_cmpxchg_acquire(&fg_chain_busy, 0, 1) != 0)
		return;

	/* Deduplicate across the active chain. */
	for (i = 0; i < MP_FG_CHAIN_MAX; i++) {
		if (fg_chain[i][0] &&
		    !strncmp(fg_chain[i], comm, MP_FG_COMM_LEN - 1)) {
			atomic_set(&fg_last_hash, (int)h);
			goto out_release;
		}
	}

	pos = READ_ONCE(fg_chain_pos);
	strlcpy(fg_chain[pos], comm, MP_FG_COMM_LEN);
	smp_wmb();
	WRITE_ONCE(fg_chain_pos, (pos + 1) % MP_FG_CHAIN_MAX);
	atomic_set(&fg_last_hash, (int)h);
	raw_cpu_inc(mp_fg_switches);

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

	if (!prot && (mp_task_group_in_fg_chain(task) ||
		      pulsecore_is_audio_thread(task)))
		prot = true;

	if (prot)
		raw_cpu_inc(mp_oom_protections);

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

/*
 * SwapFlow: task-aware ZRAM swap-in readahead cluster sizing (mm/swap_state.c).
 * - Foreground, recent multitasking-chain, launching, or BinderPulse tasks get
 *   batched swap-in (fg_swap_cluster, e.g. 4-8 pages/fault) for snappy app
 *   resumes even when vm.page-cluster=0.
 * - Background tasks get clamped to 0 (single-page fault) under interaction or
 *   memory pressure so ZRAM decompression and RAM stay dedicated to active apps.
 */
unsigned int pulsecore_mempulse_swap_cluster(struct task_struct *task,
					     unsigned int base_cluster)
{
	bool is_fg = false;
	bool is_bg = false;

	if (!pc_running() || !atomic_read(&mp_enabled) ||
	    !READ_ONCE(swapflow_enabled) || !task)
		return base_cluster;

	if (task->flags & (PF_KTHREAD | PF_KSWAPD | PF_MEMALLOC | PF_EXITING))
		return base_cluster;

	if (pulsecore_binderpulse_is_boosted(task) ||
	    pulsecore_is_audio_thread(task) ||
	    mp_task_group_in_fg_chain(task)) {
		is_fg = true;
	} else if (task->policy == SCHED_BATCH || task->policy == SCHED_IDLE ||
		   task_nice(task) >= 5) {
		is_bg = true;
	} else if (likely(task->signal)) {
		short adj = READ_ONCE(task->signal->oom_score_adj);

		if (adj <= 100)
			is_fg = true;
		else if (adj > 200)
			is_bg = true;
	}

	if (is_fg && !pulsecore_guard_is_degraded()) {
		unsigned int target = min_t(unsigned int,
					    READ_ONCE(fg_swap_cluster),
					    MP_SWAP_CLUSTER_MAX);

		if ((pulsecore_guard_boost_scale() < PC_FP_ONE ||
		     pulsecore_memsched_pressure() >= 512) && target > 1)
			target = 1;
		if (target > base_cluster) {
			raw_cpu_inc(mp_swap_fg_boosted);
			return target;
		}
		return base_cluster;
	}

	if (is_bg && base_cluster > 0 &&
	    (pulsecore_framepulse_boost_active() ||
	     pulsecore_memsched_pressure() >= 128 ||
	     pulsecore_profile() == PC_PROFILE_BATTERY)) {
		raw_cpu_inc(mp_swap_bg_clamped);
		return 0;
	}

	return base_cluster;
}
EXPORT_SYMBOL_GPL(pulsecore_mempulse_swap_cluster);

/*
 * SlabShield: multitasking VFS dentry/inode cache preservation (mm/vmscan.c).
 * Only called for I/O-backed shrinkers (shrinker->seeks > 0). Never interferes
 * with emergency reclaim (priority < 6) or PulseGuard degraded mode so OOM
 * safety is untouched; halves gentle background slab eviction during active
 * touch/launch or mild pressure so recent apps keep hot file metadata in RAM.
 */
unsigned long long pulsecore_mempulse_scale_slab_scan(unsigned long long delta,
						      int priority)
{
	if (!pc_running() || !atomic_read(&mp_enabled) ||
	    !READ_ONCE(slabshield_enabled) || delta <= 1 || priority < 6)
		return delta;

	if (pulsecore_guard_boost_scale() < PC_FP_ONE)
		return delta;

	if (pulsecore_framepulse_boost_active() ||
	    pulsecore_memsched_pressure() < 512) {
		raw_cpu_inc(mp_slab_shielded);
		return max_t(unsigned long long, delta >> 1, 1ULL);
	}

	return delta;
}
EXPORT_SYMBOL_GPL(pulsecore_mempulse_scale_slab_scan);

int mp_telemetry_snprint(char *buf, size_t size)
{
	unsigned long oom_prot = 0, cdef = 0, sw_fg = 0, sw_bg = 0;
	unsigned long slab = 0, switches = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		oom_prot += per_cpu(mp_oom_protections, cpu);
		cdef += per_cpu(mp_compact_deferred, cpu);
		sw_fg += per_cpu(mp_swap_fg_boosted, cpu);
		sw_bg += per_cpu(mp_swap_bg_clamped, cpu);
		slab += per_cpu(mp_slab_shielded, cpu);
		switches += per_cpu(mp_fg_switches, cpu);
	}

	return scnprintf(buf, size,
			 "mp_enabled=%d\nmp_mglru_ttl_ms=%u\nmp_swappiness=%d\nmp_oom_protections=%lu\nmp_compact_deferred=%lu\nmp_swap_fg=%lu\nmp_swap_bg=%lu\nmp_slab_shielded=%lu\nmp_fg_switches=%lu\n",
			 atomic_read(&mp_enabled),
			 pulsecore_mempulse_mglru_ttl_ms(READ_ONCE(mglru_min_ttl_ms)),
			 pulsecore_mempulse_effective_swappiness(vm_swappiness),
			 oom_prot, cdef, sw_fg, sw_bg, slab, switches);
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
MP_UINT_RW(swapflow_enabled, swapflow_enabled, 1)
MP_UINT_RW(fg_swap_cluster, fg_swap_cluster, MP_SWAP_CLUSTER_MAX)
MP_UINT_RW(slabshield_enabled, slabshield_enabled, 1)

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
	unsigned long oom_prot = 0, cdef = 0, sw_fg = 0, sw_bg = 0;
	unsigned long slab = 0, switches = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		oom_prot += per_cpu(mp_oom_protections, cpu);
		cdef += per_cpu(mp_compact_deferred, cpu);
		sw_fg += per_cpu(mp_swap_fg_boosted, cpu);
		sw_bg += per_cpu(mp_swap_bg_clamped, cpu);
		slab += per_cpu(mp_slab_shielded, cpu);
		switches += per_cpu(mp_fg_switches, cpu);
	}

	return scnprintf(buf, PAGE_SIZE,
			 "ram_mb=%lu effective_swappiness=%d mglru_ttl_ms=%u touch_boost_ms=%u fg_chain_depth=%u fg_swap_cluster=%u oom_protections=%lu compact_deferred=%lu swap_fg=%lu swap_bg=%lu slab_shielded=%lu fg_switches=%lu\n",
			 ram_mb,
			 pulsecore_mempulse_effective_swappiness(vm_swappiness),
			 READ_ONCE(mglru_min_ttl_ms),
			 READ_ONCE(touch_ttl_boost_ms),
			 READ_ONCE(fg_chain_depth),
			 READ_ONCE(fg_swap_cluster),
			 oom_prot, cdef, sw_fg, sw_bg, slab, switches);
}
static struct kobj_attribute mp_attr_stats = __ATTR_RO(stats);

static struct attribute *mp_attrs[] = {
	&mp_attr_enabled.attr,
	&mp_attr_swappiness_bias.attr,
	&mp_attr_mglru_min_ttl_ms.attr,
	&mp_attr_touch_ttl_boost_ms.attr,
	&mp_attr_fg_chain_depth.attr,
	&mp_attr_compact_gate.attr,
	&mp_attr_swapflow_enabled.attr,
	&mp_attr_fg_swap_cluster.attr,
	&mp_attr_slabshield_enabled.attr,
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
