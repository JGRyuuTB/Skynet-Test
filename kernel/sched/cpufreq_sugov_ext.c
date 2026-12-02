// SPDX-License-Identifier: GPL-2.0
/*
 * CPUFreq governor: sugov_ext (Schedutil Extended)
 *
 * Based on schedutil (kernel/sched/cpufreq_schedutil.c) by Rafael J. Wysocki.
 * Extended with:
 *   - hispeed_freq / hispeed_load threshold to boost to a high freq on load
 *     spikes (similar to interactive governor).
 *   - Smooth up/down rate limiting with separate up_rate_limit_us and
 *     down_rate_limit_us tunables inherited from schedutil.
 *   - Anti-stutter hold (hold_if_busy) on single-CPU policies, like the
 *     in-tree schedutil. It is NOT used on shared policies (both miatoll
 *     clusters): sampling "no idle since last check" for every CPU on every
 *     update is almost always true there and kept frequencies from dropping.
 *   - Screen-off frequency ceiling: while the display is off the governor
 *     still scales with utilisation, but never above screen_off_max_freq
 *     (0 = automatic, about 1/3 of the policy range), bypassing hispeed and
 *     iowait boost. It used to pin policy->min, which made everything that
 *     runs before the panel wakes up (push delivery, notification posting,
 *     haptics, ambient/lockscreen wake) crawl at the lowest OPP.
 *   - Balanced-by-default tunables, including cluster-aware iowait boost
 *     (little ON, big OFF) to keep UI/gaming responsive without wasting
 *     power on expensive big-core boosts.
 *   - Per-policy tunables persistence across governor switches.
 *
 * Copyright (C) 2024, RTX Kernel Project
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cpufreq.h>
#include <linux/kthread.h>
#include <uapi/linux/sched/types.h>
#include <linux/slab.h>
#include <trace/events/power.h>
#include <linux/sched/sysctl.h>
#include "sched.h"

#if IS_ENABLED(CONFIG_DRM_MSM)
#include <linux/msm_drm_notify.h>
#define SUGOV_EXT_SCREEN_NOTIF_DRM 1
#elif IS_ENABLED(CONFIG_FB)
#include <linux/fb.h>
#define SUGOV_EXT_SCREEN_NOTIF_FB 1
#endif

#if defined(SUGOV_EXT_SCREEN_NOTIF_DRM) || defined(SUGOV_EXT_SCREEN_NOTIF_FB)
#define SUGOV_EXT_HAS_SCREEN_NOTIF 1
#endif

static inline bool use_pelt(void)
{
#ifdef CONFIG_SCHED_WALT
	return (!sysctl_sched_use_walt_cpu_util || walt_disabled);
#else
	return true;
#endif
}

#define SUGOV_EXT_KTHREAD_PRIORITY		50
#define SUGOV_EXT_DEFAULT_HISPEED_LOAD		80
#define SUGOV_EXT_DEFAULT_UP_RATE_LIMIT_US	1000
#define SUGOV_EXT_DEFAULT_DOWN_RATE_LIMIT_US	25000
#define SUGOV_EXT_DEFAULT_HISPEED_FREQ		1804800
#define SUGOV_EXT_BIG_CLUSTER_THRESHOLD_HZ	2000000
/* Automatic screen-off ceiling = policy->min + (max - min) / DIV */
#define SUGOV_EXT_SCREEN_OFF_AUTO_DIV		3

struct sugov_ext_tunables {
	struct gov_attr_set	attr_set;
	unsigned int		up_rate_limit_us;
	unsigned int		down_rate_limit_us;
	bool			iowait_boost_enable;
	unsigned int		hispeed_freq;
	unsigned int		hispeed_load;
	bool			screen_off_force_min;
	unsigned int		screen_off_max_freq;	/* kHz, 0 = auto */
};

struct sugov_ext_policy {
	struct cpufreq_policy	*policy;
	struct sugov_ext_tunables *tunables;
	struct list_head	 tunables_hook;

	raw_spinlock_t		update_lock;
	u64			last_freq_update_time;
	s64			min_rate_limit_ns;
	s64			up_rate_delay_ns;
	s64			down_rate_delay_ns;
	unsigned int		next_freq;
	unsigned int		cached_raw_freq;
	unsigned int		prev_cached_raw_freq;

	struct irq_work		irq_work;
	struct kthread_work	work;
	struct mutex		work_lock;
	struct kthread_worker	worker;
	struct task_struct	*thread;
	bool			work_in_progress;
	bool			need_freq_update;

	bool			screen_off;
#ifdef SUGOV_EXT_HAS_SCREEN_NOTIF
	struct notifier_block	screen_notif;
#endif
};

struct sugov_ext_cpu {
	struct update_util_data	update_util;
	struct sugov_ext_policy *sg_policy;
	unsigned int		cpu;

	bool			iowait_boost_pending;
	unsigned int		iowait_boost;
	unsigned int		iowait_boost_max;
	u64			last_update;

	struct sched_walt_cpu_load walt_load;

