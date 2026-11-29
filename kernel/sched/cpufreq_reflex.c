// SPDX-License-Identifier: GPL-2.0
/*
 * CPUFreq governor: Reflex
 *
 * Reflex is a reactive, low-latency CPUFreq governor designed for Android.
 * Key design goals:
 *   - Instant ramp-up: when util crosses a rising threshold, jump to a
 *     high frequency immediately (no rate-limit on the way up).
 *   - Gradual ramp-down: use a configurable down_rate_limit_us so battery
 *     is not wasted during brief idle windows.
 *   - Aggression tunable: controls how aggressively util maps to frequency.
 *     aggression=100 → schedutil-like linear; aggression>100 → more eager.
 *   - Compatible with WALT/PELT and fast-switch.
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

static inline bool use_pelt(void)
{
#ifdef CONFIG_SCHED_WALT
	return (!sysctl_sched_use_walt_cpu_util || walt_disabled);
#else
	return true;
#endif
}

#define REFLEX_KTHREAD_PRIORITY		50
#define REFLEX_DEFAULT_UP_RATE_LIMIT_US		0	/* no limit on way up  */
#define REFLEX_DEFAULT_DOWN_RATE_LIMIT_US	40000	/* hold longer: no fps dips */
#define REFLEX_DEFAULT_AGGRESSION		140	/* gaming: > schedutil (125) */
#define REFLEX_DEFAULT_BOOST_FREQ		0	/* 0 = use max          */

/* ------------------------------------------------------------------ */
/* tunables                                                             */
/* ------------------------------------------------------------------ */
struct reflex_tunables {
	struct gov_attr_set	attr_set;
	unsigned int		up_rate_limit_us;
	unsigned int		down_rate_limit_us;
	/*
	 * aggression [1..200]:
	 *   next_freq = max_freq * util / max * aggression / 100
	 *   clamped to [policy->min, policy->max]
	 */
	unsigned int		aggression;
	/*
	 * boost_freq: when util > 0, always guarantee at least this freq.
	 * 0 = disabled.
	 */
	unsigned int		boost_freq;
	bool			iowait_boost_enable;
};

/* ------------------------------------------------------------------ */
/* per-policy state                                                     */
/* ------------------------------------------------------------------ */
struct reflex_policy {
	struct cpufreq_policy	*policy;
	struct reflex_tunables	*tunables;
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
};

