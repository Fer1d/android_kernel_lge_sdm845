// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2018-2019 Sultan Alsawaf <sultan@kerneltoast.com>.
 */

#define pr_fmt(fmt) "cpu_input_boost: " fmt

#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/input.h>
#include <linux/kthread.h>
#include <linux/moduleparam.h>
#include <linux/msm_drm_notify.h>
#include <linux/slab.h>
#include <linux/version.h>

/* The sched_param struct is located elsewhere in newer kernels */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 10, 0)
#include <uapi/linux/sched/types.h>
#endif

static unsigned int input_boost_freq_lp __read_mostly =
	CONFIG_INPUT_BOOST_FREQ_LP;
static unsigned int input_boost_freq_hp __read_mostly =
	CONFIG_INPUT_BOOST_FREQ_PERF;
static unsigned int max_boost_freq_lp __read_mostly =
	CONFIG_MAX_BOOST_FREQ_LP;
static unsigned int max_boost_freq_hp __read_mostly =
	CONFIG_MAX_BOOST_FREQ_PERF;
static unsigned int cpu_freq_min_little __read_mostly =
	CONFIG_CPU_FREQ_MIN_LP;
static unsigned int cpu_freq_min_big __read_mostly =
	CONFIG_CPU_FREQ_MIN_PERF;

static unsigned short input_boost_duration __read_mostly =
	CONFIG_INPUT_BOOST_DURATION_MS;
static unsigned short wake_boost_duration __read_mostly =
	CONFIG_WAKE_BOOST_DURATION_MS;

#ifndef CONFIG_LGE_PERF_INPUT_COMPAT
module_param(input_boost_freq_lp, uint, 0644);
module_param(input_boost_freq_hp, uint, 0644);
module_param(input_boost_duration, short, 0644);
#endif
module_param(max_boost_freq_lp, uint, 0644);
module_param(max_boost_freq_hp, uint, 0644);
module_param(cpu_freq_min_little, uint, 0644);
module_param(cpu_freq_min_big, uint, 0644);

module_param(wake_boost_duration, short, 0644);

/* Available bits for boost state */
enum {
	SCREEN_OFF,
	INPUT_BOOST,
	MAX_BOOST,
	SUB_BOOST,
};

struct boost_drv {
	struct delayed_work input_unboost;
	struct delayed_work max_unboost;
	struct notifier_block cpu_notif;
	struct notifier_block msm_drm_notif;
	wait_queue_head_t boost_waitq;
	atomic_long_t max_boost_expires;
	unsigned long state;
	unsigned long last_input_jiffies;
};

static void input_unboost_worker(struct work_struct *work);
static void max_unboost_worker(struct work_struct *work);

static struct boost_drv boost_drv_g __read_mostly = {
	.input_unboost = __DELAYED_WORK_INITIALIZER(boost_drv_g.input_unboost,
						    input_unboost_worker, 0),
	.max_unboost = __DELAYED_WORK_INITIALIZER(boost_drv_g.max_unboost,
						  max_unboost_worker, 0),
	.boost_waitq = __WAIT_QUEUE_HEAD_INITIALIZER(boost_drv_g.boost_waitq)
};

#ifdef CONFIG_LGE_PERF_INPUT_COMPAT
/* Use the stock input cadence without registering a second input handler. */
#define INPUT_INTERVAL_MS	40
#define PRIMARY_BOOST_MS	200

static DEFINE_SPINLOCK(input_lock);
static unsigned long input_expires, last_kick;
static unsigned int preceding_ms;
static unsigned int sub_freq_lp, sub_freq_hp;

struct input_votes {
	unsigned int freq[NR_CPUS];
	unsigned int *lp, *hp;
};

static struct input_votes primary = {
	.lp = &input_boost_freq_lp, .hp = &input_boost_freq_hp,
};
static struct input_votes secondary = {
	.lp = &sub_freq_lp, .hp = &sub_freq_hp,
};

#ifdef CONFIG_LGE_PERF_STATS
static unsigned long primary_starts, secondary_starts;

static int get_input_stats(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "primary=%lu secondary=%lu",
			 READ_ONCE(primary_starts),
			 READ_ONCE(secondary_starts));
}

static int reject_input_stats(const char *buf, const struct kernel_param *kp)
{
	return -EPERM;
}

static const struct kernel_param_ops input_stats_ops = {
	.set = reject_input_stats,
	.get = get_input_stats,
};
module_param_cb(input_stats, &input_stats_ops, NULL, 0444);
#endif

