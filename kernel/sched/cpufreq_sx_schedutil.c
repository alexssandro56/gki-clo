// SPDX-License-Identifier: GPL-2.0
/*
 * sx_schedutil: schedutil with separate up/down rate limits and
 * load-dependent frequency headroom.
 *
 * Based on kernel/sched/cpufreq_schedutil.c:
 *   Copyright (C) 2016, Intel Corporation
 *   Author: Rafael J. Wysocki <rafael.j.wysocki@intel.com>
 *
 * Reimplementation for Aurora CLO of the behaviour of the sx_schedutil
 * governor shipped by the Sakata kernel for POCO F7 (onyx). The governor
 * name and the sysfs tunables match that governor, so userspace that selects
 * "sx_schedutil" keeps working.
 *
 * Differences from schedutil:
 *  - up_rate_limit_us / down_rate_limit_us instead of rate_limit_us. Raising
 *    the frequency may happen quickly; lowering it waits longer, so short
 *    idle gaps do not make the frequency bounce.
 *  - The headroom added on top of the utilization depends on the load:
 *    25% at or above 1/4 of the CPU capacity (same as schedutil), 18.75%
 *    between 1/8 and 1/4, and 12.5% below 1/8. Light work runs at lower
 *    frequencies, heavy work behaves as with schedutil.
 *  - The I/O-wait boost decays to 7/16 of its value per update instead of
 *    1/2, so the frequency drops back sooner after an I/O burst.
 *  - When a rate limit blocks a frequency change, the cached raw frequency
 *    is rolled back, so the next update recomputes instead of returning the
 *    stale cached result.
 */

#include <linux/cpufreq.h>
#include <linux/irq_work.h>
#include <linux/kthread.h>
#include <linux/sched/cpufreq.h>
#include <linux/sched/cputime.h>
#include <linux/sched/nohz.h>
#include <linux/slab.h>
#include <linux/tick.h>
#include <uapi/linux/sched/types.h>

#include <trace/hooks/sched.h>

#include "sched.h"

#define IOWAIT_BOOST_MIN	(SCHED_CAPACITY_SCALE / 8)

/* Lower bounds for the default rate limits, in microseconds. */
#define SXSU_UP_RATE_LIMIT_MIN_US	500
#define SXSU_DOWN_RATE_LIMIT_MIN_US	4000

struct sxsu_tunables {
	struct gov_attr_set	attr_set;
	unsigned int		up_rate_limit_us;
	unsigned int		down_rate_limit_us;
};

struct sxsu_policy {
	struct cpufreq_policy	*policy;

	struct sxsu_tunables	*tunables;
	struct list_head	tunables_hook;

	raw_spinlock_t		update_lock;
	u64			last_freq_update_time;
	s64			min_rate_limit_ns;
	s64			up_rate_delay_ns;
	s64			down_rate_delay_ns;
	unsigned int		next_freq;
	unsigned int		cached_raw_freq;
	unsigned int		prev_cached_raw_freq;

	/* The next fields are only needed if fast switch cannot be used: */
	struct			irq_work irq_work;
	struct			kthread_work work;
	struct			mutex work_lock;
	struct			kthread_worker worker;
	struct task_struct	*thread;
	bool			work_in_progress;

	bool			limits_changed;
	bool			need_freq_update;
};

struct sxsu_cpu {
	struct update_util_data	update_util;
	struct sxsu_policy	*sg_policy;
	unsigned int		cpu;

	bool			iowait_boost_pending;
	unsigned int		iowait_boost;
	u64			last_update;

	unsigned long		util;
	unsigned long		bw_dl;

	/* The field below is for single-CPU policies only: */
#ifdef CONFIG_NO_HZ_COMMON
	unsigned long		saved_idle_calls;
#endif
};

static DEFINE_PER_CPU(struct sxsu_cpu, sxsu_cpu);

/************************ Governor internals ***********************/