	unsigned long		util;
	unsigned long		max;
	unsigned int		flags;

#ifdef CONFIG_NO_HZ_COMMON
	unsigned long		saved_idle_calls;
#endif
};

static DEFINE_PER_CPU(struct sugov_ext_cpu, sugov_ext_cpu);

static bool sugov_ext_should_update_freq(struct sugov_ext_policy *sg_policy,
					 u64 time)
{
	s64 delta_ns;

	if (sg_policy->policy->fast_switch_enabled &&
	    !cpufreq_can_do_remote_dvfs(sg_policy->policy))
		return false;

	if (unlikely(sg_policy->need_freq_update)) {
		sg_policy->need_freq_update = false;
		sg_policy->next_freq = UINT_MAX;
		return true;
	}

	if (sg_policy->work_in_progress)
		return true;

	delta_ns = time - sg_policy->last_freq_update_time;
	return delta_ns >= sg_policy->min_rate_limit_ns;
}

static bool sugov_ext_up_down_rate_limit(struct sugov_ext_policy *sg_policy,
					 u64 time, unsigned int next_freq)
{
	s64 delta_ns = time - sg_policy->last_freq_update_time;

	if (sg_policy->next_freq == UINT_MAX)
		return false;

	if (next_freq > sg_policy->next_freq &&
	    delta_ns < sg_policy->up_rate_delay_ns)
		return true;

	if (next_freq < sg_policy->next_freq &&
	    delta_ns < sg_policy->down_rate_delay_ns)
		return true;

	return false;
}

/*
 * Highest frequency the policy may use while the display is off. A utilisation
 * driven target is clamped to this instead of being forced to policy->min, so
 * work that runs before the panel wakes up (notification delivery) is not
 * stuck at the lowest OPP, while idle CPUs still sit at policy->min.
 */
static unsigned int
sugov_ext_screen_off_cap(struct sugov_ext_policy *sg_policy)
{
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned int cap = sg_policy->tunables->screen_off_max_freq;

	if (!cap)
		cap = policy->min +
		      (policy->max - policy->min) / SUGOV_EXT_SCREEN_OFF_AUTO_DIV;

	return clamp(cap, policy->min, policy->max);
}

static unsigned int sugov_ext_get_next_freq(struct sugov_ext_policy *sg_policy,
					    unsigned long util, unsigned long max)
{
	struct cpufreq_policy *policy = sg_policy->policy;
	struct sugov_ext_tunables *tunables = sg_policy->tunables;
	unsigned int freq;
	unsigned int load;

	if (unlikely(!max))
		return policy->min;

	freq = arch_scale_freq_invariant() ?
		policy->cpuinfo.max_freq : policy->cur;

	freq = (freq + (freq >> 2)) * util / max;

	if (sg_policy->screen_off) {
		/* Scale with load, but stay under the screen-off ceiling. */
		freq = min(freq, sugov_ext_screen_off_cap(sg_policy));
	} else {
		load = 100 * util / max;
		if (tunables->hispeed_freq &&
		    load >= tunables->hispeed_load &&
		    freq < tunables->hispeed_freq) {
			freq = min(tunables->hispeed_freq, policy->max);
		}
	}

	if (freq == sg_policy->cached_raw_freq &&
	    sg_policy->next_freq != UINT_MAX)
		return sg_policy->next_freq;

	sg_policy->prev_cached_raw_freq = sg_policy->cached_raw_freq;
	sg_policy->cached_raw_freq = freq;
	return cpufreq_driver_resolve_freq(policy, freq);
}

static void sugov_ext_get_util(unsigned long *util, unsigned long *max, int cpu)
{
	struct sugov_ext_cpu *loadcpu = &per_cpu(sugov_ext_cpu, cpu);
	unsigned long cfs_max;

	cfs_max = arch_scale_cpu_capacity(NULL, cpu);
	*max    = cfs_max;
	*util   = min(boosted_cpu_util(cpu, &loadcpu->walt_load), cfs_max);
}

static void sugov_ext_set_iowait_boost(struct sugov_ext_cpu *sg_cpu, u64 time,
				       unsigned int flags)
{
	struct sugov_ext_policy *sg_policy = sg_cpu->sg_policy;

	if (sg_policy->screen_off)
		return;

	if (!sg_policy->tunables->iowait_boost_enable)
		return;

	if (flags & SCHED_CPUFREQ_IOWAIT) {
		if (sg_cpu->iowait_boost_pending)
			return;
		sg_cpu->iowait_boost_pending = true;
		if (sg_cpu->iowait_boost) {
			sg_cpu->iowait_boost <<= 1;
			if (sg_cpu->iowait_boost > sg_cpu->iowait_boost_max)
				sg_cpu->iowait_boost = sg_cpu->iowait_boost_max;
		} else {
			sg_cpu->iowait_boost =
				sg_cpu->sg_policy->policy->min;
		}
	} else if (sg_cpu->iowait_boost) {
		s64 delta_ns = time - sg_cpu->last_update;
		if (delta_ns > TICK_NSEC) {
			sg_cpu->iowait_boost = 0;
			sg_cpu->iowait_boost_pending = false;
		}
	}
}

