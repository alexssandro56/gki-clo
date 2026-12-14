// SPDX-License-Identifier: GPL-2.0
/*
 * Aurora charge: optional, conservative relaxation of the thermal input
 * current limit voted by the Xiaomi MCA charging stack.
 *
 * The stock vendor modules lower the charger input current limit (ICL)
 * through mca_vote() with the "mca_thermal" client. When enabled, this
 * driver raises such a thermal ICL vote to at least thermal_icl_min_ma,
 * but only while the battery is cooler than max_batt_temp.
 *
 * It never touches JEITA, voltage (VBUS/VIN), suspend or fuel gauge
 * votes, and it does not patch any vendor module code. Disabled by
 * default; enable with:
 *   echo 1 > /sys/module/aurora_charge/parameters/enabled
 */

#define pr_fmt(fmt) "aurora_charge: " fmt

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "aurora_charge."

#define ICL_MIN_FLOOR_MA	500
#define ICL_MAX_CEIL_MA		4000
#define ICL_IGNORE_BELOW_MA	100
#define TEMP_POLL_MS		10000
#define TEMP_UNKNOWN		INT_MIN

static bool enabled;
static int thermal_icl_min_ma = 3000;
static int max_batt_temp = 410;		/* tenths of a degree C */
static unsigned long overrides;

static int batt_temp = TEMP_UNKNOWN;	/* cached, tenths of a degree C */
static bool probe_registered;
static struct module *probe_owner;
static DEFINE_MUTEX(probe_lock);

static void temp_work_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(temp_work, temp_work_fn);

static void temp_work_fn(struct work_struct *work)
{
	struct power_supply *psy;
	union power_supply_propval val;
	int temp = TEMP_UNKNOWN;

	psy = power_supply_get_by_name("battery");
	if (psy) {
		if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_TEMP,
					       &val))
			temp = val.intval;
		power_supply_put(psy);
	}
	WRITE_ONCE(batt_temp, temp);

	if (READ_ONCE(enabled))
		queue_delayed_work(system_power_efficient_wq, &temp_work,
				   msecs_to_jiffies(TEMP_POLL_MS));
}

static bool name_has_icl(const char *s)
{
	return strstr(s, "icl") || strstr(s, "ICL");
}

/* mca_vote(struct votable *votable, const char *client, bool en, int val) */
static int pre_mca_vote(struct kprobe *p, struct pt_regs *regs)
{
	char client[16], vname[32];
	unsigned long votable = regs->regs[0];
	unsigned long client_ptr = regs->regs[1];
	unsigned long name_ptr;
	int val = (int)regs->regs[3];
	int min_ma, limit, temp;

	if (!READ_ONCE(enabled) || !votable || !client_ptr ||
	    (regs->regs[2] & 0xff) != 1)
		return 0;

	if (strncpy_from_kernel_nofault(client, (void *)client_ptr,
					sizeof(client)) <= 0)
		return 0;
	client[sizeof(client) - 1] = '\0';
	if (strcmp(client, "mca_thermal"))
		return 0;

	/* The votable's first member is its name. */
	if (copy_from_kernel_nofault(&name_ptr, (void *)votable,
				     sizeof(name_ptr)) || !name_ptr)
		return 0;
	if (strncpy_from_kernel_nofault(vname, (void *)name_ptr,
					sizeof(vname)) <= 0)
		return 0;
	vname[sizeof(vname) - 1] = '\0';
	if (!name_has_icl(vname))
		return 0;

	temp = READ_ONCE(batt_temp);
	limit = READ_ONCE(max_batt_temp);
	if (temp == TEMP_UNKNOWN || temp >= limit)
		return 0;

	min_ma = clamp(READ_ONCE(thermal_icl_min_ma), ICL_MIN_FLOOR_MA,
		       ICL_MAX_CEIL_MA);
	if (val < ICL_IGNORE_BELOW_MA || val >= min_ma)
		return 0;

	regs->regs[3] = min_ma;
	overrides++;
	return 0;
}

static struct kprobe mca_vote_kp = {
	.symbol_name = "mca_vote",
	.pre_handler = pre_mca_vote,
};

static void try_register_probe(void)
{
	int ret;

	mutex_lock(&probe_lock);
	if (probe_registered)
		goto out;

	mca_vote_kp.addr = NULL;
	mca_vote_kp.flags = 0;
	ret = register_kprobe(&mca_vote_kp);
	if (ret)
		goto out;

	preempt_disable();
	probe_owner = __module_address((unsigned long)mca_vote_kp.addr);
	preempt_enable();
	probe_registered = true;
	pr_info("hooked mca_vote\n");
out:
	mutex_unlock(&probe_lock);
}

static int aurora_charge_module_notify(struct notifier_block *nb,
				       unsigned long action, void *data)
{
	struct module *mod = data;

	switch (action) {
	case MODULE_STATE_LIVE:
		try_register_probe();
		break;
	case MODULE_STATE_GOING:
		mutex_lock(&probe_lock);
		if (probe_registered && probe_owner == mod) {
			unregister_kprobe(&mca_vote_kp);
			probe_registered = false;
			probe_owner = NULL;
		}
		mutex_unlock(&probe_lock);
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block aurora_charge_module_nb = {
	.notifier_call = aurora_charge_module_notify,
};

static int enabled_set(const char *buf, const struct kernel_param *kp)
{
	int ret = param_set_bool(buf, kp);

	if (ret)
		return ret;
	if (READ_ONCE(enabled)) {
		try_register_probe();
		mod_delayed_work(system_power_efficient_wq, &temp_work, 0);
	} else {
		WRITE_ONCE(batt_temp, TEMP_UNKNOWN);
	}
	return 0;
}

static const struct kernel_param_ops enabled_ops = {
	.set = enabled_set,
	.get = param_get_bool,
};

module_param_cb(enabled, &enabled_ops, &enabled, 0644);
MODULE_PARM_DESC(enabled, "Relax thermal ICL votes (default off)");
module_param(thermal_icl_min_ma, int, 0644);
MODULE_PARM_DESC(thermal_icl_min_ma, "Lowest thermal ICL kept, mA (500-4000)");
module_param(max_batt_temp, int, 0644);
MODULE_PARM_DESC(max_batt_temp, "No override at/above this battery temp, 0.1 C");
module_param(overrides, ulong, 0444);
MODULE_PARM_DESC(overrides, "Number of thermal ICL votes raised");

static int __init aurora_charge_init(void)
{
	register_module_notifier(&aurora_charge_module_nb);
	try_register_probe();
	if (enabled)
		queue_delayed_work(system_power_efficient_wq, &temp_work, 0);
	return 0;
}
late_initcall(aurora_charge_init);
