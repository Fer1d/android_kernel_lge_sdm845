/* SPDX-License-Identifier: GPL-2.0 */
/* Host boundaries only. The runner appends the kernel structs and functions. */
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <sys/types.h>

#define WRITE_ONCE(x, v) ((x) = (v))
#define PAGE_SIZE 4096
#define scnprintf snprintf
#define kzalloc(size, flags) calloc(1, size)
#define have_governor_per_policy() true

typedef uint64_t u64;
typedef int64_t s64;
typedef int raw_spinlock_t;
#define CONFIG_UCLAMP_TASK 1
#define CONFIG_NO_HZ_COMMON 1
#define SCHED_CAPACITY_SCALE 1024UL
#define UCLAMP_MIN 0
#define UCLAMP_MAX 1
#define UCLAMP_FLAG_IDLE 1
#define READ_ONCE(x) (x)
#define unlikely(x) (x)
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define max_t(t, a, b) max((t)(a), (t)(b))
#define mult_frac(x, n, d) ((unsigned long)(x) * (n) / (d))
#define do_div(x, d) ((x) /= (d))
#define BUG_ON(x) assert(!(x))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define DEFINE_PER_CPU(t, name) t name[2]
#define per_cpu(array, cpu) array[cpu]
#define for_each_cpu(j, mask) for ((j) = 0; (unsigned)(j) < *(mask); ++(j))
#define trace_sugov_util_update(...) ((void)0)
#define TICK_NSEC 10000000
#include <ctype.h>
#define KSTRTOX_OVERFLOW (1U << 31)
#define div_u64(n, d) ((n) / (d))
/* Force 32-bit multiplication unless the governor explicitly widens it. */
#define NSEC_PER_USEC 1000U
#define NSEC_PER_SEC 1000000000
#define cpu_perf_mask 1
#define cpu_lp_mask 0
#define cpumask_test_cpu(cpu, mask) ((cpu) == (mask))
#define cpufreq_add_update_util_hook(cpu, hook, fn) ((hook)->func = (fn))
#define policy_is_shared(p) (*(p)->cpus > 1)
static bool booster;
#define task_is_booster(p) booster
#define sched_ravg_window 20000000
#define sched_ktime_clock() 2000
#define tick_nohz_get_idle_calls() 1
struct list_head { struct list_head *next; };
struct gov_attr_set { struct list_head policy_list; };
struct attribute { const char *name; };
struct governor_attr {
	struct attribute attr;
	ssize_t (*show)(struct gov_attr_set *, char *);
	ssize_t (*store)(struct gov_attr_set *, const char *, size_t);
};
#define __ATTR_RW(n) { { #n }, n##_show, n##_store }
#define list_for_each_entry(pos, head, member) \
	for (struct list_head *node = (head)->next; \
	     node != (head) && ((pos) = container_of(node, __typeof__(*(pos)), member)); \
	     node = node->next)
struct task_struct { unsigned long clamp[2]; };
struct rq {
	struct { struct { unsigned long util_avg; } avg; } cfs;
	unsigned long clamp[2], cap, load;
	unsigned uclamp_flags;
};
struct sched_walt_cpu_load { unsigned long nl, pl; u64 ws; };
static struct rq rqs[2];
static bool sysctl_sched_use_walt_cpu_util;
#define cpu_rq(cpu) (&rqs[cpu])
#define uclamp_eff_value(p, id) ((p)->clamp[id])
#define uclamp_rq_get(rq, id) ((rq)->clamp[id])
#define arch_scale_cpu_capacity(p, cpu) rqs[cpu].cap
#define boosted_cpu_util(cpu, walt) ((void)(walt), rqs[cpu].load)

struct cpufreq_policy {
	struct { unsigned max_freq; } cpuinfo;
	unsigned cur, cpu, *cpus, *related_cpus;
	void *governor_data;
	bool fast_switch_enabled;
};
static unsigned actual, requested, resolves, switches, targets;
#define CPUFREQ_ENTRY_INVALID (~0u)
#define CPUFREQ_RELATION_L 0
#define arch_scale_freq_invariant() true
static unsigned cpufreq_driver_resolve_freq(struct cpufreq_policy *p, unsigned f)
{
	resolves++;
	return min(f, p->cpuinfo.max_freq);
}
static unsigned cpufreq_driver_fast_switch(struct cpufreq_policy *p, unsigned f)
{
	assert(p->fast_switch_enabled);
	switches++;
	requested = f;
	return actual;
}
static void __cpufreq_driver_target(struct cpufreq_policy *p, unsigned f, int relation)
{
	assert(!p->fast_switch_enabled && relation == CPUFREQ_RELATION_L);
	targets++;
	requested = f;
}

struct mutex { bool held; };
struct kthread_work { void (*fn)(struct kthread_work *); };
struct kthread_worker {};
struct irq_work { void (*fn)(struct irq_work *); };
struct sched_param { int sched_priority; };
static struct task_struct task;
static struct irq_work *pending;
static unsigned *bound, creates, wakes, stops;
static int create_error, sched_error;
static unsigned spin_depth;
#define raw_spin_lock(l) do { assert(!*(l)); *(l) = 1; spin_depth++; } while (0)
#define raw_spin_unlock(l) do { assert(*(l) && spin_depth); *(l) = 0; spin_depth--; } while (0)
#define raw_spin_lock_irqsave(l, f) do { (f) = 0; raw_spin_lock(l); } while (0)
#define raw_spin_unlock_irqrestore(l, f) do { (void)(f); raw_spin_unlock(l); } while (0)
#define mutex_init(m) ((m)->held = false)
#define DEFINE_MUTEX(m) struct mutex m
#define mutex_lock(m) do { assert(!spin_depth && !(m)->held); (m)->held = true; } while (0)
#define mutex_unlock(m) do { assert((m)->held); (m)->held = false; } while (0)
#define MAX_USER_RT_PRIO 100
#define SCHED_FIFO 1
#define pr_err(...) ((void)0)
#define pr_warn(...) ((void)0)
#define IS_ERR(p) ((intptr_t)(p) < 0)
#define PTR_ERR(p) ((intptr_t)(p))
#define kthread_init_work(w, f) ((w)->fn = (f))
#define kthread_init_worker(w) ((void)(w))
#define init_irq_work(w, f) ((w)->fn = (f))
#define sched_irq_work_queue(w) (pending = (w))
#define kthread_queue_work(worker, w) ((w)->fn(w))
#define kthread_create(...) (creates++, create_error ? (void *)(intptr_t)create_error : &task)
#define kthread_stop(t) do { assert((t) == &task); stops++; } while (0)
#define wake_up_process(t) do { assert((t) == &task); wakes++; } while (0)
#define kthread_bind_mask(t, mask) do { assert((t) == &task); bound = (mask); } while (0)
static int sched_setscheduler_nocheck(struct task_struct *t, int mode, struct sched_param *p)
{
	assert(t == &task && mode == SCHED_FIFO && p->sched_priority == 50);
	return sched_error;
}