/* ------------------------------------------------------------------ */
/* per-CPU state                                                        */
/* ------------------------------------------------------------------ */
struct reflex_cpu {
	struct update_util_data	update_util;
	struct reflex_policy	*rx_policy;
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

static DEFINE_PER_CPU(struct reflex_cpu, reflex_cpu);

/* ------------------------------------------------------------------ */
/* helpers                                                              */
/* ------------------------------------------------------------------ */
static bool reflex_should_update_freq(struct reflex_policy *rx_policy, u64 time)
{
	s64 delta_ns;

	if (rx_policy->policy->fast_switch_enabled &&
	    !cpufreq_can_do_remote_dvfs(rx_policy->policy))
		return false;

	if (unlikely(rx_policy->need_freq_update)) {
		/* Must be cleared, otherwise rate limits are bypassed forever */
		rx_policy->need_freq_update = false;
		rx_policy->next_freq = UINT_MAX;
		return true;
	}

	if (rx_policy->work_in_progress)
		return true;

	delta_ns = time - rx_policy->last_freq_update_time;
	return delta_ns >= rx_policy->min_rate_limit_ns;
}

/* Separate up/down rate limits, applied once the direction is known. */
static bool reflex_up_down_rate_limit(struct reflex_policy *rx_policy,
				      u64 time, unsigned int next_freq)
{
	s64 delta_ns = time - rx_policy->last_freq_update_time;

	if (rx_policy->next_freq == UINT_MAX)
		return false;

	if (next_freq > rx_policy->next_freq &&
	    delta_ns < rx_policy->up_rate_delay_ns)
		return true;

	if (next_freq < rx_policy->next_freq &&
	    delta_ns < rx_policy->down_rate_delay_ns)
		return true;

	return false;
}

static unsigned int reflex_get_next_freq(struct reflex_policy *rx_policy,
					 unsigned long util, unsigned long max)
{
	struct cpufreq_policy *policy = rx_policy->policy;
	struct reflex_tunables *tunables = rx_policy->tunables;
	unsigned int max_freq, freq;

	if (unlikely(!max))
		return policy->min;

	max_freq = arch_scale_freq_invariant() ?
		policy->cpuinfo.max_freq : policy->cur;

	/*
	 * Reflex core formula:
	 *   freq = max_freq * util / max * aggression / 100
	 * The standard schedutil uses a fixed 1.25 factor (aggression=125).
	 */
	freq = mult_frac(max_freq, util, max);
	freq = mult_frac(freq, tunables->aggression, 100);

	/* apply boost_freq floor */
	if (tunables->boost_freq && util > 0 && freq < tunables->boost_freq)
		freq = tunables->boost_freq;

	freq = clamp(freq, policy->min, policy->max);

	if (freq == rx_policy->cached_raw_freq &&
	    rx_policy->next_freq != UINT_MAX)
		return rx_policy->next_freq;

	rx_policy->prev_cached_raw_freq = rx_policy->cached_raw_freq;
	rx_policy->cached_raw_freq = freq;
	return cpufreq_driver_resolve_freq(policy, freq);
}

static void reflex_get_util(unsigned long *util, unsigned long *max, int cpu)
{
	struct reflex_cpu *loadcpu = &per_cpu(reflex_cpu, cpu);
	unsigned long cfs_max;

	cfs_max = arch_scale_cpu_capacity(NULL, cpu);
	*max    = cfs_max;
	*util   = min(boosted_cpu_util(cpu, &loadcpu->walt_load), cfs_max);
}

/* ------------------------------------------------------------------ */
/* iowait boost                                                         */
/* ------------------------------------------------------------------ */
static void reflex_set_iowait_boost(struct reflex_cpu *rx_cpu, u64 time,
				    unsigned int flags)
{
	struct reflex_policy *rx_policy = rx_cpu->rx_policy;

	if (!rx_policy->tunables->iowait_boost_enable)
		return;

	if (flags & SCHED_CPUFREQ_IOWAIT) {
		if (rx_cpu->iowait_boost_pending)
			return;
		rx_cpu->iowait_boost_pending = true;
		if (rx_cpu->iowait_boost) {
			rx_cpu->iowait_boost <<= 1;
			if (rx_cpu->iowait_boost > rx_cpu->iowait_boost_max)
				rx_cpu->iowait_boost = rx_cpu->iowait_boost_max;
		} else {
			rx_cpu->iowait_boost = rx_cpu->rx_policy->policy->min;
		}
	} else if (rx_cpu->iowait_boost) {
		s64 delta_ns = time - rx_cpu->last_update;

		if (delta_ns > TICK_NSEC) {
			rx_cpu->iowait_boost = 0;
			rx_cpu->iowait_boost_pending = false;
		}
	}
}

static void reflex_iowait_boost(struct reflex_cpu *rx_cpu,
				unsigned long *util, unsigned long *max)
{
	unsigned int boost_util, boost_max;

	if (!rx_cpu->iowait_boost)
		return;

	if (rx_cpu->iowait_boost_pending)
		rx_cpu->iowait_boost_pending = false;
	else {
		rx_cpu->iowait_boost >>= 1;
		if (rx_cpu->iowait_boost < rx_cpu->rx_policy->policy->min) {
			rx_cpu->iowait_boost = 0;
			return;
		}
	}

	boost_util = rx_cpu->iowait_boost;
	boost_max  = rx_cpu->iowait_boost_max;

	if (*util * boost_max < *max * boost_util) {
		*util = boost_util;
		*max  = boost_max;
	}
}

/* ------------------------------------------------------------------ */
/* update commit                                                        */
/* ------------------------------------------------------------------ */
static void reflex_update_commit(struct reflex_policy *rx_policy, u64 time,
				 unsigned int next_freq)
{
	struct cpufreq_policy *policy = rx_policy->policy;
	unsigned int cpu;

	if (rx_policy->next_freq == next_freq)
		return;

	if (reflex_up_down_rate_limit(rx_policy, time, next_freq)) {
		rx_policy->cached_raw_freq = rx_policy->prev_cached_raw_freq;
		return;
	}

	rx_policy->next_freq = next_freq;
	rx_policy->last_freq_update_time = time;

	if (policy->fast_switch_enabled) {
		next_freq = cpufreq_driver_fast_switch(policy, next_freq);
		if (!next_freq)
			return;

		/* Without this scaling_cur_freq stays frozen (DevCheck) */
		policy->cur = next_freq;
		for_each_cpu(cpu, policy->cpus)
			trace_cpu_frequency(next_freq, cpu);
	} else {
		if (use_pelt())
			rx_policy->work_in_progress = true;
		irq_work_queue(&rx_policy->irq_work);
	}
}

/* ------------------------------------------------------------------ */
/* update util hooks                                                    */
/* ------------------------------------------------------------------ */
static void reflex_update_single(struct update_util_data *hook, u64 time,
				 unsigned int flags)
{
	struct reflex_cpu *rx_cpu =
		container_of(hook, struct reflex_cpu, update_util);
	struct reflex_policy *rx_policy = rx_cpu->rx_policy;
	struct cpufreq_policy *policy = rx_policy->policy;
	unsigned long util, max;
	unsigned int next_f;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	flags &= ~SCHED_CPUFREQ_RT_DL;
	reflex_set_iowait_boost(rx_cpu, time, flags);
	rx_cpu->last_update = time;

	if (!reflex_should_update_freq(rx_policy, time))
		return;

	if (flags & SCHED_CPUFREQ_RT_DL) {
		rx_policy->cached_raw_freq = rx_policy->prev_cached_raw_freq;
		next_f = policy->cpuinfo.max_freq;
	} else {
		reflex_get_util(&util, &max, rx_cpu->cpu);
		reflex_iowait_boost(rx_cpu, &util, &max);
		next_f = reflex_get_next_freq(rx_policy, util, max);
	}

	reflex_update_commit(rx_policy, time, next_f);
}

static unsigned int reflex_next_freq_shared(struct reflex_cpu *rx_cpu, u64 time)
{
	struct reflex_policy *rx_policy = rx_cpu->rx_policy;
	struct cpufreq_policy *policy = rx_policy->policy;
	unsigned long util = 0, max = 1;
	unsigned int j;

	for_each_cpu(j, policy->cpus) {
		struct reflex_cpu *j_rx_cpu = &per_cpu(reflex_cpu, j);
		unsigned long j_util, j_max;
		s64 delta_ns;

		/* CPU idle for > 1 tick: ignore its stale util */
		delta_ns = time - j_rx_cpu->last_update;
		if (delta_ns > TICK_NSEC) {
			j_rx_cpu->iowait_boost = 0;
			j_rx_cpu->iowait_boost_pending = false;
			continue;
		}

		j_util = j_rx_cpu->util;
		j_max  = j_rx_cpu->max;
		reflex_iowait_boost(j_rx_cpu, &j_util, &j_max);

		if (j_util * max > j_max * util) {
			util = j_util;
			max  = j_max;
		}
	}

	return reflex_get_next_freq(rx_policy, util, max);
}

static void reflex_update_shared(struct update_util_data *hook, u64 time,
				 unsigned int flags)
{
	struct reflex_cpu *rx_cpu =
		container_of(hook, struct reflex_cpu, update_util);
	struct reflex_policy *rx_policy = rx_cpu->rx_policy;
	unsigned long util, max;
	unsigned int next_f;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	reflex_get_util(&util, &max, rx_cpu->cpu);

	/* Don't pin max freq on every RT/DL enqueue (battery) */
	flags &= ~SCHED_CPUFREQ_RT_DL;

	raw_spin_lock(&rx_policy->update_lock);

	rx_cpu->util  = util;
	rx_cpu->max   = max;
	rx_cpu->flags = flags;

	reflex_set_iowait_boost(rx_cpu, time, flags);
	rx_cpu->last_update = time;

	if (reflex_should_update_freq(rx_policy, time) &&
	    !(flags & SCHED_CPUFREQ_CONTINUE)) {
		if (flags & SCHED_CPUFREQ_RT_DL) {
			next_f = rx_policy->policy->cpuinfo.max_freq;
			rx_policy->cached_raw_freq =
				rx_policy->prev_cached_raw_freq;
		} else
			next_f = reflex_next_freq_shared(rx_cpu, time);

		reflex_update_commit(rx_policy, time, next_f);
	}

	raw_spin_unlock(&rx_policy->update_lock);
}

/* ------------------------------------------------------------------ */
/* kthread work                                                         */
/* ------------------------------------------------------------------ */
static void reflex_work(struct kthread_work *work)
{
	struct reflex_policy *rx_policy =
		container_of(work, struct reflex_policy, work);

	mutex_lock(&rx_policy->work_lock);
	__cpufreq_driver_target(rx_policy->policy, rx_policy->next_freq,
				CPUFREQ_RELATION_L);
	mutex_unlock(&rx_policy->work_lock);

	if (use_pelt())
		rx_policy->work_in_progress = false;
}

static void reflex_irq_work(struct irq_work *irq_work)
{
	struct reflex_policy *rx_policy =
		container_of(irq_work, struct reflex_policy, irq_work);

	kthread_queue_work(&rx_policy->worker, &rx_policy->work);
}

/* ------------------------------------------------------------------ */
/* sysfs interface                                                      */
/* ------------------------------------------------------------------ */
static struct reflex_tunables *global_reflex_tunables;
static DEFINE_MUTEX(global_reflex_tunables_lock);

static inline struct reflex_tunables *
to_reflex_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct reflex_tunables, attr_set);
}

