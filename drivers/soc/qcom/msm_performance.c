/*
 * Copyright (c) 2014-2018, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/init.h>
#include <linux/notifier.h>
#include <linux/cpu.h>
#include <linux/moduleparam.h>
#include <linux/cpumask.h>
#include <linux/cpufreq.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/tick.h>
#include <trace/events/power.h>
#include <linux/sysfs.h>
#include <linux/module.h>
#include <linux/input.h>
#include <linux/kthread.h>


/* To handle cpufreq min/max request */
struct cpu_status {
	unsigned int min;
	unsigned int max;
};
static DEFINE_PER_CPU(struct cpu_status, cpu_stats) = { .max = UINT_MAX };
static DEFINE_SPINLOCK(vote_lock);
static bool votes_ready;

struct events {
	spinlock_t cpu_hotplug_lock;
	bool cpu_hotplug;
	bool init_success;
};
static struct events events_group;
static struct task_struct *events_notify_thread;

/**************************sysfs start********************************/
#ifdef CONFIG_LGE_PERF_STATS
/* kernel_param_lock() serializes these counters and the vote setters. */
struct vote_stats {
	u64 success;
	u64 withdraw;
	u64 failed;
};
static struct vote_stats min_stats, max_stats;
static u64 policy_failed, rollback_failed;

static void record_vote(bool floor, int ret, const cpumask_t *mask)
{
	struct vote_stats *stats = floor ? &min_stats : &max_stats;
	unsigned int cpu;

	if (ret) {
		stats->failed++;
		return;
	}

	/* Count a successful write once, using the final vote for each CPU. */
	stats->success++;
	for_each_cpu(cpu, mask) {
		const struct cpu_status *st = &per_cpu(cpu_stats, cpu);

		if (floor ? !st->min : st->max == UINT_MAX) {
			stats->withdraw++;
			break;
		}
	}
}

static int get_perf_stats(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE,
		"min_success=%llu min_withdraw=%llu min_failed=%llu\n"
		"max_success=%llu max_withdraw=%llu max_failed=%llu\n"
		"policy_failed=%llu rollback_failed=%llu",
		min_stats.success, min_stats.withdraw, min_stats.failed,
		max_stats.success, max_stats.withdraw, max_stats.failed,
		policy_failed, rollback_failed);
}

/* parse_one() calls .set unconditionally for a boot argument with a value. */
static int reject_perf_stats(const char *buf, const struct kernel_param *kp)
{
	return -EPERM;
}

static const struct kernel_param_ops param_ops_perf_stats = {
	.set = reject_perf_stats,
	.get = get_perf_stats,
};
module_param_cb(perf_stats, &param_ops_perf_stats, NULL, 0444);
#endif

/* Validate the entire CPU:kHz list before publishing any votes. */
static int parse_votes(char *buf, unsigned int *votes, cpumask_t *mask)
{
	char *token, *id;
	unsigned int cpu;

	cpumask_clear(mask);
	while ((token = strsep(&buf, " \t\n"))) {
		if (!*token)
			continue;
		id = strsep(&token, ":");
		if (!token || kstrtouint(id, 10, &cpu) ||
		    cpu >= nr_cpu_ids || !cpu_present(cpu) ||
		    kstrtouint(token, 10, &votes[cpu]))
			return -EINVAL;
		cpumask_set_cpu(cpu, mask);
	}

	return cpumask_empty(mask) ? -EINVAL : 0;
}

/* A vote from an offline sibling still applies to its shared policy. */
static int refresh_policies(const cpumask_t *mask, bool rollback)
{
	struct cpufreq_policy *policy;
	cpumask_t pending;
	unsigned int cpu;
	int ret = 0;

	cpumask_copy(&pending, mask);
	for_each_online_cpu(cpu) {
		if (cpumask_empty(&pending))
			break;
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		if (cpumask_intersects(&pending, policy->related_cpus)) {
			int err;

			cpumask_andnot(&pending, &pending, policy->related_cpus);
			err = cpufreq_update_policy(cpu);
#ifdef CONFIG_LGE_PERF_STATS
			if (err) {
				if (rollback)
					rollback_failed++;
				else
					policy_failed++;
			}
#endif
			if (err && !ret)
				ret = err;
		}
		cpufreq_cpu_put(policy);
	}
	return ret;
}