static void sxsu_update_rate_limits(struct sxsu_policy *sg_policy)
{
	struct sxsu_tunables *tunables = sg_policy->tunables;

	sg_policy->up_rate_delay_ns =
		(s64)tunables->up_rate_limit_us * NSEC_PER_USEC;
	sg_policy->down_rate_delay_ns =
		(s64)tunables->down_rate_limit_us * NSEC_PER_USEC;
	sg_policy->min_rate_limit_ns = min(sg_policy->up_rate_delay_ns,
					   sg_policy->down_rate_delay_ns);
}

static void sxsu_update_rate_limits_sync(struct sxsu_policy *sg_policy)
{
	/*
	 * Serialize with the rate limit stores, so a stale tunable value is
	 * not used for this policy (same as sugov_update_rate_limit_us_sync()).
	 */
	guard(mutex)(&sg_policy->tunables->attr_set.update_lock);

	sxsu_update_rate_limits(sg_policy);
}

static bool sxsu_should_update_freq(struct sxsu_policy *sg_policy, u64 time)
{
	s64 delta_ns;

	/* See sugov_should_update_freq() for why remote updates stop here. */
	if (!cpufreq_this_cpu_can_update(sg_policy->policy))
		return false;

	if (unlikely(sg_policy->limits_changed)) {
		sg_policy->limits_changed = false;
		sg_policy->need_freq_update = true;
		return true;
	}

	delta_ns = time - sg_policy->last_freq_update_time;

	return delta_ns >= sg_policy->min_rate_limit_ns;
}

static bool sxsu_up_down_rate_limit(struct sxsu_policy *sg_policy, u64 time,
				    unsigned int next_freq)
{
	s64 delta_ns = time - sg_policy->last_freq_update_time;

	if (next_freq > sg_policy->next_freq &&
	    delta_ns < sg_policy->up_rate_delay_ns)
		return true;

	if (next_freq < sg_policy->next_freq &&
	    delta_ns < sg_policy->down_rate_delay_ns)
		return true;

	return false;
}

static bool sxsu_update_next_freq(struct sxsu_policy *sg_policy, u64 time,
				  unsigned int next_freq)
{
	if (sg_policy->need_freq_update) {
		sg_policy->need_freq_update = false;
		/*
		 * The policy limits have changed. Skip the driver call only if
		 * the frequency is unchanged and the driver does not ask for
		 * every limits update.
		 */
		if (sg_policy->next_freq == next_freq &&
		    !cpufreq_driver_test_flags(CPUFREQ_NEED_UPDATE_LIMITS))
			return false;
	} else {
		if (sg_policy->next_freq == next_freq)
			return false;

		if (sxsu_up_down_rate_limit(sg_policy, time, next_freq)) {
			/*
			 * The change was not applied: drop the cached raw
			 * frequency so the next update recomputes it.
			 */
			sg_policy->cached_raw_freq = sg_policy->prev_cached_raw_freq;
			return false;
		}
	}

	sg_policy->next_freq = next_freq;
	sg_policy->last_freq_update_time = time;

	return true;
}

static void sxsu_deferred_update(struct sxsu_policy *sg_policy)
{
	if (!sg_policy->work_in_progress) {
		sg_policy->work_in_progress = true;
		irq_work_queue(&sg_policy->irq_work);
	}
}

static __always_inline
unsigned long sxsu_capacity_ref_freq(struct cpufreq_policy *policy)
{
	unsigned int freq = arch_scale_freq_ref(policy->cpu);

	if (freq)
		return freq;

	if (arch_scale_freq_invariant())
		return policy->cpuinfo.max_freq;

	/* 25% margin over the current frequency, as in schedutil. */
	return policy->cur + (policy->cur >> 2);
}

/*
 * Headroom over the utilization, chosen by how loaded the CPU is.
 * schedutil always adds 25% (map_util_perf()).
 */
