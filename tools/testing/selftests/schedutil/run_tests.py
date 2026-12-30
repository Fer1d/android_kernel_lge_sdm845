# SPDX-License-Identifier: GPL-2.0
"""Run with python3 -I run_tests.py --out /path/outside/kernel; requires cc and ASan/UBSan."""
from pathlib import Path
import re
import resource
import runpy
import signal
import subprocess
import sys

here = Path(__file__).resolve().parent
setup = runpy.run_path(str(here / 'test_support.py'))['setup']
root, out = setup('Host checks of schedutil, CPUFreq notification gates and defaults')
resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
sched = (root / 'kernel/sched/sched.h').read_text()
public = (root / 'include/linux/sched.h').read_text()
gov = (root / 'kernel/sched/cpufreq_schedutil.c').read_text()
flags = '\n'.join(re.findall(r'^#define SCHED_CPUFREQ_.*$', public, re.M)) + '\n'
hook = re.search(r'struct update_util_data \{[^}]*\};', public).group() + '\n'


def function(text, name):
    start = re.search(r'^static [^;{}]*\b' + name + r'\([^;{}]*\)\n\{', text, re.M)
    assert start, name
    return text[start.start():text.index('\n}', start.end()) + 2] + '\n'


def exercise(name, source, mutations=()):
    def build(label, code):
        unit = out / (label + '.c')
        unit.write_text(code)
        binary = unit.with_suffix('')
        subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-g',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-no-pie', unit, '-o', binary], check=True)
        return binary

    subprocess.run([build(name, source)], check=True)
    for label, old, new, expected in mutations:
        assert source.count(old) == 1, label
        binary = build(label, source.replace(old, new))
        result = subprocess.run([binary], capture_output=True, text=True)
        (out / (label + '.log')).write_text(result.stderr)
        assert result.returncode == -signal.SIGABRT and expected in result.stderr, (label, result.stderr)
        print('PASS rejected:', label, flush=True)


# The no-WALT translation unit cannot refer to WALT state or its clock.
gate = flags + '#include <assert.h>\n#include <stdbool.h>\ntypedef unsigned long long u64;\n' + hook + r'''
struct rq { int cpu; };
static struct update_util_data *hooks[2];
#define per_cpu_ptr(p, c) (&hooks[c])
#define rcu_dereference_sched(x) (x)
#define cpu_of(rq) ((rq)->cpu)
#ifdef CONFIG_SCHED_WALT
static bool walt_disabled, sysctl_sched_use_walt_cpu_util;
#define sched_ktime_clock() 42
#else
#define rq_clock(rq) 21
#endif
''' + function(sched, 'cpufreq_update_util') + r'''
static unsigned calls, seen;
static void record(struct update_util_data *data, u64 clock, unsigned flags)
{
	assert(data == hooks[1]);
#ifdef CONFIG_SCHED_WALT
	assert(clock == 42);
#else
	assert(clock == 21);
#endif
	calls++;
	seen = flags;
}
int main(void)
{
	struct rq rq = { .cpu = 1 };
	struct update_util_data hook = { record };

	assert(SCHED_CPUFREQ_WALT == 16 && SCHED_CPUFREQ_UCLAMP == 256);
	cpufreq_update_util(&rq, SCHED_CPUFREQ_UCLAMP);
	assert(!calls);
	hooks[1] = &hook;
#ifdef CONFIG_SCHED_WALT
	for (int mode = 0; mode < 4; mode++) {
		walt_disabled = mode & 1;
		sysctl_sched_use_walt_cpu_util = mode & 2;
		bool filter = mode == 2;
#else
	{
		bool filter = false;
#endif
		for (unsigned flags = 0; flags < 512; flags++) {
			bool pass = !filter || (flags & (SCHED_CPUFREQ_WALT | SCHED_CPUFREQ_UCLAMP));
			calls = 0;
			cpufreq_update_util(&rq, flags);
			assert(calls == pass);
			assert(!calls || seen == flags);
		}
	}
}
'''
exercise('pelt', gate)
exercise('walt', '#define CONFIG_SCHED_WALT 1\n' + gate, [
    ('lost-uclamp', '!(flags & (SCHED_CPUFREQ_WALT | SCHED_CPUFREQ_UCLAMP))',
     '!(flags & SCHED_CPUFREQ_WALT)', 'calls == pass'),
    ('wrong-runtime-gate', '!walt_disabled && sysctl_sched_use_walt_cpu_util &&',
     'sysctl_sched_use_walt_cpu_util &&', 'calls == pass')])
print('PASS notification flags, clocks, missing hook, WALT runtime/sysctl matrix and !WALT', flush=True)

# Keep the real structures, clamp helper, single/shared callbacks and worker.
code = (here / 'host.h').read_text() + flags + hook + function(sched, 'uclamp_rq_util_with')
code += gov[gov.index('struct sugov_tunables {'):gov.index('static struct sugov_tunables *global_tunables;')]
code += function(gov, 'sugov_kthread_create') + (here / 'test.c').read_text()
exercise('schedutil', code, [
    ('dropped-return', 'next_freq = cpufreq_driver_fast_switch(',
     'cpufreq_driver_fast_switch(', 'policy.cur == 937'),
    ('invalid-overwrite', 'if (next_freq == CPUFREQ_ENTRY_INVALID)',
     'if (false)', 'policy.cur == 937'),
    ('wrong-worker-mask', 'kthread_bind_mask(thread, policy->related_cpus);',
     'kthread_bind_mask(thread, policy->cpus);', 'bound == &related'),
    ('lost-force', 'if (!force && sugov_up_down_rate_limit(',
     'if ((force || !force) && sugov_up_down_rate_limit(', 'sg.next_freq == 1250')])

# Retain the original historical comparison when the base object is available.
# math64.h declares do_div, used by schedutil's own cycle accounting.
base = '97c1beea4278468ddea9f967019211c4330c6f03'
if subprocess.run(['git', '-C', root, 'cat-file', '-e', base], capture_output=True).returncode == 0:
    for path in ('kernel/sched/cpufreq_schedutil.c', 'drivers/cpufreq/Kconfig'):
        original = subprocess.check_output(['git', '-C', root, 'show', base + ':' + path], text=True)
        current = (root / path).read_text().replace('#include <linux/math64.h>\n', '', 1)
        assert current.rstrip() == original.rstrip(), path
    print('PASS historical schedutil body and CPUFreq choices unchanged', flush=True)
else:
    print('SKIP historical comparison: base object unavailable', flush=True)
subprocess.run([sys.executable, '-I', here / 'default_tests.py', '--src', root, '--out', out], check=True)