static DEFINE_MUTEX(reflex_min_rate_lock);

static void reflex_update_min_rate_limit_ns(struct reflex_policy *rx_policy)
{
	mutex_lock(&reflex_min_rate_lock);
	rx_policy->min_rate_limit_ns = min(rx_policy->up_rate_delay_ns,
					   rx_policy->down_rate_delay_ns);
	mutex_unlock(&reflex_min_rate_lock);
}

static ssize_t up_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	struct reflex_tunables *t = to_reflex_tunables(attr_set);

	return sprintf(buf, "%u\n", t->up_rate_limit_us);
}

static ssize_t up_rate_limit_us_store(struct gov_attr_set *attr_set,
				      const char *buf, size_t count)
{
	struct reflex_tunables *t = to_reflex_tunables(attr_set);
	struct reflex_policy *rx_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	t->up_rate_limit_us = val;
	list_for_each_entry(rx_policy, &attr_set->policy_list, tunables_hook) {
		rx_policy->up_rate_delay_ns = val * NSEC_PER_USEC;
		reflex_update_min_rate_limit_ns(rx_policy);
	}
	return count;
}

static ssize_t down_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	struct reflex_tunables *t = to_reflex_tunables(attr_set);

	return sprintf(buf, "%u\n", t->down_rate_limit_us);
}