static inline unsigned long sxsu_map_util_perf(unsigned long util,
					       unsigned long max)
{
	if (util >= (max >> 2))
		return util + (util >> 2);		/* x1.25 */

	if (util >= (max >> 3))
		return util + (util >> 3) + (util >> 4);	/* x1.1875 */

	return util + (util >> 3);			/* x1.125 */
}

static unsigned int sxsu_get_next_freq(struct sxsu_policy *sg_policy,
				       unsigned long util, unsigned long max)
{
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned int freq;
	unsigned long next_freq = 0;

	freq = sxsu_capacity_ref_freq(policy);
	util = sxsu_map_util_perf(util, max);
	trace_android_vh_map_util_freq(util, freq, max, &next_freq, policy,
			&sg_policy->need_freq_update);
	if (next_freq)
		freq = next_freq;
	else
		freq = map_util_freq(util, freq, max);

	if (freq == sg_policy->cached_raw_freq && !sg_policy->need_freq_update)
		return sg_policy->next_freq;

	sg_policy->prev_cached_raw_freq = sg_policy->cached_raw_freq;
	sg_policy->cached_raw_freq = freq;
	return cpufreq_driver_resolve_freq(policy, freq);
}

static void sxsu_get_util(struct sxsu_cpu *sg_cpu)
{
	unsigned long util = cpu_util_cfs_boost(sg_cpu->cpu);
	struct rq *rq = cpu_rq(sg_cpu->cpu);

	sg_cpu->bw_dl = cpu_bw_dl(rq);
	sg_cpu->util = effective_cpu_util(sg_cpu->cpu, util,
					  FREQUENCY_UTIL, NULL);
}

static bool sxsu_iowait_reset(struct sxsu_cpu *sg_cpu, u64 time,
			      bool set_iowait_boost)
{
	s64 delta_ns = time - sg_cpu->last_update;

	/* Reset boost only if a tick has elapsed since last request */
	if (delta_ns <= TICK_NSEC)
		return false;

	sg_cpu->iowait_boost = set_iowait_boost ? IOWAIT_BOOST_MIN : 0;
	sg_cpu->iowait_boost_pending = set_iowait_boost;

	return true;
}

static void sxsu_iowait_boost(struct sxsu_cpu *sg_cpu, u64 time,
			      unsigned int flags)
{
	bool set_iowait_boost = flags & SCHED_CPUFREQ_IOWAIT;

	/* Reset boost if the CPU appears to have been idle enough */
	if (sg_cpu->iowait_boost &&
	    sxsu_iowait_reset(sg_cpu, time, set_iowait_boost))
		return;

	/* Boost only tasks waking up after IO */
	if (!set_iowait_boost)
		return;

	/* Ensure boost doubles only one time at each request */
	if (sg_cpu->iowait_boost_pending)
		return;
	sg_cpu->iowait_boost_pending = true;

	/* Double the boost at each request */
	if (sg_cpu->iowait_boost) {
		sg_cpu->iowait_boost =
			min_t(unsigned int, sg_cpu->iowait_boost << 1, SCHED_CAPACITY_SCALE);
		return;
	}

	/* First wakeup after IO: start with minimum boost */
	sg_cpu->iowait_boost = IOWAIT_BOOST_MIN;
}

static void sxsu_iowait_apply(struct sxsu_cpu *sg_cpu, u64 time,
			      unsigned long max_cap)
{
	unsigned long boost;

	/* No boost currently required */
	if (!sg_cpu->iowait_boost)
		return;

	/* Reset boost if the CPU appears to have been idle enough */
	if (sxsu_iowait_reset(sg_cpu, time, false))
		return;

	if (!sg_cpu->iowait_boost_pending) {
		/*
		 * No boost pending: decay to 7/16 (schedutil uses 1/2) and
		 * drop it once it would fall to the minimum.
		 */
		if (sg_cpu->iowait_boost <= IOWAIT_BOOST_MIN) {
			sg_cpu->iowait_boost = 0;
			return;
		}
		sg_cpu->iowait_boost = max_t(unsigned int,
					     (sg_cpu->iowait_boost >> 1) -
					     (sg_cpu->iowait_boost >> 4),
					     IOWAIT_BOOST_MIN);
	}

	sg_cpu->iowait_boost_pending = false;

	/*
	 * sg_cpu->util is already in capacity scale; convert iowait_boost
	 * into the same scale so we can compare.
	 */
	boost = (sg_cpu->iowait_boost * max_cap) >> SCHED_CAPACITY_SHIFT;
	boost = uclamp_rq_util_with(cpu_rq(sg_cpu->cpu), boost, NULL);
	if (sg_cpu->util < boost)
		sg_cpu->util = boost;
}