/* Called with input_lock held. A pending expiry may safely run later. */
static void reset_input_boost(struct boost_drv *b)
{
	clear_bit(SUB_BOOST, &b->state);
	if (test_and_clear_bit(INPUT_BOOST, &b->state))
		wake_up(&b->boost_waitq);
}

static unsigned int cluster_vote(const unsigned int *freq,
				 const struct cpumask *mask)
{
	unsigned int cpu, floor = 0;

	for_each_cpu(cpu, mask)
		floor = max(floor, freq[cpu]);
	return floor;
}

/* Built-in parameter writes are serialized by the module parameter lock. */
static int set_input_freq(const char *buf, const struct kernel_param *kp)
{
	struct input_votes *votes = kp->arg;
	unsigned int freq[NR_CPUS] = { 0 }, cpu, value;
	unsigned long flags;
	char *list, *next, *pair, *id;

	if (!strnchr(buf, PAGE_SIZE, ':')) {
		if (kstrtouint(buf, 10, &value))
			return -EINVAL;
		for_each_possible_cpu(cpu)
			freq[cpu] = value;
	} else {
		memcpy(freq, votes->freq, sizeof(freq));
		list = kstrdup(buf, GFP_KERNEL);
		if (!list)
			return -ENOMEM;
		next = list;
		while ((pair = strsep(&next, " \t\n"))) {
			if (!*pair)
				continue;
			id = strsep(&pair, ":");
			if (!pair || kstrtouint(id, 10, &cpu) ||
			    cpu >= nr_cpu_ids || !cpu_possible(cpu) ||
			    kstrtouint(pair, 10, &freq[cpu])) {
				kfree(list);
				return -EINVAL;
			}
		}
		kfree(list);
	}

	memcpy(votes->freq, freq, sizeof(freq));
	spin_lock_irqsave(&input_lock, flags);
	*votes->lp = cluster_vote(freq, cpu_lp_mask);
	*votes->hp = cluster_vote(freq, cpu_perf_mask);
	reset_input_boost(&boost_drv_g);
	spin_unlock_irqrestore(&input_lock, flags);
	return 0;
}

static int get_input_freq(char *buf, const struct kernel_param *kp)
{
	struct input_votes *votes = kp->arg;
	unsigned int cpu;
	int len = 0;

	for_each_possible_cpu(cpu)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%u:%u ",
				 cpu, votes->freq[cpu]);
	return len;
}

/* Keep writes through the native per-cluster knobs visible to the old ABI. */
static int set_cluster_freq(const char *buf, const struct kernel_param *kp)
{
	const struct cpumask *mask = kp->arg == primary.lp ?
				     cpu_lp_mask : cpu_perf_mask;
	unsigned int cpu, value;
	unsigned long flags;

	if (kstrtouint(buf, 10, &value))
		return -EINVAL;
	for_each_cpu(cpu, mask)
		primary.freq[cpu] = value;
	spin_lock_irqsave(&input_lock, flags);
	*(unsigned int *)kp->arg = value;
	reset_input_boost(&boost_drv_g);
	spin_unlock_irqrestore(&input_lock, flags);
	return 0;
}

static int set_input_ms(const char *buf, const struct kernel_param *kp)
{
	unsigned long flags;
	unsigned short ms;

	if (kstrtou16(buf, 10, &ms))
		return -EINVAL;
	spin_lock_irqsave(&input_lock, flags);
	input_boost_duration = ms;
	reset_input_boost(&boost_drv_g);
	spin_unlock_irqrestore(&input_lock, flags);
	return 0;
}

static const struct kernel_param_ops input_freq_ops = {
	.set = set_input_freq, .get = get_input_freq,
};
static const struct kernel_param_ops cluster_freq_ops = {
	.set = set_cluster_freq, .get = param_get_uint,
};
static const struct kernel_param_ops input_ms_ops = {
	.set = set_input_ms, .get = param_get_ushort,
};
module_param_cb(input_boost_freq_lp, &cluster_freq_ops,
		&input_boost_freq_lp, 0644);
module_param_cb(input_boost_freq_hp, &cluster_freq_ops,
		&input_boost_freq_hp, 0644);
module_param_cb(input_boost_duration, &input_ms_ops,
		&input_boost_duration, 0644);
__module_param_call("cpu_boost.", input_boost_freq, &input_freq_ops,
		    &primary, 0644, -1, 0);
__module_param_call("cpu_boost.", sub_boost_freq, &input_freq_ops,
		    &secondary, 0644, -1, 0);