static void sugov_ext_iowait_boost(struct sugov_ext_cpu *sg_cpu,
				   unsigned long *util, unsigned long *max)
{
	unsigned int boost_util, boost_max;

	if (!sg_cpu->iowait_boost)
		return;

	if (sg_cpu->iowait_boost_pending)
		sg_cpu->iowait_boost_pending = false;
	else {
		sg_cpu->iowait_boost >>= 1;
		if (sg_cpu->iowait_boost < sg_cpu->sg_policy->policy->min) {
			sg_cpu->iowait_boost = 0;
			return;
		}
	}

	boost_util = sg_cpu->iowait_boost;
	boost_max  = sg_cpu->iowait_boost_max;

	if (*util * boost_max < *max * boost_util) {
		*util = boost_util;
		*max  = boost_max;
	}
}

static void sugov_ext_update_commit(struct sugov_ext_policy *sg_policy, u64 time,
				    unsigned int next_freq)
{
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned int cpu;

	if (sg_policy->next_freq == next_freq)
		return;

	if (sugov_ext_up_down_rate_limit(sg_policy, time, next_freq)) {
		sg_policy->cached_raw_freq = sg_policy->prev_cached_raw_freq;
		return;
	}

	sg_policy->next_freq = next_freq;
	sg_policy->last_freq_update_time = time;

	if (policy->fast_switch_enabled) {
		next_freq = cpufreq_driver_fast_switch(policy, next_freq);
		if (!next_freq)
			return;
		policy->cur = next_freq;
		for_each_cpu(cpu, policy->cpus)
			trace_cpu_frequency(next_freq, cpu);
	} else {
		if (use_pelt())
			sg_policy->work_in_progress = true;
		irq_work_queue(&sg_policy->irq_work);
	}
}

#ifdef CONFIG_NO_HZ_COMMON
static bool sugov_ext_cpu_is_busy(struct sugov_ext_cpu *sg_cpu)
{
	unsigned long idle_calls = tick_nohz_get_idle_calls_cpu(sg_cpu->cpu);
	bool ret = idle_calls == sg_cpu->saved_idle_calls;

	sg_cpu->saved_idle_calls = idle_calls;
	return ret;
}
#else
static inline bool sugov_ext_cpu_is_busy(struct sugov_ext_cpu *sg_cpu)
{
	return false;
}
#endif

static unsigned int sugov_ext_hold_if_busy(struct sugov_ext_policy *sg_policy,
					   bool busy, unsigned int next_f)
{
	if (busy && next_f < sg_policy->next_freq &&
	    sg_policy->next_freq != UINT_MAX) {
		sg_policy->cached_raw_freq = sg_policy->prev_cached_raw_freq;
		return sg_policy->next_freq;
	}
	return next_f;
}

#ifdef SUGOV_EXT_HAS_SCREEN_NOTIF
static int sugov_ext_screen_cb(struct notifier_block *nb,
			       unsigned long action, void *data)
{
	struct sugov_ext_policy *sg_policy =
		container_of(nb, struct sugov_ext_policy, screen_notif);
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned long flags;
	bool turn_off;
	unsigned int target;
	int blank, cpu;

	switch (action) {
#ifdef SUGOV_EXT_SCREEN_NOTIF_DRM
	case MSM_DRM_EARLY_EVENT_BLANK:
	case MSM_DRM_EVENT_BLANK: {
		struct msm_drm_notifier *evdata = data;

		if (!evdata || !evdata->data)
			return NOTIFY_OK;
		blank = *(int *)evdata->data;
		if (blank == MSM_DRM_BLANK_POWERDOWN)
			turn_off = true;
		else if (blank == MSM_DRM_BLANK_UNBLANK)
			turn_off = false;
		else
			return NOTIFY_OK;
		break;
	}
#endif
#ifdef SUGOV_EXT_SCREEN_NOTIF_FB
	case FB_EARLY_EVENT_BLANK:
	case FB_EVENT_BLANK:
		blank = *(int *)data;
		if (blank == FB_BLANK_POWERDOWN)
			turn_off = true;
		else if (blank == FB_BLANK_UNBLANK)
			turn_off = false;
		else
			return NOTIFY_OK;
		break;
#endif
	default:
		return NOTIFY_OK;
	}

	/* Only cap when enabled, but ALWAYS release the cap on unblank. */
	if (turn_off && !sg_policy->tunables->screen_off_force_min)
		return NOTIFY_OK;
	if (sg_policy->screen_off == turn_off)
		return NOTIFY_OK;	/* EARLY + normal event: handle once */

	raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
	sg_policy->screen_off = turn_off;
	if (turn_off && policy->fast_switch_enabled) {
		target = cpufreq_driver_fast_switch(policy, policy->min);
		if (target) {
			sg_policy->next_freq = target;
			policy->cur = target;
			for_each_cpu(cpu, policy->cpus)
				trace_cpu_frequency(target, cpu);
		}
	}
	/*
	 * Re-evaluate on the next scheduler update, bypassing the rate limits
	 * (no timestamps from another clock base are written here).
	 */
	sg_policy->need_freq_update = true;
	raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);

	return NOTIFY_OK;
}
#endif