#ifdef CONFIG_NO_HZ_COMMON
static bool sxsu_cpu_is_busy(struct sxsu_cpu *sg_cpu)
{
	unsigned long idle_calls = tick_nohz_get_idle_calls_cpu(sg_cpu->cpu);
	bool ret = idle_calls == sg_cpu->saved_idle_calls;

	sg_cpu->saved_idle_calls = idle_calls;
	return ret;
}
#else
static inline bool sxsu_cpu_is_busy(struct sxsu_cpu *sg_cpu) { return false; }
#endif /* CONFIG_NO_HZ_COMMON */

/*
 * Make sxsu_should_update_freq() ignore the rate limit when DL
 * has increased the utilization.
 */
static inline void sxsu_ignore_dl_rate_limit(struct sxsu_cpu *sg_cpu)
{
	if (cpu_bw_dl(cpu_rq(sg_cpu->cpu)) > sg_cpu->bw_dl)
		sg_cpu->sg_policy->limits_changed = true;
}

static inline bool sxsu_update_single_common(struct sxsu_cpu *sg_cpu,
					     u64 time, unsigned long max_cap,
					     unsigned int flags)
{
	sxsu_iowait_boost(sg_cpu, time, flags);
	sg_cpu->last_update = time;

	sxsu_ignore_dl_rate_limit(sg_cpu);

	if (!sxsu_should_update_freq(sg_cpu->sg_policy, time))
		return false;

	sxsu_get_util(sg_cpu);
	sxsu_iowait_apply(sg_cpu, time, max_cap);

	return true;
}

static void sxsu_update_single_freq(struct update_util_data *hook, u64 time,
				    unsigned int flags)
{
	struct sxsu_cpu *sg_cpu = container_of(hook, struct sxsu_cpu, update_util);
	struct sxsu_policy *sg_policy = sg_cpu->sg_policy;
	unsigned int cached_freq = sg_policy->cached_raw_freq;
	unsigned long max_cap;
	unsigned int next_f;

	max_cap = arch_scale_cpu_capacity(sg_cpu->cpu);

	if (!sxsu_update_single_common(sg_cpu, time, max_cap, flags))
		return;

	next_f = sxsu_get_next_freq(sg_policy, sg_cpu->util, max_cap);
	/*
	 * Do not reduce the frequency if the CPU has not been idle
	 * recently, as the reduction is likely to be premature then.
	 *
	 * Except when the rq is capped by uclamp_max.
	 */
	if (!uclamp_rq_is_capped(cpu_rq(sg_cpu->cpu)) &&
	    sxsu_cpu_is_busy(sg_cpu) && next_f < sg_policy->next_freq &&
	    !sg_policy->need_freq_update) {
		next_f = sg_policy->next_freq;

		/* Restore cached freq as next_freq has changed */
		sg_policy->cached_raw_freq = cached_freq;
	}

	if (!sxsu_update_next_freq(sg_policy, time, next_f))
		return;

	/*
	 * This code runs under rq->lock for the target CPU, so it won't run
	 * concurrently on two different CPUs for the same target and it is not
	 * necessary to acquire the lock in the fast switch case.
	 */
	if (sg_policy->policy->fast_switch_enabled) {
		cpufreq_driver_fast_switch(sg_policy->policy, next_f);
	} else {
		raw_spin_lock(&sg_policy->update_lock);
		sxsu_deferred_update(sg_policy);
		raw_spin_unlock(&sg_policy->update_lock);
	}
}

