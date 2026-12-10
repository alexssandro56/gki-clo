// SPDX-License-Identifier: GPL-2.0
/*
 * aurora_saver - screen-off CPU frequency cap for the Aurora CLO kernel
 *
 * While the panel is off the phone only runs background work (sync,
 * notifications, music, location).  Letting the big and prime clusters ramp to
 * 3 GHz+ for that work burns battery for no visible benefit, so this driver
 * adds a FREQ_QOS_MAX request on every cpufreq policy and lowers it while the
 * panel backlight reads 0.  It works on top of whatever governor is running
 * (WALT, schedutil, ...) and needs no userspace support.
 *
 * Screen state is read from a backlight class device (default
 * "panel0-backlight", the POCO F7 panel).  The cap is only armed after that
 * device has been seen lit once, so a wrong name can never cap a running
 * screen.  Any touch or power-key event lifts the cap at once, before the
 * next poll would notice the panel is on again.
 *
 * Design based on onyx_balance by riza (riza220201/poco-f7-kernel), reduced
 * to the battery part: no boot boost, no touch boost.
 *
 * Tunables: /sys/module/aurora_saver/parameters/
 */

#define pr_fmt(fmt) "aurora_saver: " fmt

#include <linux/backlight.h>
#include <linux/cpufreq.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

/* ---- tunables ----------------------------------------------------------- */

static bool enabled = true;
module_param(enabled, bool, 0644);
MODULE_PARM_DESC(enabled, "cap CPU frequency while the screen is off");

/* Policy that contains CPU0 (little cluster). */
static unsigned int little_max_khz = 1200000;
module_param(little_max_khz, uint, 0644);

/* Every other policy except the one with the highest frequency. */
static unsigned int big_max_khz = 1000000;
module_param(big_max_khz, uint, 0644);

/* Policy with the highest cpuinfo.max_freq (prime core). */
static unsigned int prime_max_khz = 1000000;
module_param(prime_max_khz, uint, 0644);

static unsigned int poll_ms = 2000;
module_param(poll_ms, uint, 0644);
MODULE_PARM_DESC(poll_ms, "backlight poll interval (deferrable, min 250)");

static char *backlight_name = "panel0-backlight";
module_param(backlight_name, charp, 0444);
MODULE_PARM_DESC(backlight_name, "backlight class device that tracks the panel");

/* ---- read-only state ---------------------------------------------------- */

static bool capped;
module_param_named(cap_active, capped, bool, 0444);

static bool armed;
module_param_named(backlight_tracks_panel, armed, bool, 0444);

/* ---- freq_qos requests -------------------------------------------------- */

enum { CL_LITTLE, CL_BIG, CL_PRIME };

struct saver_pol {
	struct cpufreq_policy *policy;
	struct freq_qos_request max_req;
};

static DEFINE_MUTEX(saver_lock);
static struct saver_pol pols[NR_CPUS];

static int class_of(struct cpufreq_policy *policy)
{
	unsigned int top = 0;
	int cpu;

	if (cpumask_test_cpu(0, policy->related_cpus))
		return CL_LITTLE;

	for (cpu = 0; cpu < nr_cpu_ids; cpu++)
		if (pols[cpu].policy)
			top = max(top, pols[cpu].policy->cpuinfo.max_freq);

	return policy->cpuinfo.max_freq >= top ? CL_PRIME : CL_BIG;
}

static s32 max_for(struct cpufreq_policy *policy)
{
	if (!capped)
		return FREQ_QOS_MAX_DEFAULT_VALUE;

	switch (class_of(policy)) {
	case CL_LITTLE:
		return little_max_khz;
	case CL_PRIME:
		return prime_max_khz;
	default:
		return big_max_khz;
	}
}

/* Caller holds saver_lock. */
static void apply_requests(void)
{
	int cpu;

	for (cpu = 0; cpu < nr_cpu_ids; cpu++) {
		struct cpufreq_policy *policy = pols[cpu].policy;

		if (policy)
			freq_qos_update_request(&pols[cpu].max_req,
						max_for(policy));
	}
}

/* Caller holds saver_lock. */
static void track_policy(struct cpufreq_policy *policy)
{
	struct saver_pol *p = &pols[policy->cpu];

	if (p->policy)
		return;

	if (freq_qos_add_request(&policy->constraints, &p->max_req,
				 FREQ_QOS_MAX, FREQ_QOS_MAX_DEFAULT_VALUE) < 0)
		return;

	p->policy = policy;
	apply_requests();
}

