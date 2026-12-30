/* SPDX-License-Identifier: GPL-2.0 */
static void test_callbacks(bool shared)
{
	unsigned online = shared ? 2 : 1, related = 2;
	struct cpufreq_policy policy = {
		.cpuinfo.max_freq = 2000, .cur = 300, .fast_switch_enabled = true,
		.cpus = &online, .related_cpus = &related,
	};
	struct sugov_tunables tunables = { .hispeed_load = 90, .iowait_boost_enable = true };
	struct sugov_policy sg = {
		.policy = &policy, .tunables = &tunables, .next_freq = UINT_MAX,
		.min_rate_limit_ns = 100, .up_rate_delay_ns = 100,
		.down_rate_delay_ns = 200, .avg_cap = 1024,
	};
	struct update_util_data *hook = &sugov_cpu[0].update_util;
	void (*update)(struct update_util_data *, u64, unsigned) =
		shared ? sugov_update_shared : sugov_update_single;

	for (unsigned i = 0; i < online; i++) {
		rqs[i] = (struct rq){ .cap = 1024, .clamp = { 0, 1024 } };
		sugov_cpu[i] = (struct sugov_cpu){
			.sg_policy = &sg, .cpu = i, .max = 1024,
			.iowait_boost_max = policy.cpuinfo.max_freq,
		};
	}
	sysctl_sched_use_walt_cpu_util = true;
	stale_ns = 500;
	resolves = switches = targets = creates = wakes = stops = 0;
	pending = NULL;
	bound = NULL;
	assert(!sugov_kthread_create(&sg) && !creates);

	/* 1.25 * 2000 * 410/1024. Only the driver knows the actual frequency. */
	rqs[0].load = 410;
	actual = 937;
	update(hook, 1000, SCHED_CPUFREQ_WALT);
	assert(requested == 1000 && policy.cur == 937 && switches == 1);
	rqs[0].load = 512;
	update(hook, 1099, SCHED_CPUFREQ_WALT);
	assert(resolves == 1 && switches == 1);
	actual = CPUFREQ_ENTRY_INVALID;
	update(hook, 1099, SCHED_CPUFREQ_UCLAMP | SCHED_CPUFREQ_PL);
	assert(sg.next_freq == 1250 && switches == 2 && !sg.update_lock);
	assert(policy.cur == 937);
	update(hook, 1200, SCHED_CPUFREQ_WALT);
	assert(resolves == 2 && switches == 2);
	update(hook, 1201, SCHED_CPUFREQ_UCLAMP);
	assert(resolves == 3 && switches == 2);

	/* A normal down-transition is rate-limited even after min delay. */
	rqs[0].clamp[UCLAMP_MAX] = 256;
	update(hook, 1202, SCHED_CPUFREQ_WALT);
	assert(!sg.cached_raw_freq && switches == 2);
	actual = 600;
	update(hook, 1203, SCHED_CPUFREQ_UCLAMP | SCHED_CPUFREQ_IOWAIT);
	assert(requested == 625 && policy.cur == 600 && switches == 3);
	assert(sugov_cpu[0].iowait_boost == 1000);
	/* Predicted WALT load raises demand until capped; MIN wins conflicts. */
	tunables.pl = true;
	sugov_cpu[0].walt_load.pl = 768;
	rqs[0].clamp[UCLAMP_MAX] = 1024;
	update(hook, 1204, SCHED_CPUFREQ_UCLAMP);
	assert(requested == 1875 && switches == 4);
	rqs[0].clamp[UCLAMP_MAX] = 256;
	rqs[0].clamp[UCLAMP_MIN] = 384;
	update(hook, 1205, SCHED_CPUFREQ_UCLAMP);
	assert(requested == 937 && switches == 5);
	if (shared) {
		/* A sibling with 256/512 demand wins despite CPU0's MAX. */
		rqs[1].cap = 512;
		rqs[1].load = 256;
		update(&sugov_cpu[1].update_util, 1206, SCHED_CPUFREQ_UCLAMP);
		assert(requested == 1250 && switches == 6);
	}

	policy.fast_switch_enabled = false;
	create_error = -12;
	assert(sugov_kthread_create(&sg) == -12 && !bound && !wakes);
	create_error = 0;
	sched_error = -1;
	assert(sugov_kthread_create(&sg) == -1 && stops == 1 && !bound && !wakes);
	sched_error = 0;
	assert(!sugov_kthread_create(&sg) && wakes == 1 && sg.thread == &task);
	assert(bound == &related && creates == 3);
	rqs[0].clamp[UCLAMP_MIN] = 640;
	update(hook, 1900, SCHED_CPUFREQ_UCLAMP);
	assert(sg.work_in_progress && pending == &sg.irq_work && !targets);
	pending->fn(pending);
	assert(targets == 1 && requested == 1562 && !sg.work_in_progress);
	assert(!sg.work_lock.held && !sg.update_lock);
}