__module_param_call("cpu_boost.", input_boost_ms, &input_ms_ops,
		    &input_boost_duration, 0644, -1, 0);
#endif

static unsigned int get_input_boost_freq(struct cpufreq_policy *policy)
{
	bool little = cpumask_test_cpu(policy->cpu, cpu_lp_mask);
	unsigned int freq = little ? input_boost_freq_lp : input_boost_freq_hp;

#ifdef CONFIG_LGE_PERF_INPUT_COMPAT
	if (test_bit(SUB_BOOST, &boost_drv_g.state))
		freq = little ? sub_freq_lp : sub_freq_hp;
#endif
	freq = max(freq, little ? cpu_freq_min_little : cpu_freq_min_big);
	return min(freq, policy->max);
}

static unsigned int get_max_boost_freq(struct cpufreq_policy *policy)
{
	unsigned int freq;

	if (cpumask_test_cpu(policy->cpu, cpu_lp_mask))
		freq = max(max_boost_freq_lp, cpu_freq_min_little);
	else
		freq = max(max_boost_freq_hp, cpu_freq_min_big);

	return min(freq, policy->max);
}

static unsigned int get_min_freq(struct cpufreq_policy *policy)
{
	unsigned int freq;

	if (cpumask_test_cpu(policy->cpu, cpu_lp_mask))
		freq = cpu_freq_min_little;
	else
		freq = cpu_freq_min_big;

	return max(freq, policy->cpuinfo.min_freq);
}

static void update_online_cpu_policy(void)
{
	unsigned int cpu;

	/* Only one CPU from each cluster needs to be updated */
	get_online_cpus();
	cpu = cpumask_first_and(cpu_lp_mask, cpu_online_mask);
	cpufreq_update_policy(cpu);
	cpu = cpumask_first_and(cpu_perf_mask, cpu_online_mask);
	cpufreq_update_policy(cpu);
	put_online_cpus();
}

bool should_kick_frame_boost(unsigned long timeout_ms)
{
	struct boost_drv *b = &boost_drv_g;

	return time_before(jiffies, b->last_input_jiffies +
			   msecs_to_jiffies(timeout_ms));
}

static void __cpu_input_boost_kick(struct boost_drv *b)
{
#ifdef CONFIG_LGE_PERF_INPUT_COMPAT
	unsigned long flags, now, delay;

	spin_lock_irqsave(&input_lock, flags);
	if (test_bit(SCREEN_OFF, &b->state) || !input_boost_duration ||
	    (!input_boost_freq_lp && !input_boost_freq_hp))
		goto out;

	now = jiffies;
	if (!test_bit(INPUT_BOOST, &b->state) ||
	    time_after_eq(now, input_expires)) {
		preceding_ms = 0;
		clear_bit(SUB_BOOST, &b->state);
		set_bit(INPUT_BOOST, &b->state);
#ifdef CONFIG_LGE_PERF_STATS
		primary_starts++;
#endif
		wake_up(&b->boost_waitq);
	} else {
		if (time_before(now, last_kick +
				msecs_to_jiffies(INPUT_INTERVAL_MS)))
			goto out;
		if ((sub_freq_lp || sub_freq_hp) &&
		    preceding_ms < PRIMARY_BOOST_MS) {
			preceding_ms += INPUT_INTERVAL_MS;
			if (preceding_ms >= PRIMARY_BOOST_MS) {
				set_bit(SUB_BOOST, &b->state);
#ifdef CONFIG_LGE_PERF_STATS
				secondary_starts++;
#endif
				wake_up(&b->boost_waitq);
			}
		}
	}
	last_kick = now;
	delay = msecs_to_jiffies(input_boost_duration);
	input_expires = now + delay;
	mod_delayed_work(system_unbound_wq, &b->input_unboost, delay);
out:
	spin_unlock_irqrestore(&input_lock, flags);
#else
	if (test_bit(SCREEN_OFF, &b->state))
		return;

	if (!input_boost_duration)
		return;

	set_bit(INPUT_BOOST, &b->state);
	if (!mod_delayed_work(system_unbound_wq, &b->input_unboost,
			      msecs_to_jiffies(input_boost_duration)))
		wake_up(&b->boost_waitq);
#endif
}

void cpu_input_boost_kick(void)
{
	struct boost_drv *b = &boost_drv_g;

	__cpu_input_boost_kick(b);
}