/* Parameter writes are serialized; the notifier can run concurrently. */
static void swap_votes(const cpumask_t *mask, unsigned int *votes, bool floor)
{
	unsigned int cpu;

	spin_lock(&vote_lock);
	for_each_cpu(cpu, mask) {
		struct cpu_status *st = &per_cpu(cpu_stats, cpu);

		if (floor)
			swap(st->min, votes[cpu]);
		else
			swap(st->max, votes[cpu]);
	}
	spin_unlock(&vote_lock);
}

static int set_cpu_freq(const char *buf, bool floor)
{
	unsigned int *votes;
	cpumask_t mask;
	char *list;
	int ret;

	if (!IS_ENABLED(CONFIG_LGE_PERF_CPUFREQ_VOTE))
		return 0;
	if (!READ_ONCE(votes_ready)) {
		ret = -EAGAIN;
		goto out;
	}
	if (!buf) {
		ret = -EINVAL;
		goto out;
	}

	votes = kcalloc(nr_cpu_ids, sizeof(*votes), GFP_KERNEL);
	if (!votes) {
		ret = -ENOMEM;
		goto out;
	}
	list = kstrdup(buf, GFP_KERNEL);
	if (!list) {
		ret = -ENOMEM;
		goto free_votes;
	}
	ret = parse_votes(list, votes, &mask);
	kfree(list);
	if (!ret) {
		get_online_cpus();
		swap_votes(&mask, votes, floor);
		ret = refresh_policies(&mask, false);
		if (ret) {
			/* Undo a partial update across clock domains. */
			swap_votes(&mask, votes, floor);
			refresh_policies(&mask, true);
		}
		put_online_cpus();
	}
free_votes:
	kfree(votes);
out:
#ifdef CONFIG_LGE_PERF_STATS
	record_vote(floor, ret, &mask);
#endif
	return ret;
}

/* CPU:0 withdraws a minimum frequency vote. */
static int set_cpu_min_freq(const char *buf, const struct kernel_param *kp)
{
	return set_cpu_freq(buf, true);
}

static int get_cpu_min_freq(char *buf, const struct kernel_param *kp)
{
	int cnt = 0, cpu;

	for_each_present_cpu(cpu) {
		cnt += snprintf(buf + cnt, PAGE_SIZE - cnt,
				"%d:%u ", cpu, per_cpu(cpu_stats, cpu).min);
	}
	cnt += snprintf(buf + cnt, PAGE_SIZE - cnt, "\n");
	return cnt;
}

static const struct kernel_param_ops param_ops_cpu_min_freq = {
	.set = set_cpu_min_freq,
	.get = get_cpu_min_freq,
};
module_param_cb(cpu_min_freq, &param_ops_cpu_min_freq, NULL, 0644);

/* CPU:UINT_MAX withdraws a maximum frequency vote. */
static int set_cpu_max_freq(const char *buf, const struct kernel_param *kp)
{
	return set_cpu_freq(buf, false);
}

static int get_cpu_max_freq(char *buf, const struct kernel_param *kp)
{
	int cnt = 0, cpu;

	for_each_present_cpu(cpu) {
		cnt += snprintf(buf + cnt, PAGE_SIZE - cnt,
				"%d:%u ", cpu, per_cpu(cpu_stats, cpu).max);
	}
	cnt += snprintf(buf + cnt, PAGE_SIZE - cnt, "\n");
	return cnt;
}

static const struct kernel_param_ops param_ops_cpu_max_freq = {
	.set = set_cpu_max_freq,
	.get = get_cpu_max_freq,
};
module_param_cb(cpu_max_freq, &param_ops_cpu_max_freq, NULL, 0644);




/* CPU Hotplug */
static struct kobject *events_kobj;

static ssize_t show_cpu_hotplug(struct kobject *kobj,
					struct kobj_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "\n");
}
static struct kobj_attribute cpu_hotplug_attr =
__ATTR(cpu_hotplug, 0444, show_cpu_hotplug, NULL);

static struct attribute *events_attrs[] = {
	&cpu_hotplug_attr.attr,
	NULL,
};

static struct attribute_group events_attr_group = {
	.attrs = events_attrs,
};
/*******************************sysfs ends************************************/