static void sugov_ext_update_single(struct update_util_data *hook, u64 time,
				    unsigned int flags)
{
	struct sugov_ext_cpu *sg_cpu =
		container_of(hook, struct sugov_ext_cpu, update_util);
	struct sugov_ext_policy *sg_policy = sg_cpu->sg_policy;
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned long util, max;
	unsigned int next_f;
	bool busy;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	flags &= ~SCHED_CPUFREQ_RT_DL;
	sugov_ext_set_iowait_boost(sg_cpu, time, flags);
	sg_cpu->last_update = time;

	if (!sugov_ext_should_update_freq(sg_policy, time))
		return;

	busy = use_pelt() && sugov_ext_cpu_is_busy(sg_cpu);

	if (flags & SCHED_CPUFREQ_RT_DL) {
		sg_policy->cached_raw_freq = sg_policy->prev_cached_raw_freq;
		next_f = policy->cpuinfo.max_freq;
	} else {
		sugov_ext_get_util(&util, &max, sg_cpu->cpu);
		sugov_ext_iowait_boost(sg_cpu, &util, &max);
		next_f = sugov_ext_get_next_freq(sg_policy, util, max);
		if (!sg_policy->screen_off)
			next_f = sugov_ext_hold_if_busy(sg_policy, busy, next_f);
	}

	sugov_ext_update_commit(sg_policy, time, next_f);
}

static unsigned int sugov_ext_next_freq_shared(struct sugov_ext_cpu *sg_cpu,
					       u64 time)
{
	struct sugov_ext_policy *sg_policy = sg_cpu->sg_policy;
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned long util = 0, max = 1;
	unsigned int j;

	for_each_cpu(j, policy->cpus) {
		struct sugov_ext_cpu *j_sg_cpu = &per_cpu(sugov_ext_cpu, j);
		unsigned long j_util, j_max;
		s64 delta_ns;

		/*
		 * A CPU that has not reported for more than a tick is most
		 * likely idle: ignore its (slowly decaying) util so an idle
		 * core does not keep the whole cluster at a high frequency.
		 */
		delta_ns = time - j_sg_cpu->last_update;
		if (delta_ns > TICK_NSEC) {
			j_sg_cpu->iowait_boost = 0;
			j_sg_cpu->iowait_boost_pending = false;
			continue;
		}

		j_util = j_sg_cpu->util;
		j_max  = j_sg_cpu->max;
		sugov_ext_iowait_boost(j_sg_cpu, &j_util, &j_max);

		if (j_util * max > j_max * util) {
			util = j_util;
			max  = j_max;
		}
	}

	/* No busy hold here: it pinned shared clusters at their top freq. */
	return sugov_ext_get_next_freq(sg_policy, util, max);
}

static void sugov_ext_update_shared(struct update_util_data *hook, u64 time,
				    unsigned int flags)
{
	struct sugov_ext_cpu *sg_cpu =
		container_of(hook, struct sugov_ext_cpu, update_util);
	struct sugov_ext_policy *sg_policy = sg_cpu->sg_policy;
	unsigned long util, max;
	unsigned int next_f;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	sugov_ext_get_util(&util, &max, sg_cpu->cpu);

	flags &= ~SCHED_CPUFREQ_RT_DL;

	raw_spin_lock(&sg_policy->update_lock);

	sg_cpu->util  = util;
	sg_cpu->max   = max;
	sg_cpu->flags = flags;

	sugov_ext_set_iowait_boost(sg_cpu, time, flags);
	sg_cpu->last_update = time;

	if (sugov_ext_should_update_freq(sg_policy, time) &&
	    !(flags & SCHED_CPUFREQ_CONTINUE)) {
		if (flags & SCHED_CPUFREQ_RT_DL) {
			next_f = sg_policy->policy->cpuinfo.max_freq;
			sg_policy->cached_raw_freq =
				sg_policy->prev_cached_raw_freq;
		} else
			next_f = sugov_ext_next_freq_shared(sg_cpu, time);

		sugov_ext_update_commit(sg_policy, time, next_f);
	}

	raw_spin_unlock(&sg_policy->update_lock);
}

static void sugov_ext_work(struct kthread_work *work)
{
	struct sugov_ext_policy *sg_policy =
		container_of(work, struct sugov_ext_policy, work);

	mutex_lock(&sg_policy->work_lock);
	__cpufreq_driver_target(sg_policy->policy, sg_policy->next_freq,
				CPUFREQ_RELATION_L);
	mutex_unlock(&sg_policy->work_lock);

	if (use_pelt())
		sg_policy->work_in_progress = false;
}

static void sugov_ext_irq_work(struct irq_work *irq_work)
{
	struct sugov_ext_policy *sg_policy =
		container_of(irq_work, struct sugov_ext_policy, irq_work);

	kthread_queue_work(&sg_policy->worker, &sg_policy->work);
}