static ssize_t down_rate_limit_us_store(struct gov_attr_set *attr_set,
					const char *buf, size_t count)
{
	struct reflex_tunables *t = to_reflex_tunables(attr_set);
	struct reflex_policy *rx_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	t->down_rate_limit_us = val;
	list_for_each_entry(rx_policy, &attr_set->policy_list, tunables_hook) {
		rx_policy->down_rate_delay_ns = val * NSEC_PER_USEC;
		reflex_update_min_rate_limit_ns(rx_policy);
	}
	return count;
}

static ssize_t aggression_show(struct gov_attr_set *attr_set, char *buf)
{
	struct reflex_tunables *t = to_reflex_tunables(attr_set);

	return sprintf(buf, "%u\n", t->aggression);
}

static ssize_t aggression_store(struct gov_attr_set *attr_set,
				const char *buf, size_t count)
{
	struct reflex_tunables *t = to_reflex_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val < 1 || val > 200)
		return -EINVAL;

	t->aggression = val;
	return count;
}

static ssize_t boost_freq_show(struct gov_attr_set *attr_set, char *buf)
{
	struct reflex_tunables *t = to_reflex_tunables(attr_set);

	return sprintf(buf, "%u\n", t->boost_freq);
}

static ssize_t boost_freq_store(struct gov_attr_set *attr_set,
				const char *buf, size_t count)
{
	struct reflex_tunables *t = to_reflex_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	t->boost_freq = val;
	return count;
}