static void test_iowait(bool shared)
{
	unsigned online = shared ? 2 : 1, related = 2;
	struct sugov_tunables tunables = { 0 };
	struct gov_attr_set *attrs = &tunables.attr_set;
	struct cpufreq_policy policy = {
		.cpuinfo.max_freq = 2000, .fast_switch_enabled = true,
		.cpus = &online, .related_cpus = &related,
	};
	struct sugov_policy sg = {
		.policy = &policy, .tunables = &tunables, .next_freq = UINT_MAX,
		.min_rate_limit_ns = 100, .avg_cap = 1024,
	};
	struct update_util_data *hook = &sugov_cpu[0].update_util;
	void (*update)(struct update_util_data *, u64, unsigned) =
		shared ? sugov_update_shared : sugov_update_single;
	char buf[PAGE_SIZE];

	policy.governor_data = &sg;
	attrs->policy_list.next = &sg.tunables_hook;
	sg.tunables_hook.next = &attrs->policy_list;
	init_defaults(&tunables, &policy);
	assert(iowait_boost_enable_show(attrs, buf) == 2 && !strcmp(buf, "1\n"));
	for (unsigned i = 0; i < related; i++) {
		rqs[i] = (struct rq){ .load = 128, .cap = 1024, .clamp = { 0, 1024 } };
		sugov_cpu[i] = (struct sugov_cpu){
			.sg_policy = &sg, .cpu = i, .max = 1024,
			.iowait_boost_max = 2000, .last_update = 1000,
		};
	}
	update(hook, 1000, SCHED_CPUFREQ_IOWAIT);
	assert(sg.next_freq == 2000 && sugov_cpu[0].iowait_boost == 1000);
	/* Rate-limited events retain a full boost until disable drains it. */
	update(hook, 1001, SCHED_CPUFREQ_IOWAIT);
	assert(!sg.update_lock && sugov_cpu[0].iowait_boost == 2000);
	sugov_cpu[1].iowait_boost = 1000;
	assert(iowait_boost_enable_store(attrs, "?", 1) == -EINVAL);
	assert(iowait_boost_enable_store(attrs, "1", 1) == 1);
	assert(tunables.iowait_boost_enable && sugov_cpu[0].iowait_boost == 2000);
	assert(iowait_boost_enable_store(attrs, "off\n", 4) == 4);
	assert(!sg.update_lock && !sugov_cpu[0].iowait_boost && !sugov_cpu[1].iowait_boost);
	assert(iowait_boost_enable_show(attrs, buf) == 2 && !strcmp(buf, "0\n"));
	/* No callback between disable and re-enable: nothing may replay. */
	assert(iowait_boost_enable_store(attrs, "on", 2) == 2);
	update(hook, 1002, SCHED_CPUFREQ_UCLAMP);
	assert(sg.next_freq == 312);
	assert(iowait_boost_enable_store(attrs, "0", 1) == 1);
	update(hook, 1003, SCHED_CPUFREQ_UCLAMP | SCHED_CPUFREQ_IOWAIT);
	assert(!sugov_cpu[0].iowait_boost && sg.next_freq == 312);
	/* Even a residual visible during disable must not raise demand. */
	sugov_cpu[online - 1].iowait_boost = 2000;
	update(hook, 1004, SCHED_CPUFREQ_UCLAMP);
	assert(sg.next_freq == 312);
	rqs[0].clamp[UCLAMP_MAX] = 512;
	update(hook, 1005, SCHED_CPUFREQ_UCLAMP);
	assert(sg.next_freq == 312);
	assert(iowait_boost_enable_store(attrs, "0", 1) == 1);
	assert(!sugov_cpu[online - 1].iowait_boost);

	for (int enabled = 0; enabled <= 1; enabled++) {
		assert(iowait_boost_enable_store(attrs, enabled ? "y" : "n", 1) == 1);
		sugov_tunables_save(&policy, &tunables);
		assert(cached_tunables[1] == cached_tunables[0]);
		tunables.iowait_boost_enable = !enabled;
		sugov_tunables_restore(&policy);
		assert(tunables.iowait_boost_enable == enabled);
	}
	free(cached_tunables[0]);
	cached_tunables[0] = cached_tunables[1] = NULL;
	update(hook, 1006, SCHED_CPUFREQ_UCLAMP | SCHED_CPUFREQ_IOWAIT);
	assert(sg.next_freq == 1250 && sugov_cpu[0].iowait_boost == 1000);
}