static void __cpu_input_boost_kick_max(struct boost_drv *b,
				       unsigned int duration_ms)
{
	unsigned long boost_jiffies = msecs_to_jiffies(duration_ms);
	unsigned long curr_expires, new_expires;

	if (test_bit(SCREEN_OFF, &b->state))
		return;

	do {
		curr_expires = atomic_long_read(&b->max_boost_expires);
		new_expires = jiffies + boost_jiffies;

		/* Skip this boost if there's a longer boost in effect */
		if (time_after(curr_expires, new_expires))
			return;
	} while (atomic_long_cmpxchg(&b->max_boost_expires, curr_expires,
				     new_expires) != curr_expires);

	set_bit(MAX_BOOST, &b->state);
	if (!mod_delayed_work(system_unbound_wq, &b->max_unboost,
			      boost_jiffies))
		wake_up(&b->boost_waitq);
}

void cpu_input_boost_kick_max(unsigned int duration_ms)
{
	struct boost_drv *b = &boost_drv_g;

	__cpu_input_boost_kick_max(b, duration_ms);
}

static void input_unboost_worker(struct work_struct *work)
{
	struct boost_drv *b = container_of(to_delayed_work(work),
					   typeof(*b), input_unboost);

#ifdef CONFIG_LGE_PERF_INPUT_COMPAT
	unsigned long flags;

	spin_lock_irqsave(&input_lock, flags);
	/* A newer input may already have rearmed this work. */
	if (time_after_eq(jiffies, input_expires))
		reset_input_boost(b);
	spin_unlock_irqrestore(&input_lock, flags);
#else
	clear_bit(INPUT_BOOST, &b->state);
	wake_up(&b->boost_waitq);
#endif
}

static void max_unboost_worker(struct work_struct *work)
{
	struct boost_drv *b = container_of(to_delayed_work(work),
					   typeof(*b), max_unboost);

	clear_bit(MAX_BOOST, &b->state);
	wake_up(&b->boost_waitq);
}

static int cpu_thread(void *data)
{
	static const struct sched_param sched_max_rt_prio = {
		.sched_priority = MAX_RT_PRIO - 1
	};
	struct boost_drv *b = data;
	unsigned long old_state = 0;

	sched_setscheduler_nocheck(current, SCHED_FIFO, &sched_max_rt_prio);

	while (1) {
		bool should_stop = false;
		unsigned long curr_state;

		wait_event(b->boost_waitq,
			(curr_state = READ_ONCE(b->state)) != old_state ||
			(should_stop = kthread_should_stop()));

		if (should_stop)
			break;

		old_state = curr_state;
		update_online_cpu_policy();
	}

	return 0;
}

static int cpu_notifier_cb(struct notifier_block *nb, unsigned long action,
			   void *data)
{
	struct boost_drv *b = container_of(nb, typeof(*b), cpu_notif);
	struct cpufreq_policy *policy = data;
	unsigned int floor;
#ifdef CONFIG_LGE_PERF_INPUT_COMPAT
	unsigned long flags;
#endif

	if (action != CPUFREQ_ADJUST)
		return NOTIFY_OK;

#ifdef CONFIG_LGE_PERF_INPUT_COMPAT
	spin_lock_irqsave(&input_lock, flags);
#endif
	if (test_bit(SCREEN_OFF, &b->state))
		floor = get_min_freq(policy);
	else if (test_bit(MAX_BOOST, &b->state))
		floor = get_max_boost_freq(policy);
	else if (test_bit(INPUT_BOOST, &b->state))
		floor = get_input_boost_freq(policy);
	else
		floor = get_min_freq(policy);
#ifdef CONFIG_LGE_PERF_INPUT_COMPAT
	spin_unlock_irqrestore(&input_lock, flags);
#endif

	if (IS_ENABLED(CONFIG_LGE_PERF_POLICY_MIN))
		floor = min(max(policy->min, floor), policy->max);
	policy->min = floor;
	return NOTIFY_OK;
}

static int msm_drm_notifier_cb(struct notifier_block *nb,
			       unsigned long action, void *data)
{
	struct boost_drv *b = container_of(nb, typeof(*b), msm_drm_notif);
	int *blank = ((struct msm_drm_notifier *)data)->data;

	/* Parse framebuffer blank events as soon as they occur */
	if (action != MSM_DRM_EARLY_EVENT_BLANK)
		return NOTIFY_OK;

	/* Boost when the screen turns on and unboost when it turns off */
	if (*blank == MSM_DRM_BLANK_UNBLANK) {
		clear_bit(SCREEN_OFF, &b->state);
		__cpu_input_boost_kick_max(b, wake_boost_duration);
	} else {
#ifdef CONFIG_LGE_PERF_INPUT_COMPAT
		unsigned long flags;

		spin_lock_irqsave(&input_lock, flags);
		set_bit(SCREEN_OFF, &b->state);
		reset_input_boost(b);
		spin_unlock_irqrestore(&input_lock, flags);
#else
		set_bit(SCREEN_OFF, &b->state);
#endif
		wake_up(&b->boost_waitq);
	}

	return NOTIFY_OK;
}