static ssize_t iowait_boost_enable_show(struct gov_attr_set *attr_set, char *buf)
{
	struct reflex_tunables *t = to_reflex_tunables(attr_set);

	return snprintf(buf, PAGE_SIZE, "%u\n", t->iowait_boost_enable);
}

static ssize_t iowait_boost_enable_store(struct gov_attr_set *attr_set,
					 const char *buf, size_t count)
{
	struct reflex_tunables *t = to_reflex_tunables(attr_set);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	t->iowait_boost_enable = enable;
	return count;
}

static struct governor_attr up_rate_limit_us   = __ATTR_RW(up_rate_limit_us);
static struct governor_attr down_rate_limit_us = __ATTR_RW(down_rate_limit_us);
static struct governor_attr aggression         = __ATTR_RW(aggression);
static struct governor_attr boost_freq         = __ATTR_RW(boost_freq);
static struct governor_attr iowait_boost_enable = __ATTR_RW(iowait_boost_enable);

static struct attribute *reflex_attrs[] = {
	&up_rate_limit_us.attr,
	&down_rate_limit_us.attr,
	&aggression.attr,
	&boost_freq.attr,
	&iowait_boost_enable.attr,
	NULL
};

static struct kobj_type reflex_tunables_ktype = {
	.default_attrs	= reflex_attrs,
	.sysfs_ops	= &governor_sysfs_ops,
};

/* ------------------------------------------------------------------ */
/* governor lifecycle                                                   */
/* ------------------------------------------------------------------ */
static struct reflex_policy *reflex_policy_alloc(struct cpufreq_policy *policy)
{
	struct reflex_policy *rx_policy;

	rx_policy = kzalloc(sizeof(*rx_policy), GFP_KERNEL);
	if (!rx_policy)
		return NULL;

	rx_policy->policy = policy;
	raw_spin_lock_init(&rx_policy->update_lock);
	return rx_policy;
}

static void reflex_policy_free(struct reflex_policy *rx_policy)
{
	kfree(rx_policy);
}

static int reflex_kthread_create(struct reflex_policy *rx_policy)
{
	struct task_struct *thread;
	struct sched_param param = { .sched_priority = REFLEX_KTHREAD_PRIORITY };
	struct cpufreq_policy *policy = rx_policy->policy;
	int ret;

	/* kthread only required for the slow path */
	if (policy->fast_switch_enabled)
		return 0;

	kthread_init_work(&rx_policy->work, reflex_work);
	kthread_init_worker(&rx_policy->worker);
	thread = kthread_create(kthread_worker_fn, &rx_policy->worker,
				"reflex:%d", cpumask_first(policy->related_cpus));
	if (IS_ERR(thread)) {
		pr_err("failed to create reflex thread: %ld\n", PTR_ERR(thread));
		return PTR_ERR(thread);
	}

	ret = sched_setscheduler_nocheck(thread, SCHED_FIFO, &param);
	if (ret) {
		kthread_stop(thread);
		pr_warn("failed to set SCHED_FIFO\n");
		return ret;
	}

	rx_policy->thread = thread;
	if (!policy->dvfs_possible_from_any_cpu)
		kthread_bind_mask(thread, policy->related_cpus);
	init_irq_work(&rx_policy->irq_work, reflex_irq_work);
	mutex_init(&rx_policy->work_lock);
	wake_up_process(thread);
	return 0;
}