static int perf_adjust_notify(struct notifier_block *nb, unsigned long val,
							void *data)
{
	struct cpufreq_policy *policy = data;
	struct cpufreq_frequency_table *entry;
	unsigned int cpu, floor = 0, cap = UINT_MAX, ceiling = 0;

	if (val != CPUFREQ_ADJUST)
		return NOTIFY_OK;

	spin_lock(&vote_lock);
	for_each_cpu(cpu, policy->related_cpus) {
		struct cpu_status *st = &per_cpu(cpu_stats, cpu);

		floor = max(floor, st->min);
		cap = min(cap, st->max);
	}
	spin_unlock(&vote_lock);
	if (!floor && cap == UINT_MAX)
		return NOTIFY_OK;

	/* Keep at least one valid OPP so table verification cannot raise max. */
	cap = min(policy->max, max(cap, policy->cpuinfo.min_freq));
	if (policy->freq_table) {
		cpufreq_for_each_valid_entry(entry, policy->freq_table) {
			if (entry->frequency <= cap)
				ceiling = max(ceiling, entry->frequency);
		}
		if (ceiling)
			cap = ceiling;
	}

	/* Input boost has already supplied its floor. The tighter cap wins. */
	policy->max = cap;
	policy->min = min(max(policy->min, floor), cap);
	return NOTIFY_OK;
}

static struct notifier_block perf_cpufreq_nb = {
	.notifier_call = perf_adjust_notify,
};

static int hotplug_notify(unsigned int cpu)
{
	unsigned long flags;

	if (events_group.init_success) {
		spin_lock_irqsave(&(events_group.cpu_hotplug_lock), flags);
		events_group.cpu_hotplug = true;
		spin_unlock_irqrestore(&(events_group.cpu_hotplug_lock), flags);
		wake_up_process(events_notify_thread);
	}

	return 0;
}

static int events_notify_userspace(void *data)
{
	unsigned long flags;
	bool notify_change;

	while (1) {

		set_current_state(TASK_INTERRUPTIBLE);
		spin_lock_irqsave(&(events_group.cpu_hotplug_lock), flags);

		if (!events_group.cpu_hotplug) {
			spin_unlock_irqrestore(&(events_group.cpu_hotplug_lock),
									flags);

			schedule();
			if (kthread_should_stop())
				break;
			spin_lock_irqsave(&(events_group.cpu_hotplug_lock),
									flags);
		}

		set_current_state(TASK_RUNNING);
		notify_change = events_group.cpu_hotplug;
		events_group.cpu_hotplug = false;
		spin_unlock_irqrestore(&(events_group.cpu_hotplug_lock), flags);

		if (notify_change)
			sysfs_notify(events_kobj, NULL, "cpu_hotplug");
	}

	return 0;
}


static int init_events_group(void)
{
	int ret;
	struct kobject *module_kobj;

	module_kobj = kset_find_obj(module_kset, KBUILD_MODNAME);
	if (!module_kobj) {
		pr_err("msm_perf: Couldn't find module kobject\n");
		return -ENOENT;
	}

	events_kobj = kobject_create_and_add("events", module_kobj);
	if (!events_kobj) {
		pr_err("msm_perf: Failed to add events_kobj\n");
		return -ENOMEM;
	}

	ret = sysfs_create_group(events_kobj, &events_attr_group);
	if (ret) {
		pr_err("msm_perf: Failed to create sysfs\n");
		return ret;
	}

	spin_lock_init(&(events_group.cpu_hotplug_lock));
	events_notify_thread = kthread_run(events_notify_userspace,
					NULL, "msm_perf:events_notify");
	if (IS_ERR(events_notify_thread))
		return PTR_ERR(events_notify_thread);

	events_group.init_success = true;

	return 0;
}

static int __init msm_performance_init(void)
{
	int rc;

	if (IS_ENABLED(CONFIG_LGE_PERF_CPUFREQ_VOTE)) {
		rc = cpufreq_register_notifier(&perf_cpufreq_nb,
					       CPUFREQ_POLICY_NOTIFIER);
		if (rc)
			pr_err("msm_perf: cannot register frequency votes: %d\n", rc);
		else
			WRITE_ONCE(votes_ready, true);
	}

	rc = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE,
		"msm_performance_cpu_hotplug",
		hotplug_notify,
		NULL);

	init_events_group();

	return 0;
}
late_initcall(msm_performance_init);