static struct sugov_ext_tunables *global_tunables;
static DEFINE_MUTEX(global_tunables_lock);

struct sugov_ext_saved_tunables {
	unsigned int up_rate_limit_us;
	unsigned int down_rate_limit_us;
	unsigned int hispeed_freq;
	unsigned int hispeed_load;
	bool iowait_boost_enable;
	bool screen_off_force_min;
	unsigned int screen_off_max_freq;
};
static DEFINE_PER_CPU(struct sugov_ext_saved_tunables *, sugov_ext_saved);

static inline struct sugov_ext_tunables *
to_sugov_ext_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct sugov_ext_tunables, attr_set);
}

static DEFINE_MUTEX(min_rate_lock);

static void update_min_rate_limit_ns(struct sugov_ext_policy *sg_policy)
{
	mutex_lock(&min_rate_lock);
	sg_policy->min_rate_limit_ns = min(sg_policy->up_rate_delay_ns,
					   sg_policy->down_rate_delay_ns);
	mutex_unlock(&min_rate_lock);
}

#define show_attr(name) \
static ssize_t name##_show(struct gov_attr_set *attr_set, char *buf) \
{ \
	struct sugov_ext_tunables *t = to_sugov_ext_tunables(attr_set); \
	return sprintf(buf, "%u\n", t->name); \
}

show_attr(up_rate_limit_us)
show_attr(down_rate_limit_us)
show_attr(hispeed_freq)
show_attr(hispeed_load)

static ssize_t up_rate_limit_us_store(struct gov_attr_set *attr_set,
				      const char *buf, size_t count)
{
	struct sugov_ext_tunables *t = to_sugov_ext_tunables(attr_set);
	struct sugov_ext_policy *sg_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	t->up_rate_limit_us = val;
	list_for_each_entry(sg_policy, &attr_set->policy_list, tunables_hook) {
		sg_policy->up_rate_delay_ns = val * NSEC_PER_USEC;
		update_min_rate_limit_ns(sg_policy);
	}
	return count;
}

static ssize_t down_rate_limit_us_store(struct gov_attr_set *attr_set,
					const char *buf, size_t count)
{
	struct sugov_ext_tunables *t = to_sugov_ext_tunables(attr_set);
	struct sugov_ext_policy *sg_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	t->down_rate_limit_us = val;
	list_for_each_entry(sg_policy, &attr_set->policy_list, tunables_hook) {
		sg_policy->down_rate_delay_ns = val * NSEC_PER_USEC;
		update_min_rate_limit_ns(sg_policy);
	}
	return count;
}

static ssize_t hispeed_freq_store(struct gov_attr_set *attr_set,
				  const char *buf, size_t count)
{
	struct sugov_ext_tunables *t = to_sugov_ext_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	t->hispeed_freq = val;
	return count;
}

static ssize_t hispeed_load_store(struct gov_attr_set *attr_set,
				  const char *buf, size_t count)
{
	struct sugov_ext_tunables *t = to_sugov_ext_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val > 100)
		return -EINVAL;
	t->hispeed_load = val;
	return count;
}

static ssize_t iowait_boost_enable_show(struct gov_attr_set *attr_set, char *buf)
{
	struct sugov_ext_tunables *t = to_sugov_ext_tunables(attr_set);
	return snprintf(buf, PAGE_SIZE, "%u\n", t->iowait_boost_enable);
}

static ssize_t iowait_boost_enable_store(struct gov_attr_set *attr_set,
					 const char *buf, size_t count)
{
	struct sugov_ext_tunables *t = to_sugov_ext_tunables(attr_set);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;
	t->iowait_boost_enable = enable;
	return count;
}

static ssize_t screen_off_force_min_show(struct gov_attr_set *attr_set, char *buf)
{
	struct sugov_ext_tunables *t = to_sugov_ext_tunables(attr_set);
	return snprintf(buf, PAGE_SIZE, "%u\n", t->screen_off_force_min);
}

static ssize_t screen_off_force_min_store(struct gov_attr_set *attr_set,
					  const char *buf, size_t count)
{
	struct sugov_ext_tunables *t = to_sugov_ext_tunables(attr_set);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;
	t->screen_off_force_min = enable;

	/* Turning the cap off while the screen is off must release it now */
	if (!enable) {
		struct sugov_ext_policy *sg_policy;

		list_for_each_entry(sg_policy, &attr_set->policy_list,
				    tunables_hook) {
			if (sg_policy->screen_off) {
				sg_policy->screen_off = false;
				sg_policy->need_freq_update = true;
			}
		}
	}
	return count;
}

static ssize_t screen_off_max_freq_show(struct gov_attr_set *attr_set, char *buf)
{
	struct sugov_ext_tunables *t = to_sugov_ext_tunables(attr_set);
	return snprintf(buf, PAGE_SIZE, "%u\n", t->screen_off_max_freq);
}

/*
 * Frequency ceiling in kHz used while the display is off and
 * screen_off_force_min is enabled. 0 selects the automatic value. Writing the
 * policy's minimum frequency reproduces the old "pin to min" behaviour.
 */