static void sxsu_update_single_perf(struct update_util_data *hook, u64 time,
				    unsigned int flags)
{
	struct sxsu_cpu *sg_cpu = container_of(hook, struct sxsu_cpu, update_util);
	unsigned long prev_util = sg_cpu->util;
	unsigned long max_cap;

	/*
	 * Fall back to the "frequency" path if frequency invariance is not
	 * supported, because the direct mapping between the utilization and
	 * the performance levels depends on the frequency invariance.
	 */
	if (!arch_scale_freq_invariant()) {
		sxsu_update_single_freq(hook, time, flags);
		return;
	}

	max_cap = arch_scale_cpu_capacity(sg_cpu->cpu);

	if (!sxsu_update_single_common(sg_cpu, time, max_cap, flags))
		return;

	/*
	 * Do not reduce the target performance level if the CPU has not been
	 * idle recently, as the reduction is likely to be premature then.
	 *
	 * Except when the rq is capped by uclamp_max.
	 */
	if (!uclamp_rq_is_capped(cpu_rq(sg_cpu->cpu)) &&
	    sxsu_cpu_is_busy(sg_cpu) && sg_cpu->util < prev_util)
		sg_cpu->util = prev_util;

	cpufreq_driver_adjust_perf(sg_cpu->cpu,
				   sxsu_map_util_perf(sg_cpu->bw_dl, max_cap),
				   sxsu_map_util_perf(sg_cpu->util, max_cap),
				   max_cap);

	sg_cpu->sg_policy->last_freq_update_time = time;
}

static unsigned int sxsu_next_freq_shared(struct sxsu_cpu *sg_cpu, u64 time)
{
	struct sxsu_policy *sg_policy = sg_cpu->sg_policy;
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned long util = 0, max_cap;
	unsigned int j;

	max_cap = arch_scale_cpu_capacity(sg_cpu->cpu);

	for_each_cpu(j, policy->cpus) {
		struct sxsu_cpu *j_sg_cpu = &per_cpu(sxsu_cpu, j);

		sxsu_get_util(j_sg_cpu);
		sxsu_iowait_apply(j_sg_cpu, time, max_cap);

		util = max(j_sg_cpu->util, util);
	}

	return sxsu_get_next_freq(sg_policy, util, max_cap);
}

static void
sxsu_update_shared(struct update_util_data *hook, u64 time, unsigned int flags)
{
	struct sxsu_cpu *sg_cpu = container_of(hook, struct sxsu_cpu, update_util);
	struct sxsu_policy *sg_policy = sg_cpu->sg_policy;
	unsigned int next_f;

	raw_spin_lock(&sg_policy->update_lock);

	sxsu_iowait_boost(sg_cpu, time, flags);
	sg_cpu->last_update = time;

	sxsu_ignore_dl_rate_limit(sg_cpu);

	if (sxsu_should_update_freq(sg_policy, time)) {
		next_f = sxsu_next_freq_shared(sg_cpu, time);

		if (!sxsu_update_next_freq(sg_policy, time, next_f))
			goto unlock;

		if (sg_policy->policy->fast_switch_enabled)
			cpufreq_driver_fast_switch(sg_policy->policy, next_f);
		else
			sxsu_deferred_update(sg_policy);
	}
unlock:
	raw_spin_unlock(&sg_policy->update_lock);
}

static void sxsu_work(struct kthread_work *work)
{
	struct sxsu_policy *sg_policy = container_of(work, struct sxsu_policy, work);
	unsigned int freq;
	unsigned long flags;

	/* See sugov_work() for why update_lock is taken here. */
	raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
	freq = sg_policy->next_freq;
	sg_policy->work_in_progress = false;
	raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);

	mutex_lock(&sg_policy->work_lock);
	__cpufreq_driver_target(sg_policy->policy, freq, CPUFREQ_RELATION_L);
	mutex_unlock(&sg_policy->work_lock);
}

