// SPDX-License-Identifier: GPL-2.0
/* Host shims for the extracted sysctl, boost, SchedTune and WALT code. */
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

struct ctl_table {
	const char *procname;
	void *data, *extra1, *extra2;
	int mode, maxlen;
	int (*proc_handler)(struct ctl_table *, int, void *, size_t *, loff_t *);
};

#define __user
#define PAGE_SIZE 4096
#define simple_strtoul strtoul
#define warn_sysctl_write(t) ((void)0)
#define memdup_user_nul(buf, n) strndup(buf, n)
#define IS_ERR(p) (!(p))
#define PTR_ERR(p) (-ENOMEM)
#define kfree free
#define copy_to_user(dst, src, n) (memcpy(dst, src, n), 0)
#define put_user(ch, dst) ((*(dst) = (ch)), 0)
#define DEFINE_MUTEX(name) int name
#define mutex_lock(p) do { assert(!*(p)); *(p) = 1; } while (0)
#define mutex_unlock(p) do { assert(*(p)); *(p) = 0; } while (0)
#define WARN_ON(x) assert(!(x))

#ifdef CONFIG_LGE_PERF_SCHED_BOOST_COMPAT
static int zero, three = 3;
#endif
static int sysctl_sched_is_big_little = 1;
static int policy_mutex, core_error, core_refs = 2;
static int enables, disables, updates, restores, thresholds, kicks, traces;
static unsigned int sysctl_sched_freq_aggregate_threshold_pct = 37;
static unsigned int sched_freq_aggregate_threshold = 370;
#define pct_to_real(p) ((p) * 10)
#define BOOSTGROUPS_COUNT 3
static struct schedtune {
	bool sched_boost_no_override, sched_boost_enabled, sched_boost_enabled_backup;
} groups[] = { { false, true, true }, { true, true, true }, { false, true, true } };
static struct schedtune *allocated_group[] = { groups, groups + 1, groups + 2 };

#define boost_kick_cpus() do { assert(boost_mutex); kicks++; } while (0)
#define trace_sched_set_boost(t) do { assert(boost_mutex); traces++; } while (0)
#define core_ctl_set_boost(on) core_request(on, boost_mutex, sysctl_sched_boost)
static int core_request(bool on, int locked, int published)
{
	assert(locked && published == !on);
	if (on)
		enables++;
	else
		disables++;
	if (!core_error)
		core_refs += on ? 1 : -1;
	return core_error;
}

#include "actual.h"

#ifdef CONFIG_LGE_PERF_SCHED_BOOST_COMPAT
static int effects(void)
{
	return enables + disables + updates + restores + thresholds + kicks + traces;
}

static void request(const char *text, int expected, int mode, int delta)
{
	struct ctl_table *t = entries;
	int before = effects();
	loff_t pos = 0;
	size_t n = strlen(text);
	char buf[8] = { 0 };

	assert(t->proc_handler(t, 1, (void *)text, &n, &pos) == expected);
	assert(boost_mutex == 0 && policy_mutex == 0 && sched_boost() == mode);
	assert(sched_boost_policy() == (mode == 1 ? SCHED_BOOST_ON_BIG : SCHED_BOOST_NONE));
	pos = 0;
	n = sizeof(buf);
	assert(!t->proc_handler(t, 0, buf, &n, &pos));
	assert(n == 2 && buf[0] == '0' + mode && buf[1] == '\n');
	assert(!t->proc_handler(t, 0, buf, &n, &pos) && n == 0);
	assert(!boost_mutex && effects() == before + delta);
}

static void invalid(int mode)
{
	const char *bad[] = { "-1", "-3", "4", "99", "4294967297", "18446744073709551617",
			      "0x100000001", "garbage", "\t\n", "0 1", "1 junk", "3!" };

	for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++)
		request(bad[i], -EINVAL, mode, 0);
}

static void test_sysctl(void)
{
	assert(entries[0].mode == 0644 && entries[0].data == &sysctl_sched_boost);
	assert(entries[0].extra1 == &zero && entries[0].extra2 == &three);
	assert(!strcmp(entries[0].procname, "sched_boost") && !entries[1].procname);
	request("0", 0, 0, 0);
	invalid(0);
	request("2", -EOPNOTSUPP, 0, 0);
	core_error = -EIO;
	request("1", -EIO, 0, 1);
	core_error = 0;
	request("1\n", 0, 1, 3);
	request("1", 0, 1, 0);
	request("2", -EINVAL, 1, 0);
	request("3", -EINVAL, 1, 0);
	invalid(1);
	core_error = -EINVAL;
	request("0", -EINVAL, 1, 1);
	assert(core_refs == 3);
	core_error = 0;
	request("0", 0, 0, 2);
	request("0", 0, 0, 0);
	assert(core_refs == 2 && enables == 2 && disables == 2 && kicks == 1);
	request("3", 0, 3, 2);
	request("3", 0, 3, 0);
	request("1", -EINVAL, 3, 0);
	request("2", -EINVAL, 3, 0);
	invalid(3);
	assert(sysctl_sched_freq_aggregate_threshold_pct == 1 && sched_freq_aggregate_threshold == 10);
	request("0", 0, 0, 2);
	assert(sysctl_sched_freq_aggregate_threshold_pct == 37 && sched_freq_aggregate_threshold == 370);
	assert(!updates && !restores && thresholds == 2 && traces == 4);
}
#endif

int main(void)
{
#ifdef CONFIG_LGE_PERF_SCHED_BOOST_COMPAT
	test_sysctl();
#else
	assert(!entries[0].procname);
#endif
	/* Kernel API still rejects repeats and supports conservative boost. */
	assert(sched_set_boost(0) == -EINVAL);
	assert(!sched_set_boost(2) && sched_set_boost(2) == -EINVAL);
	assert(sched_set_boost(1) == -EINVAL && sched_set_boost(3) == -EINVAL);
	assert(!groups[0].sched_boost_enabled && groups[1].sched_boost_enabled);
	assert(!sched_set_boost(0) && groups[0].sched_boost_enabled);
	assert(updates == 1 && restores == 1);
	/* Reproduce the restoration gap that rules out sysctl mode 2. */
	assert(!sched_set_boost(2));
	allocated_group[1] = NULL;
	assert(!sched_set_boost(0));
	assert(groups[0].sched_boost_enabled && !groups[2].sched_boost_enabled);
	core_error = -EIO;
	assert(!sched_set_boost(1) && sched_boost() == 1);
	assert(!sched_set_boost(0) && sched_boost() == 0);
	printf("sched_boost compat=%s: PASS\n", entries[0].procname ? "y" : "n");
	return 0;
}