static void reflex_kthread_stop(struct reflex_policy *rx_policy)
{
	if (!rx_policy->thread)
		return;

	kthread_flush_worker(&rx_policy->worker);
	kthread_stop(rx_policy->thread);
	mutex_destroy(&rx_policy->work_lock);
}

static struct reflex_tunables *
reflex_tunables_alloc(struct reflex_policy *rx_policy)
{
	struct reflex_tunables *tunables;

	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (tunables) {
		gov_attr_set_init(&tunables->attr_set, &rx_policy->tunables_hook);
		tunables->up_rate_limit_us   = REFLEX_DEFAULT_UP_RATE_LIMIT_US;
		tunables->down_rate_limit_us = REFLEX_DEFAULT_DOWN_RATE_LIMIT_US;
		tunables->aggression         = REFLEX_DEFAULT_AGGRESSION;
		tunables->boost_freq         = REFLEX_DEFAULT_BOOST_FREQ;
		tunables->iowait_boost_enable = true;	/* faster asset/map loads */
	}
	return tunables;
}

static void reflex_tunables_free(struct reflex_tunables *tunables)
{
	if (!have_governor_per_policy())
		global_reflex_tunables = NULL;
	kfree(tunables);
}

static int reflex_init(struct cpufreq_policy *policy)
{
	struct reflex_policy *rx_policy;
	struct reflex_tunables *tunables;
	int ret = 0;

	if (policy->governor_data)
		return -EBUSY;

	/* Enable fast switching first (same order as schedutil) */
	cpufreq_enable_fast_switch(policy);

	rx_policy = reflex_policy_alloc(policy);
	if (!rx_policy) {
		ret = -ENOMEM;
		goto disable_fast_switch;
	}

	ret = reflex_kthread_create(rx_policy);
	if (ret)
		goto free_rx_policy;

	mutex_lock(&global_reflex_tunables_lock);

	if (global_reflex_tunables) {
		if (WARN_ON(have_governor_per_policy())) {
			ret = -EINVAL;
			goto stop_kthread;
		}
		policy->governor_data = rx_policy;
		rx_policy->tunables = global_reflex_tunables;
		gov_attr_set_get(&global_reflex_tunables->attr_set,
				 &rx_policy->tunables_hook);
		goto out;
	}

	tunables = reflex_tunables_alloc(rx_policy);
	if (!tunables) {
		ret = -ENOMEM;
		goto stop_kthread;
	}

	policy->governor_data = rx_policy;
	rx_policy->tunables = tunables;

	ret = kobject_init_and_add(&tunables->attr_set.kobj,
				   &reflex_tunables_ktype,
				   get_governor_parent_kobj(policy),
				   "%s", "reflex");
	if (ret)
		goto fail;

	if (!have_governor_per_policy())
		global_reflex_tunables = tunables;

out:
	mutex_unlock(&global_reflex_tunables_lock);
	return 0;

fail:
	policy->governor_data = NULL;
	reflex_tunables_free(tunables);
stop_kthread:
	reflex_kthread_stop(rx_policy);
	mutex_unlock(&global_reflex_tunables_lock);
free_rx_policy:
	reflex_policy_free(rx_policy);
disable_fast_switch:
	cpufreq_disable_fast_switch(policy);
	pr_err("initialization failed (error %d)\n", ret);
	return ret;
}

static void reflex_exit(struct cpufreq_policy *policy)
{
	struct reflex_policy *rx_policy = policy->governor_data;
	struct reflex_tunables *tunables = rx_policy->tunables;
	unsigned int count;

	mutex_lock(&global_reflex_tunables_lock);
	count = gov_attr_set_put(&tunables->attr_set, &rx_policy->tunables_hook);
	policy->governor_data = NULL;
	if (!count)
		reflex_tunables_free(tunables);
	mutex_unlock(&global_reflex_tunables_lock);

	reflex_kthread_stop(rx_policy);
	reflex_policy_free(rx_policy);
	cpufreq_disable_fast_switch(policy);
}