static ssize_t screen_off_max_freq_store(struct gov_attr_set *attr_set,
					 const char *buf, size_t count)
{
	struct sugov_ext_tunables *t = to_sugov_ext_tunables(attr_set);
	struct sugov_ext_policy *sg_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	t->screen_off_max_freq = val;

	/* Re-evaluate right away if the screen is currently off */
	list_for_each_entry(sg_policy, &attr_set->policy_list, tunables_hook) {
		if (sg_policy->screen_off)
			sg_policy->need_freq_update = true;
	}
	return count;
}

static struct governor_attr up_rate_limit_us   = __ATTR_RW(up_rate_limit_us);
static struct governor_attr down_rate_limit_us = __ATTR_RW(down_rate_limit_us);
static struct governor_attr hispeed_freq       = __ATTR_RW(hispeed_freq);
static struct governor_attr hispeed_load       = __ATTR_RW(hispeed_load);
static struct governor_attr iowait_boost_enable = __ATTR_RW(iowait_boost_enable);
static struct governor_attr screen_off_force_min = __ATTR_RW(screen_off_force_min);
static struct governor_attr screen_off_max_freq = __ATTR_RW(screen_off_max_freq);

static struct attribute *sugov_ext_attrs[] = {
	&up_rate_limit_us.attr,
	&down_rate_limit_us.attr,
	&hispeed_freq.attr,
	&hispeed_load.attr,
	&iowait_boost_enable.attr,
	&screen_off_force_min.attr,
	&screen_off_max_freq.attr,
	NULL
};

static struct kobj_type sugov_ext_tunables_ktype = {
	.default_attrs	= sugov_ext_attrs,
	.sysfs_ops	= &governor_sysfs_ops,
};

static struct sugov_ext_policy *sugov_ext_policy_alloc(struct cpufreq_policy *policy)
{
	struct sugov_ext_policy *sg_policy;

	sg_policy = kzalloc(sizeof(*sg_policy), GFP_KERNEL);
	if (!sg_policy)
		return NULL;

	sg_policy->policy = policy;
	raw_spin_lock_init(&sg_policy->update_lock);
	return sg_policy;
}

static void sugov_ext_policy_free(struct sugov_ext_policy *sg_policy)
{
	kfree(sg_policy);
}

static int sugov_ext_kthread_create(struct sugov_ext_policy *sg_policy)
{
	struct task_struct *thread;
	struct sched_param param = { .sched_priority = SUGOV_EXT_KTHREAD_PRIORITY };
	struct cpufreq_policy *policy = sg_policy->policy;
	int ret;

	if (policy->fast_switch_enabled)
		return 0;

	kthread_init_work(&sg_policy->work, sugov_ext_work);
	kthread_init_worker(&sg_policy->worker);
	thread = kthread_create(kthread_worker_fn, &sg_policy->worker,
				"sugov_ext:%d",
				cpumask_first(policy->related_cpus));
	if (IS_ERR(thread)) {
		pr_err("failed to create sugov_ext thread: %ld\n", PTR_ERR(thread));
		return PTR_ERR(thread);
	}

	ret = sched_setscheduler_nocheck(thread, SCHED_FIFO, &param);
	if (ret) {
		kthread_stop(thread);
		pr_warn("failed to set SCHED_FIFO\n");
		return ret;
	}

	sg_policy->thread = thread;
	if (!policy->dvfs_possible_from_any_cpu)
		kthread_bind_mask(thread, policy->related_cpus);
	init_irq_work(&sg_policy->irq_work, sugov_ext_irq_work);
	mutex_init(&sg_policy->work_lock);
	wake_up_process(thread);
	return 0;
}

static void sugov_ext_kthread_stop(struct sugov_ext_policy *sg_policy)
{
	if (!sg_policy->thread)
		return;

	kthread_flush_worker(&sg_policy->worker);
	kthread_stop(sg_policy->thread);
	mutex_destroy(&sg_policy->work_lock);
}

static struct sugov_ext_tunables *
sugov_ext_tunables_alloc(struct sugov_ext_policy *sg_policy)
{
	struct sugov_ext_tunables *tunables;

	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (tunables) {
		gov_attr_set_init(&tunables->attr_set, &sg_policy->tunables_hook);
		tunables->up_rate_limit_us    = SUGOV_EXT_DEFAULT_UP_RATE_LIMIT_US;
		tunables->down_rate_limit_us  = SUGOV_EXT_DEFAULT_DOWN_RATE_LIMIT_US;
		tunables->hispeed_freq        = SUGOV_EXT_DEFAULT_HISPEED_FREQ;
		tunables->hispeed_load        = SUGOV_EXT_DEFAULT_HISPEED_LOAD;
		tunables->screen_off_force_min = true;
		tunables->screen_off_max_freq  = 0;	/* auto */
		/*
		 * Cluster-aware iowait boost:
		 *  - Little cluster (max freq <= 2 GHz): ON for UI smoothness
		 *    at a small energy cost.
		 *  - Big cluster (max freq > 2 GHz): OFF, because each A7x
		 *    boost is very expensive and gaming workloads already
		 *    drive util high enough to scale without I/O hints.
		 */
		tunables->iowait_boost_enable =
			(sg_policy->policy->cpuinfo.max_freq <=
			 SUGOV_EXT_BIG_CLUSTER_THRESHOLD_HZ);
	}
	return tunables;
}

