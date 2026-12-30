// SPDX-License-Identifier: GPL-2.0
/* Included after the POC host mocks by run.py. */
#include <limits.h>
#include <string.h>

#define TASK_RUNNING 0
#define max(a, b) ((a) > (b) ? (a) : (b))
#define task_cpu(p) prev
#define task_util(p) 100UL
#define cpu_util_wake(i, p) load[checked(i)]
#define capacity_min_of(i) floor_cap[checked(i)]
#define capacity_curr_of(i) capacity_orig_of(i)
#define thermal_cap(i) thermal[checked(i)]
#define cpu_uclamp_util(i, util, p) (util)
#define cpu_check_overutil_condition(i, util) ((util) > caps[checked(i)])
#define idle_get_state_idx(rq) states[(rq) - rqs]
#define schedstat_inc(x) ((void)0)
#define trace_sched_cpu_util(x) ((void)0)
#define trace_sched_find_best_target(...) ((void)0)
#define start_cpu(p, boost, rtg) 0
#define wake_to_idle(p) explicit_idle
#define sched_group_cpus(g) (&(g)->mask)
#define cpumask_copy(to, from) (*(to) = *(from))
#define cpumask_and(to, a, b) ((to)->bits = (a)->bits & (b)->bits)
#define cpumask_clear_cpu(i, m) ((m)->bits &= ~(1ULL << checked(i)))
#define find_first_cpu_bit(p, mask, group, avoid, rotate, env) \
	(*(avoid) = avoid_prev, *(rotate) = rotating, rotating ? 1 : -1)
#define is_packing_eligible(p, target, env, count, state, boost) false

typedef struct cpumask cpumask_t;
static unsigned int sched_smp_overlap_capacity;
static int prev, states[64], sysctl_sched_is_big_little;
static unsigned long load[64], floor_cap[64], thermal[64];
static bool explicit_idle, rotating, avoid_prev;
static struct sched_group {
	struct cpumask mask;
	struct sched_group *next;
} group;
static struct sched_domain *sd_ea = &domain;

static int cpumask_next(int i, const struct cpumask *m)
{
	while (++i < nr_cpu_ids && !cpumask_test_cpu(i, m))
		;
	return i;
}

#include "selection.h"

static int select_test(bool enabled, int *backup)
{
	struct task_struct *p = &task;
	struct cpumask *rtg_target = NULL;
	struct find_best_target_env fbt_env = { 0 };
	bool boosted = task.tune > 0, prefer_idle = task.prefer > 0;

#include "convert.h"
	fbt_env.placement_boost = task_boost_policy(p);
	if (enabled)
		return find_best_target(p, backup, boosted, prefer_idle, &fbt_env);
	return original_target(p, backup, boosted, prefer_idle, &fbt_env);
}

static void init_test(int mode)
{
	int i;

	poc_set_mode(0);
	reset();
	memset(poc_stats, 0, sizeof(poc_stats));
	prev = 7;
	explicit_idle = rotating = avoid_prev = false;
	group.next = &group;
	group.mask.bits = 15;
	domain.groups = &group;
	feature = sysctl_sched_cstate_aware = task.prefer = 1;
	for (i = 0; i < nr_cpu_ids; i++) {
		states[i] = 1;
		load[i] = floor_cap[i] = 0;
		thermal[i] = caps[i];
	}
	poc_rr = 0;
	poc_set_mode(mode);
}

static void unchanged(void)
{
	int a, b, target = select_test(false, &a);

	assert(select_test(true, &b) == target && a == b);
	assert(!poc_stats[POC_EAS_SELECTED].v);
}

int main(void)
{
	int mode, mask, i, backup, seen[4] = { 0 };
	struct poc_idle_ties ties = { .mask = 3, .capacity = 512,
		.spare = 412, .state = 1 };

	/* Compare the actual unmodified Case B/C scan and backup choice. */
	for (mode = 0; mode <= 1; mode++) {
		for (mask = 0; mask < 256; mask++) {
			init_test(mode);
			for (i = 0; i < 4; i++) {
				idle[i] = !!(mask & (1 << i));
				states[i] = 1 + !!(mask & (16 << i));
			}
			unchanged();
			assert(!poc_rr);
		}
	}
	init_test(1);
	unchanged();
	assert(poc_stats[POC_EAS_CANDIDATES].v == 1);
	init_test(2);
	for (i = 0; i < 32; i++) {
		int cpu = select_test(true, &backup);

		assert(cpu >= 0 && cpu < 4 && backup == -1);
		seen[cpu]++;
	}
	for (i = 0; i < 4; i++)
		assert(seen[i] == 8);
	assert(poc_stats[POC_EAS_SELECTED].v == 24);

	/* A later shallower CPU must replace the whole earlier tie set. */
	init_test(2);
	states[2] = states[3] = 0;
	for (i = 0; i < 8; i++)
		assert(select_test(true, &backup) == 3 - (i & 1));

#define FALLBACK(setup) do { init_test(2); group.mask.bits = 3; setup; unchanged(); } while (0)
	FALLBACK(prev = 0);
	FALLBACK(prev = 1);
	FALLBACK(task.rtg = 1);
	FALLBACK(task.clamp = 1);
	FALLBACK(task.tune = 1);
	FALLBACK(task.tune = -1);
	FALLBACK(task.boost = 1);
	FALLBACK(task.flags = PF_WAKE_UP_IDLE);
	FALLBACK(task.prefer = 0; explicit_idle = true);
	FALLBACK(task.state = TASK_RUNNING);
	FALLBACK(sysctl_sched_cstate_aware = 0);
	FALLBACK(avoid_prev = true);
	FALLBACK(rotating = true);
	FALLBACK(task.allowed.bits = 1);
	FALLBACK(poc_idle_mask.v = 2);
	FALLBACK(irq[1] = true);
	FALLBACK(reserved[1] = true);
	FALLBACK(isolated[1] = true);
	FALLBACK(online[1] = false);
	FALLBACK(active[1] = false);
	FALLBACK(nodes[1] = 1);
	FALLBACK(states[1] = 2);
	FALLBACK(states[0] = states[1] = -1);
	FALLBACK(caps[1] = 1024);
	FALLBACK(load[0] = 10);
	FALLBACK(load[1] = 500);
	FALLBACK(floor_cap[1] = 150);
	FALLBACK(thermal[1] = 400);
	FALLBACK(rqs[1].clamp[0] = 32);
	FALLBACK(fits[1] = false);

	/* Simulate changes between the scan and the final live check. */
#define STALE(change) do { init_test(2); change; \
	assert(poc_break_idle_tie(&task, 0, 0, &group.mask, &ties) == 0); \
	assert(!poc_stats[POC_EAS_SELECTED].v); } while (0)
	STALE(idle[1] = false);
	STALE(idle[0] = false);
	STALE(states[1]++);
	STALE(caps[0]--);
	STALE(load[1] = 1);
	STALE(thermal[0]--);
	STALE(task.allowed.bits = 1);
	STALE(group.mask.bits = 1);
	puts("PASS need_idle: 512 OFF/SHADOW comparisons, ACTIVE strict ties, policy and stale fallbacks");
	return 0;
}