static void sxsu_irq_work(struct irq_work *irq_work)
{
	struct sxsu_policy *sg_policy;

	sg_policy = container_of(irq_work, struct sxsu_policy, irq_work);

	kthread_queue_work(&sg_policy->worker, &sg_policy->work);
}

/************************** sysfs interface ************************/

static struct sxsu_tunables *global_tunables;
static DEFINE_MUTEX(global_tunables_lock);

static inline struct sxsu_tunables *to_sxsu_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct sxsu_tunables, attr_set);
}

static ssize_t up_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	struct sxsu_tunables *tunables = to_sxsu_tunables(attr_set);

	return sprintf(buf, "%u\n", tunables->up_rate_limit_us);
}

static ssize_t down_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	struct sxsu_tunables *tunables = to_sxsu_tunables(attr_set);

	return sprintf(buf, "%u\n", tunables->down_rate_limit_us);
}

static void sxsu_tunables_changed(struct gov_attr_set *attr_set)
{
	struct sxsu_policy *sg_policy;

	list_for_each_entry(sg_policy, &attr_set->policy_list, tunables_hook)
		sxsu_update_rate_limits(sg_policy);
}

static ssize_t up_rate_limit_us_store(struct gov_attr_set *attr_set,
				      const char *buf, size_t count)
{
	struct sxsu_tunables *tunables = to_sxsu_tunables(attr_set);
	unsigned int rate_limit_us;

	if (kstrtouint(buf, 10, &rate_limit_us))
		return -EINVAL;

	tunables->up_rate_limit_us = rate_limit_us;
	sxsu_tunables_changed(attr_set);

	return count;
}

static ssize_t down_rate_limit_us_store(struct gov_attr_set *attr_set,
					const char *buf, size_t count)
{
	struct sxsu_tunables *tunables = to_sxsu_tunables(attr_set);
	unsigned int rate_limit_us;

	if (kstrtouint(buf, 10, &rate_limit_us))
		return -EINVAL;

	tunables->down_rate_limit_us = rate_limit_us;
	sxsu_tunables_changed(attr_set);

	return count;
}

static struct governor_attr up_rate_limit_us = __ATTR_RW(up_rate_limit_us);
static struct governor_attr down_rate_limit_us = __ATTR_RW(down_rate_limit_us);

static struct attribute *sxsu_attrs[] = {
	&up_rate_limit_us.attr,
	&down_rate_limit_us.attr,
	NULL
};
ATTRIBUTE_GROUPS(sxsu);

static void sxsu_tunables_free(struct kobject *kobj)
{
	struct gov_attr_set *attr_set = to_gov_attr_set(kobj);

	kfree(to_sxsu_tunables(attr_set));
}

static const struct kobj_type sxsu_tunables_ktype = {
	.default_groups = sxsu_groups,
	.sysfs_ops = &governor_sysfs_ops,
	.release = &sxsu_tunables_free,
};

/********************** cpufreq governor interface *********************/

static struct cpufreq_governor sx_schedutil_gov;

static struct sxsu_policy *sxsu_policy_alloc(struct cpufreq_policy *policy)
{
	struct sxsu_policy *sg_policy;

	sg_policy = kzalloc(sizeof(*sg_policy), GFP_KERNEL);
	if (!sg_policy)
		return NULL;

	sg_policy->policy = policy;
	raw_spin_lock_init(&sg_policy->update_lock);
	return sg_policy;
}

static void sxsu_policy_free(struct sxsu_policy *sg_policy)
{
	kfree(sg_policy);
}