static void check_rate(struct governor_attr *attr, struct gov_attr_set *set, unsigned rate)
{
	char buf[PAGE_SIZE], want[32];
	int len = sprintf(want, "%u\n", rate);

	assert(attr->show(set, buf) == len && !strcmp(buf, want));
}

static void check_rates(struct sugov_tunables *t, unsigned up, unsigned down)
{
	struct sugov_policy *sg;
	s64 delay = 1000LL * min(up, down);

	check_rate(&up_rate_limit_us, &t->attr_set, up);
	check_rate(&down_rate_limit_us, &t->attr_set, down);
#ifdef CONFIG_LGE_PERF_SCHEDUTIL_COMPAT
	check_rate(&rate_limit_us, &t->attr_set, min(up, down));
#endif
	list_for_each_entry(sg, &t->attr_set.policy_list, tunables_hook) {
		assert(sg->up_rate_delay_ns == 1000LL * up);
		assert(sg->down_rate_delay_ns == 1000LL * down);
		assert(sg->min_rate_limit_ns == delay);
		assert(!sg->update_lock && !rate_limit_lock.held && !spin_depth);
		assert(sugov_should_update_freq(sg, delay));
		assert(!delay || !sugov_should_update_freq(sg, delay - 1));
	}
}

static void test_rates(void)
{
	unsigned online = 1, related = 2, found = 0;
	struct sugov_tunables t = { 0 };
	struct gov_attr_set *set = &t.attr_set;
	struct cpufreq_policy p = { .cpus = &online, .related_cpus = &related };
	struct sugov_policy first = { .policy = &p, .tunables = &t };
	struct sugov_policy second = { .tunables = &t };

	for (unsigned i = 0; sugov_attributes[i]; i++)
		found += !strcmp(sugov_attributes[i]->name, "rate_limit_us");
	p.governor_data = &first;
	set->policy_list.next = &first.tunables_hook;
	first.tunables_hook.next = &set->policy_list;
	init_defaults(&t, &p);
	assert(!sugov_start(&p));
	check_rates(&t, 1000, 2000);
	first.tunables_hook.next = &second.tunables_hook;
	second.tunables_hook.next = &set->policy_list;
	assert(up_rate_limit_us_store(set, "3000", 4) == 4);
	check_rates(&t, 3000, 2000);
	booster = true;
	assert(up_rate_limit_us_store(set, "42", 2) == 2);
	assert(down_rate_limit_us_store(set, "42", 2) == 2);
	check_rates(&t, 3000, 2000);
#ifdef CONFIG_LGE_PERF_SCHEDUTIL_COMPAT
	assert(found == 1);
	assert(rate_limit_us.store(set, "+010\n", 5) == 5);
	check_rates(&t, 10, 10);
	const char *bad[] = { "", "-1", "0x10", "1x", "4294967296", "18446744073709551616" };
	for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
		assert(rate_limit_us.store(set, bad[i], strlen(bad[i])) == -EINVAL);
		check_rates(&t, 10, 10);
	}
	assert(rate_limit_us.store(set, "0", 1) == 1);
	check_rates(&t, 0, 0);
	assert(rate_limit_us.store(set, "4294967295", 10) == 10);
	check_rates(&t, UINT_MAX, UINT_MAX);
#else
	assert(!found);
#endif
	booster = false;
	assert(down_rate_limit_us_store(set, "7", 1) == 1);
#ifdef CONFIG_LGE_PERF_SCHEDUTIL_COMPAT
	check_rates(&t, UINT_MAX, 7);
#else
	check_rates(&t, 3000, 7);
	assert(up_rate_limit_us_store(set, "4294967295", 10) == 10);
#endif
	/* Recreate per-policy tunables on another related CPU. */
	first.tunables_hook.next = &set->policy_list;
	sugov_tunables_save(&p, &t);
	p.cpu = 1;
	struct sugov_tunables fresh = { 0 };
	struct sugov_policy rebuilt = { .policy = &p, .tunables = &fresh };
	p.governor_data = &rebuilt;
	fresh.attr_set.policy_list.next = &rebuilt.tunables_hook;
	rebuilt.tunables_hook.next = &fresh.attr_set.policy_list;
	init_defaults(&fresh, &p);
	assert(fresh.up_rate_limit_us == 1000 && fresh.down_rate_limit_us == 2000);
	sugov_tunables_restore(&p);
	assert(!sugov_start(&p));
	check_rates(&fresh, UINT_MAX, 7);
	free(cached_tunables[0]);
	cached_tunables[0] = cached_tunables[1] = NULL;
}

int main(void)
{
	test_rates();
	test_callbacks(false);
	test_callbacks(true);
	test_iowait(false);
	test_iowait(true);
	puts("PASS schedutil single/shared, IOWAIT toggle/reset/cache, rate/cache, WALT, clamps, fast switch and worker states");
}