static void sugov_ext_tunables_save(struct cpufreq_policy *policy,
				    struct sugov_ext_tunables *tunables)
{
	struct sugov_ext_saved_tunables *saved =
		per_cpu(sugov_ext_saved, policy->cpu);
	int cpu;

	if (!have_governor_per_policy())
		return;

	if (!saved) {
		saved = kzalloc(sizeof(*saved), GFP_KERNEL);
		if (!saved)
			return;
		for_each_cpu(cpu, policy->related_cpus)
			per_cpu(sugov_ext_saved, cpu) = saved;
	}

	saved->up_rate_limit_us     = tunables->up_rate_limit_us;
	saved->down_rate_limit_us   = tunables->down_rate_limit_us;
	saved->hispeed_freq         = tunables->hispeed_freq;
	saved->hispeed_load         = tunables->hispeed_load;
	saved->iowait_boost_enable  = tunables->iowait_boost_enable;
	saved->screen_off_force_min = tunables->screen_off_force_min;
	saved->screen_off_max_freq  = tunables->screen_off_max_freq;
}

static void sugov_ext_tunables_restore(struct cpufreq_policy *policy)
{
	struct sugov_ext_policy *sg_policy = policy->governor_data;
	struct sugov_ext_tunables *tunables = sg_policy->tunables;
	struct sugov_ext_saved_tunables *saved =
		per_cpu(sugov_ext_saved, policy->cpu);

	if (!saved)
		return;

	tunables->up_rate_limit_us     = saved->up_rate_limit_us;
	tunables->down_rate_limit_us   = saved->down_rate_limit_us;
	tunables->hispeed_freq         = saved->hispeed_freq;
	tunables->hispeed_load         = saved->hispeed_load;
	tunables->iowait_boost_enable  = saved->iowait_boost_enable;
	tunables->screen_off_force_min = saved->screen_off_force_min;
	tunables->screen_off_max_freq  = saved->screen_off_max_freq;
}

static void sugov_ext_tunables_free(struct sugov_ext_tunables *tunables)
{
	if (!have_governor_per_policy())
		global_tunables = NULL;
	kfree(tunables);
}

static int sugov_ext_init(struct cpufreq_policy *policy)
{
	struct sugov_ext_policy *sg_policy;
	struct sugov_ext_tunables *tunables;
	int ret = 0;

	if (policy->governor_data)
		return -EBUSY;

	cpufreq_enable_fast_switch(policy);

	sg_policy = sugov_ext_policy_alloc(policy);
	if (!sg_policy) {
		ret = -ENOMEM;
		goto disable_fast_switch;
	}

	ret = sugov_ext_kthread_create(sg_policy);
	if (ret)
		goto free_sg_policy;

	mutex_lock(&global_tunables_lock);

	if (global_tunables) {
		if (WARN_ON(have_governor_per_policy())) {
			ret = -EINVAL;
			goto stop_kthread;
		}
		policy->governor_data = sg_policy;
		sg_policy->tunables = global_tunables;
		gov_attr_set_get(&global_tunables->attr_set,
				 &sg_policy->tunables_hook);
		goto out;
	}

	tunables = sugov_ext_tunables_alloc(sg_policy);
	if (!tunables) {
		ret = -ENOMEM;
		goto stop_kthread;
	}

	policy->governor_data = sg_policy;
	sg_policy->tunables = tunables;
	sugov_ext_tunables_restore(policy);

	ret = kobject_init_and_add(&tunables->attr_set.kobj,
				   &sugov_ext_tunables_ktype,
				   get_governor_parent_kobj(policy),
				   "%s", "sugov_ext");
	if (ret)
		goto fail;

	if (!have_governor_per_policy())
		global_tunables = tunables;

out:
#ifdef SUGOV_EXT_HAS_SCREEN_NOTIF
	sg_policy->screen_off = false;
	sg_policy->screen_notif.notifier_call = sugov_ext_screen_cb;
#ifdef SUGOV_EXT_SCREEN_NOTIF_DRM
	msm_drm_register_client(&sg_policy->screen_notif);
#endif
#ifdef SUGOV_EXT_SCREEN_NOTIF_FB
	fb_register_client(&sg_policy->screen_notif);
#endif
#endif
	mutex_unlock(&global_tunables_lock);
	return 0;

fail:
	policy->governor_data = NULL;
	sugov_ext_tunables_free(tunables);
stop_kthread:
	sugov_ext_kthread_stop(sg_policy);
	mutex_unlock(&global_tunables_lock);
free_sg_policy:
	sugov_ext_policy_free(sg_policy);
disable_fast_switch:
	cpufreq_disable_fast_switch(policy);
	pr_err("initialization failed (error %d)\n", ret);
	return ret;
}