static int sxsu_kthread_create(struct sxsu_policy *sg_policy)
{
	struct task_struct *thread;
	struct sched_attr attr = {
		.size		= sizeof(struct sched_attr),
		.sched_policy	= SCHED_DEADLINE,
		.sched_flags	= SCHED_FLAG_SUGOV,
		.sched_nice	= 0,
		.sched_priority	= 0,
		/*
		 * Fake (unused) bandwidth; workaround to "fix"
		 * priority inheritance.
		 */
		.sched_runtime	=  1000000,
		.sched_deadline = 10000000,
		.sched_period	= 10000000,
	};
	struct cpufreq_policy *policy = sg_policy->policy;
	int ret;

	/* kthread only required for slow path */
	if (policy->fast_switch_enabled)
		return 0;

	kthread_init_work(&sg_policy->work, sxsu_work);
	kthread_init_worker(&sg_policy->worker);
	thread = kthread_create(kthread_worker_fn, &sg_policy->worker,
				"sxsu:%d",
				cpumask_first(policy->related_cpus));
	if (IS_ERR(thread)) {
		pr_err("failed to create sxsu thread: %ld\n", PTR_ERR(thread));
		return PTR_ERR(thread);
	}

	ret = sched_setattr_nocheck(thread, &attr);
	if (ret) {
		kthread_stop(thread);
		pr_warn("%s: failed to set SCHED_DEADLINE\n", __func__);
		return ret;
	}

	sg_policy->thread = thread;
	kthread_bind_mask(thread, policy->related_cpus);
	init_irq_work(&sg_policy->irq_work, sxsu_irq_work);
	mutex_init(&sg_policy->work_lock);

	wake_up_process(thread);

	return 0;
}

static void sxsu_kthread_stop(struct sxsu_policy *sg_policy)
{
	/* kthread only required for slow path */
	if (sg_policy->policy->fast_switch_enabled)
		return;

	kthread_flush_worker(&sg_policy->worker);
	kthread_stop(sg_policy->thread);
	mutex_destroy(&sg_policy->work_lock);
}

static struct sxsu_tunables *sxsu_tunables_alloc(struct sxsu_policy *sg_policy)
{
	struct sxsu_tunables *tunables;

	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (tunables) {
		gov_attr_set_init(&tunables->attr_set, &sg_policy->tunables_hook);
		if (!have_governor_per_policy())
			global_tunables = tunables;
	}
	return tunables;
}

static void sxsu_clear_global_tunables(void)
{
	if (!have_governor_per_policy())
		global_tunables = NULL;
}

static int sxsu_init(struct cpufreq_policy *policy)
{
	struct sxsu_policy *sg_policy;
	struct sxsu_tunables *tunables;
	unsigned int delay_us;
	int ret = 0;

	/* State should be equivalent to EXIT */
	if (policy->governor_data)
		return -EBUSY;

	cpufreq_enable_fast_switch(policy);

	sg_policy = sxsu_policy_alloc(policy);
	if (!sg_policy) {
		ret = -ENOMEM;
		goto disable_fast_switch;
	}

	ret = sxsu_kthread_create(sg_policy);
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

		gov_attr_set_get(&global_tunables->attr_set, &sg_policy->tunables_hook);
		goto out;
	}

	tunables = sxsu_tunables_alloc(sg_policy);
	if (!tunables) {
		ret = -ENOMEM;
		goto stop_kthread;
	}

	delay_us = cpufreq_policy_transition_delay_us(policy);
	tunables->up_rate_limit_us = max_t(unsigned int, delay_us,
					   SXSU_UP_RATE_LIMIT_MIN_US);
	tunables->down_rate_limit_us = max_t(unsigned int, delay_us,
					     SXSU_DOWN_RATE_LIMIT_MIN_US);

	policy->governor_data = sg_policy;
	sg_policy->tunables = tunables;

	ret = kobject_init_and_add(&tunables->attr_set.kobj, &sxsu_tunables_ktype,
				   get_governor_parent_kobj(policy), "%s",
				   sx_schedutil_gov.name);
	if (ret)
		goto fail;