static int reflex_start(struct cpufreq_policy *policy)
{
	struct reflex_policy *rx_policy = policy->governor_data;
	struct reflex_tunables *tunables = rx_policy->tunables;
	unsigned int cpu;

	rx_policy->up_rate_delay_ns =
		tunables->up_rate_limit_us * NSEC_PER_USEC;
	rx_policy->down_rate_delay_ns =
		tunables->down_rate_limit_us * NSEC_PER_USEC;
	reflex_update_min_rate_limit_ns(rx_policy);
	rx_policy->last_freq_update_time = 0;
	rx_policy->next_freq             = UINT_MAX;
	rx_policy->work_in_progress      = false;
	rx_policy->need_freq_update      = false;
	rx_policy->cached_raw_freq       = 0;
	rx_policy->prev_cached_raw_freq  = 0;

	for_each_cpu(cpu, policy->cpus) {
		struct reflex_cpu *rx_cpu = &per_cpu(reflex_cpu, cpu);

		memset(rx_cpu, 0, sizeof(*rx_cpu));
		rx_cpu->rx_policy        = rx_policy;
		rx_cpu->cpu              = cpu;
		rx_cpu->max              = arch_scale_cpu_capacity(NULL, cpu);
		rx_cpu->iowait_boost_max = policy->cpuinfo.max_freq;
	}

	for_each_cpu(cpu, policy->cpus) {
		struct reflex_cpu *rx_cpu = &per_cpu(reflex_cpu, cpu);
		struct update_util_data *data = &rx_cpu->update_util;

		cpufreq_add_update_util_hook(cpu, data,
			policy_is_shared(policy) ?
				reflex_update_shared :
				reflex_update_single);
	}
	return 0;
}

static void reflex_stop(struct cpufreq_policy *policy)
{
	unsigned int cpu;

	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);

	synchronize_sched();

	if (!policy->fast_switch_enabled) {
		struct reflex_policy *rx_policy = policy->governor_data;

		irq_work_sync(&rx_policy->irq_work);
		kthread_cancel_work_sync(&rx_policy->work);
	}
}

static void reflex_limits(struct cpufreq_policy *policy)
{
	struct reflex_policy *rx_policy = policy->governor_data;
	unsigned long flags;
	unsigned int ret;
	int cpu;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&rx_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&rx_policy->work_lock);
	} else {
		raw_spin_lock_irqsave(&rx_policy->update_lock, flags);
		ret = cpufreq_policy_apply_limits_fast(policy);
		if (ret && policy->cur != ret) {
			policy->cur = ret;
			for_each_cpu(cpu, policy->cpus)
				trace_cpu_frequency(ret, cpu);
		}
		raw_spin_unlock_irqrestore(&rx_policy->update_lock, flags);
	}

	rx_policy->need_freq_update = true;
}

static struct cpufreq_governor reflex_governor = {
	.name		= "reflex",
	.dynamic_switching = true,
	.init		= reflex_init,
	.exit		= reflex_exit,
	.start		= reflex_start,
	.stop		= reflex_stop,
	.limits		= reflex_limits,
	.owner		= THIS_MODULE,
};

#ifdef CONFIG_CPU_FREQ_DEFAULT_GOV_REFLEX
struct cpufreq_governor *cpufreq_default_governor(void)
{
	return &reflex_governor;
}
#endif

static int __init reflex_register(void)
{
	return cpufreq_register_governor(&reflex_governor);
}

static void __exit reflex_unregister(void)
{
	cpufreq_unregister_governor(&reflex_governor);
}

core_initcall(reflex_register);
module_exit(reflex_unregister);

MODULE_AUTHOR("RTX Kernel Project");
MODULE_DESCRIPTION("Reflex CPUFreq Governor - Reactive low-latency for Android");
MODULE_LICENSE("GPL v2");