static int saver_policy_notifier(struct notifier_block *nb,
				 unsigned long event, void *data)
{
	struct cpufreq_policy *policy = data;
	struct saver_pol *p = &pols[policy->cpu];

	mutex_lock(&saver_lock);
	if (event == CPUFREQ_CREATE_POLICY) {
		track_policy(policy);
	} else if (event == CPUFREQ_REMOVE_POLICY && p->policy == policy) {
		freq_qos_remove_request(&p->max_req);
		p->policy = NULL;
	}
	mutex_unlock(&saver_lock);
	return NOTIFY_OK;
}

static struct notifier_block saver_policy_nb = {
	.notifier_call = saver_policy_notifier,
};

/* ---- screen state -------------------------------------------------------- */

static unsigned long wake_grace_until;
static void poll_fn(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(poll_work, poll_fn);

static int backlight_brightness(void)
{
	struct backlight_device *bd;
	int bri;

	bd = backlight_device_get_by_name(backlight_name);
	if (!bd)
		return -1;
	mutex_lock(&bd->ops_lock);
	bri = bd->ops ? backlight_get_brightness(bd) : -1;
	mutex_unlock(&bd->ops_lock);
	put_device(&bd->dev);
	return bri;
}

static void poll_fn(struct work_struct *work)
{
	int bri = backlight_brightness();
	bool want;

	if (bri > 0 && !armed) {
		armed = true;
		pr_info("%s tracks the panel, screen-off cap armed\n",
			backlight_name);
	}

	want = READ_ONCE(enabled) && armed && bri == 0 &&
	       time_after_eq(jiffies, wake_grace_until);

	mutex_lock(&saver_lock);
	if (want != capped) {
		capped = want;
		apply_requests();
	}
	mutex_unlock(&saver_lock);

	queue_delayed_work(system_power_efficient_wq, &poll_work,
			   msecs_to_jiffies(max(READ_ONCE(poll_ms), 250U)));
}

static void wake_fn(struct work_struct *work)
{
	mutex_lock(&saver_lock);
	wake_grace_until = jiffies + HZ;
	if (capped) {
		capped = false;
		apply_requests();
	}
	mutex_unlock(&saver_lock);
	mod_delayed_work(system_power_efficient_wq, &poll_work, HZ);
}
static DECLARE_WORK(wake_work, wake_fn);

/* ---- input: lift the cap as soon as the user touches the phone ---------- */

static void saver_input_event(struct input_handle *handle, unsigned int type,
			      unsigned int code, int value)
{
	if (READ_ONCE(capped) && (type == EV_ABS || type == EV_KEY))
		queue_work(system_highpri_wq, &wake_work);
}

static int saver_input_connect(struct input_handler *handler,
			       struct input_dev *dev,
			       const struct input_device_id *id)
{
	struct input_handle *handle;
	int ret;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "aurora_saver";

	ret = input_register_handle(handle);
	if (ret)
		goto err_free;
	ret = input_open_device(handle);
	if (ret)
		goto err_unregister;
	return 0;

err_unregister:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return ret;
}

static void saver_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id saver_input_ids[] = {
	{	/* touchscreens */
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			 INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] =
			    BIT_MASK(ABS_MT_POSITION_X) },
	},
	{	/* power key */
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			 INPUT_DEVICE_ID_MATCH_KEYBIT,
		.evbit = { BIT_MASK(EV_KEY) },
		.keybit = { [BIT_WORD(KEY_POWER)] = BIT_MASK(KEY_POWER) },
	},
	{ },
};

static struct input_handler saver_input_handler = {
	.event		= saver_input_event,
	.connect	= saver_input_connect,
	.disconnect	= saver_input_disconnect,
	.name		= "aurora_saver",
	.id_table	= saver_input_ids,
};

/* ---- init ---------------------------------------------------------------- */

static int __init aurora_saver_init(void)
{
	int cpu, ret;

	ret = cpufreq_register_notifier(&saver_policy_nb,
					CPUFREQ_POLICY_NOTIFIER);
	if (ret) {
		pr_err("policy notifier registration failed: %d\n", ret);
		return ret;
	}

	/* Pick up policies that already exist (built-in cpufreq drivers). */
	mutex_lock(&saver_lock);
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);

		if (!policy)
			continue;
		if (policy->cpu == cpu)
			track_policy(policy);
		cpufreq_cpu_put(policy);
	}
	mutex_unlock(&saver_lock);

	ret = input_register_handler(&saver_input_handler);
	if (ret)
		pr_err("input handler registration failed: %d\n", ret);

	queue_delayed_work(system_power_efficient_wq, &poll_work, 0);

	pr_info("screen-off cap %u/%u/%u kHz (little/big/prime), armed once %s is seen lit\n",
		little_max_khz, big_max_khz, prime_max_khz, backlight_name);
	return 0;
}
late_initcall(aurora_saver_init);