out:
	mutex_unlock(&global_tunables_lock);
	return 0;

fail:
	kobject_put(&tunables->attr_set.kobj);
	policy->governor_data = NULL;
	sxsu_clear_global_tunables();

stop_kthread:
	sxsu_kthread_stop(sg_policy);
	mutex_unlock(&global_tunables_lock);

free_sg_policy:
	sxsu_policy_free(sg_policy);

disable_fast_switch:
	cpufreq_disable_fast_switch(policy);

	pr_err("initialization failed (error %d)\n", ret);
	return ret;
}

static void sxsu_exit(struct cpufreq_policy *policy)
{
	struct sxsu_policy *sg_policy = policy->governor_data;
	struct sxsu_tunables *tunables = sg_policy->tunables;
	unsigned int count;

	mutex_lock(&global_tunables_lock);

	count = gov_attr_set_put(&tunables->attr_set, &sg_policy->tunables_hook);
	policy->governor_data = NULL;
	if (!count)
		sxsu_clear_global_tunables();

	mutex_unlock(&global_tunables_lock);

	sxsu_kthread_stop(sg_policy);
	sxsu_policy_free(sg_policy);
	cpufreq_disable_fast_switch(policy);
}

static int sxsu_start(struct cpufreq_policy *policy)
{
	struct sxsu_policy *sg_policy = policy->governor_data;
	void (*uu)(struct update_util_data *data, u64 time, unsigned int flags);
	unsigned int cpu;

	sxsu_update_rate_limits_sync(sg_policy);
	sg_policy->last_freq_update_time	= 0;
	sg_policy->next_freq			= 0;
	sg_policy->work_in_progress		= false;
	sg_policy->limits_changed		= false;
	sg_policy->cached_raw_freq		= 0;
	sg_policy->prev_cached_raw_freq		= 0;

	sg_policy->need_freq_update = cpufreq_driver_test_flags(CPUFREQ_NEED_UPDATE_LIMITS);

	for_each_cpu(cpu, policy->cpus) {
		struct sxsu_cpu *sg_cpu = &per_cpu(sxsu_cpu, cpu);

		memset(sg_cpu, 0, sizeof(*sg_cpu));
		sg_cpu->cpu			= cpu;
		sg_cpu->sg_policy		= sg_policy;
	}

	if (policy_is_shared(policy))
		uu = sxsu_update_shared;
	else if (policy->fast_switch_enabled && cpufreq_driver_has_adjust_perf())
		uu = sxsu_update_single_perf;
	else
		uu = sxsu_update_single_freq;

	for_each_cpu(cpu, policy->cpus) {
		struct sxsu_cpu *sg_cpu = &per_cpu(sxsu_cpu, cpu);

		cpufreq_add_update_util_hook(cpu, &sg_cpu->update_util, uu);
	}
	return 0;
}

static void sxsu_stop(struct cpufreq_policy *policy)
{
	struct sxsu_policy *sg_policy = policy->governor_data;
	unsigned int cpu;

	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);

	synchronize_rcu();

	if (!policy->fast_switch_enabled) {
		irq_work_sync(&sg_policy->irq_work);
		kthread_cancel_work_sync(&sg_policy->work);
	}
}

static void sxsu_limits(struct cpufreq_policy *policy)
{
	struct sxsu_policy *sg_policy = policy->governor_data;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&sg_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&sg_policy->work_lock);
	}

	sg_policy->limits_changed = true;
}

static struct cpufreq_governor sx_schedutil_gov = {
	.name			= "sx_schedutil",
	.owner			= THIS_MODULE,
	.flags			= CPUFREQ_GOV_DYNAMIC_SWITCHING,
	.init			= sxsu_init,
	.exit			= sxsu_exit,
	.start			= sxsu_start,
	.stop			= sxsu_stop,
	.limits			= sxsu_limits,
};

cpufreq_governor_init(sx_schedutil_gov);