static void sugov_ext_exit(struct cpufreq_policy *policy)
{
	struct sugov_ext_policy *sg_policy = policy->governor_data;
	struct sugov_ext_tunables *tunables = sg_policy->tunables;
	unsigned int count;

#ifdef SUGOV_EXT_HAS_SCREEN_NOTIF
#ifdef SUGOV_EXT_SCREEN_NOTIF_DRM
	msm_drm_unregister_client(&sg_policy->screen_notif);
#endif
#ifdef SUGOV_EXT_SCREEN_NOTIF_FB
	fb_unregister_client(&sg_policy->screen_notif);
#endif
#endif

	mutex_lock(&global_tunables_lock);
	count = gov_attr_set_put(&tunables->attr_set, &sg_policy->tunables_hook);
	policy->governor_data = NULL;
	if (!count) {
		sugov_ext_tunables_save(policy, tunables);
		sugov_ext_tunables_free(tunables);
	}
	mutex_unlock(&global_tunables_lock);

	sugov_ext_kthread_stop(sg_policy);
	sugov_ext_policy_free(sg_policy);
	cpufreq_disable_fast_switch(policy);
}

static int sugov_ext_start(struct cpufreq_policy *policy)
{
	struct sugov_ext_policy *sg_policy = policy->governor_data;
	struct sugov_ext_tunables *tunables = sg_policy->tunables;
	unsigned int cpu;

	sg_policy->up_rate_delay_ns =
		tunables->up_rate_limit_us * NSEC_PER_USEC;
	sg_policy->down_rate_delay_ns =
		tunables->down_rate_limit_us * NSEC_PER_USEC;
	update_min_rate_limit_ns(sg_policy);
	sg_policy->last_freq_update_time = 0;
	sg_policy->next_freq             = UINT_MAX;
	sg_policy->work_in_progress      = false;
	sg_policy->need_freq_update      = false;
	sg_policy->cached_raw_freq       = 0;
	sg_policy->prev_cached_raw_freq  = 0;

	for_each_cpu(cpu, policy->cpus) {
		struct sugov_ext_cpu *sg_cpu = &per_cpu(sugov_ext_cpu, cpu);

		memset(sg_cpu, 0, sizeof(*sg_cpu));
		sg_cpu->sg_policy          = sg_policy;
		sg_cpu->cpu                = cpu;
		sg_cpu->max                = arch_scale_cpu_capacity(NULL, cpu);
		sg_cpu->iowait_boost_max   = policy->cpuinfo.max_freq;
	}

	for_each_cpu(cpu, policy->cpus) {
		struct sugov_ext_cpu *sg_cpu = &per_cpu(sugov_ext_cpu, cpu);
		struct update_util_data *data = &sg_cpu->update_util;

		cpufreq_add_update_util_hook(cpu, data,
			policy_is_shared(policy) ?
				sugov_ext_update_shared :
				sugov_ext_update_single);
	}
	return 0;
}

static void sugov_ext_stop(struct cpufreq_policy *policy)
{
	unsigned int cpu;

	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);

	synchronize_sched();

	if (!policy->fast_switch_enabled) {
		struct sugov_ext_policy *sg_policy = policy->governor_data;

		irq_work_sync(&sg_policy->irq_work);
		kthread_cancel_work_sync(&sg_policy->work);
	}
}

static void sugov_ext_limits(struct cpufreq_policy *policy)
{
	struct sugov_ext_policy *sg_policy = policy->governor_data;
	unsigned long flags;
	unsigned int ret;
	int cpu;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&sg_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&sg_policy->work_lock);
	} else {
		raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
		ret = cpufreq_policy_apply_limits_fast(policy);
		if (ret && policy->cur != ret) {
			policy->cur = ret;
			for_each_cpu(cpu, policy->cpus)
				trace_cpu_frequency(ret, cpu);
		}
		raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);
	}

	sg_policy->need_freq_update = true;
}

static struct cpufreq_governor sugov_ext_governor = {
	.name		= "sugov_ext",
	.dynamic_switching = true,
	.init		= sugov_ext_init,
	.exit		= sugov_ext_exit,
	.start		= sugov_ext_start,
	.stop		= sugov_ext_stop,
	.limits		= sugov_ext_limits,
	.owner		= THIS_MODULE,
};

#ifdef CONFIG_CPU_FREQ_DEFAULT_GOV_SUGOV_EXT
struct cpufreq_governor *cpufreq_default_governor(void)
{
	return &sugov_ext_governor;
}
#endif

static int __init sugov_ext_register(void)
{
	return cpufreq_register_governor(&sugov_ext_governor);
}

static void __exit sugov_ext_unregister(void)
{
	cpufreq_unregister_governor(&sugov_ext_governor);
}

core_initcall(sugov_ext_register);
module_exit(sugov_ext_unregister);

MODULE_AUTHOR("RTX Kernel Project");
MODULE_DESCRIPTION("Schedutil Extended CPUFreq Governor");
MODULE_LICENSE("GPL v2");