static void cpu_input_boost_input_event(struct input_handle *handle,
					unsigned int type, unsigned int code,
					int value)
{
	struct boost_drv *b = handle->handler->private;

	__cpu_input_boost_kick(b);

	b->last_input_jiffies = jiffies;
}

static int cpu_input_boost_input_connect(struct input_handler *handler,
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
	handle->name = "cpu_input_boost_handle";

	ret = input_register_handle(handle);
	if (ret)
		goto free_handle;

	ret = input_open_device(handle);
	if (ret)
		goto unregister_handle;

	return 0;

unregister_handle:
	input_unregister_handle(handle);
free_handle:
	kfree(handle);
	return ret;
}

static void cpu_input_boost_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id cpu_input_boost_ids[] = {
	/* Multi-touch touchscreen */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] =
			BIT_MASK(ABS_MT_POSITION_X) |
			BIT_MASK(ABS_MT_POSITION_Y) }
	},
	/* Touchpad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_KEYBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.keybit = { [BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH) },
		.absbit = { [BIT_WORD(ABS_X)] =
			BIT_MASK(ABS_X) | BIT_MASK(ABS_Y) }
	},
	/* Keypad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) }
	},
	{ }
};

static struct input_handler cpu_input_boost_input_handler = {
	.event		= cpu_input_boost_input_event,
	.connect	= cpu_input_boost_input_connect,
	.disconnect	= cpu_input_boost_input_disconnect,
	.name		= "cpu_input_boost_handler",
	.id_table	= cpu_input_boost_ids
};

static int __init cpu_input_boost_init(void)
{
	struct boost_drv *b = &boost_drv_g;
	struct task_struct *thread;
	int ret;

#ifdef CONFIG_LGE_PERF_INPUT_COMPAT
	unsigned int cpu;

	/* Seed nonzero build defaults unless a boot parameter set the votes. */
	cpu = cpumask_first(cpu_lp_mask);
	if (cpu < nr_cpu_ids && !cluster_vote(primary.freq, cpu_lp_mask))
		primary.freq[cpu] = input_boost_freq_lp;
	cpu = cpumask_first(cpu_perf_mask);
	if (cpu < nr_cpu_ids && !cluster_vote(primary.freq, cpu_perf_mask))
		primary.freq[cpu] = input_boost_freq_hp;
#endif
	b->cpu_notif.notifier_call = cpu_notifier_cb;
	b->cpu_notif.priority = INT_MAX - 2;
	ret = cpufreq_register_notifier(&b->cpu_notif, CPUFREQ_POLICY_NOTIFIER);
	if (ret) {
		pr_err("Failed to register cpufreq notifier, err: %d\n", ret);
		return ret;
	}

	cpu_input_boost_input_handler.private = b;
	ret = input_register_handler(&cpu_input_boost_input_handler);
	if (ret) {
		pr_err("Failed to register input handler, err: %d\n", ret);
		goto unregister_cpu_notif;
	}

	b->msm_drm_notif.notifier_call = msm_drm_notifier_cb;
	b->msm_drm_notif.priority = INT_MAX;
	ret = msm_drm_register_client(&b->msm_drm_notif);
	if (ret) {
		pr_err("Failed to register msm_drm notifier, err: %d\n", ret);
		goto unregister_handler;
	}

	thread = kthread_run_perf_critical(cpu_thread, b, "cpu_boostd");
	if (IS_ERR(thread)) {
		ret = PTR_ERR(thread);
		pr_err("Failed to start CPU boost thread, err: %d\n", ret);
		goto unregister_drm_notif;
	}

	return 0;

unregister_drm_notif:
	msm_drm_unregister_client(&b->msm_drm_notif);
unregister_handler:
	input_unregister_handler(&cpu_input_boost_input_handler);
unregister_cpu_notif:
	cpufreq_unregister_notifier(&b->cpu_notif, CPUFREQ_POLICY_NOTIFIER);
	return ret;
}
subsys_initcall(cpu_input_boost_init);
