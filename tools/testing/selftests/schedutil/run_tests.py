# SPDX-License-Identifier: GPL-2.0
"""Run with python3 -I run_tests.py --out /path/outside/kernel; requires cc and ASan/UBSan."""
from hashlib import sha256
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
parser = (root / 'lib/kstrtox.c').read_text()
code += parser[parser.index('const char *_parse_integer_fixup_radix('):parser.index('EXPORT_SYMBOL(kstrtoull);')]
code += parser[parser.index('int kstrtouint('):parser.index('EXPORT_SYMBOL(kstrtouint);')]
code += parser[parser.index('int kstrtobool('):parser.index('EXPORT_SYMBOL(kstrtobool);')]
code += gov[gov.index('static inline struct sugov_tunables *to_sugov_tunables'):
            gov.index('static void sugov_tunables_free')]
for name in ('sugov_tunables_save', 'sugov_tunables_restore', 'sugov_kthread_create', 'sugov_start'):
    code += function(gov, name)
init = function(gov, 'sugov_init')
assert init.index('tunables->iowait_boost_enable') < init.index('sugov_tunables_restore(policy);')
defconfig = (root / 'arch/arm64/configs/STB_EM_defconfig').read_text()
for key, value in re.findall(r'^(CONFIG_SCHEDUTIL_\w+)=(\d+)$', defconfig, re.M):
    code += f'#define {key} {value}\n'
code += 'static void init_defaults(struct sugov_tunables *tunables, struct cpufreq_policy *policy)\n{\n'
defaults = init.index('\ttunables->hispeed_load')
code += init[defaults:init.index('\tpolicy->governor_data = sg_policy;', defaults)]
code += '}\n' + (here / 'test.c').read_text()
exercise('schedutil', code, [
    ('dropped-return', 'next_freq = cpufreq_driver_fast_switch(',
     'cpufreq_driver_fast_switch(', 'policy.cur == 937'),
    ('invalid-overwrite', 'if (next_freq == CPUFREQ_ENTRY_INVALID)',
     'if (false)', 'policy.cur == 937'),
    ('wrong-worker-mask', 'kthread_bind_mask(thread, policy->related_cpus);',
     'kthread_bind_mask(thread, policy->cpus);', 'bound == &related'),
    ('lost-force', 'if (!force && sugov_up_down_rate_limit(',
     'if ((force || !force) && sugov_up_down_rate_limit(', 'sg.next_freq == 1250'),
    ('disabled-default', 'tunables->iowait_boost_enable = true;',
     'tunables->iowait_boost_enable = false;', 'iowait_boost_enable_show(attrs, buf)'),
    ('ignored-disable', 'if (!READ_ONCE(sg_cpu->sg_policy->tunables->iowait_boost_enable))',
     'if (false)', '!sugov_cpu[0].iowait_boost && sg.next_freq == 312'),
    ('residual-applied', 'if (!boost_util ||\n\t    !READ_ONCE(sg_cpu->sg_policy->tunables->iowait_boost_enable))',
     'if (!boost_util)', 'sg.next_freq == 312'),
    ('missed-sibling', 'per_cpu(sugov_cpu, cpu).iowait_boost = 0;',
     'per_cpu(sugov_cpu, 0).iowait_boost = 0;', '!sugov_cpu[1].iowait_boost'),
    ('repeated-enable-resets', 'if (enable)\n\t\treturn count;', 'if (false) return count;',
     'tunables.iowait_boost_enable && sugov_cpu[0].iowait_boost == 2000'),
    ('lost-restore', 'tunables->iowait_boost_enable = cached->iowait_boost_enable;',
     '', 'tunables.iowait_boost_enable == enabled')])

exercise('schedutil-compat', '#define CONFIG_LGE_PERF_SCHEDUTIL_COMPAT 1\n' + code, [
    ('rate-wrong-readback', 'rate = min(tunables->up_rate_limit_us,',
     'rate = max(tunables->up_rate_limit_us,', 'attr->show(set, buf) == len'),
    ('rate-booster-noop', 'if (kstrtouint(buf, 10, &rate))',
     'if (task_is_booster(current)) return count;\n\tif (kstrtouint(buf, 10, &rate))',
     'attr->show(set, buf) == len'),
    ('rate-truncation', '(s64)tunables->up_rate_limit_us * NSEC_PER_USEC',
     'tunables->up_rate_limit_us * NSEC_PER_USEC', 'sg->up_rate_delay_ns == 1000LL * up'),
    ('rate-missed-policy', '\t\tsugov_update_rate_limits(sg_policy);',
     '\t\t{ sugov_update_rate_limits(sg_policy); break; }', 'sg->up_rate_delay_ns == 1000LL * up'),
    ('rate-stale-min', 'sg_policy->min_rate_limit_ns = min(',
     'sg_policy->min_rate_limit_ns = max(', 'sg->min_rate_limit_ns == delay'),
    ('rate-lost-restore', 'tunables->down_rate_limit_us = cached->down_rate_limit_us;',
     '', 'attr->show(set, buf) == len')])
print('PASS schedutil compat off/on, booster, parsing, dual-policy delays and cache rebuild', flush=True)

# Retain the original historical comparison when the base object is available.
# math64.h declares do_div, used by schedutil's own cycle accounting.
base = '97c1beea4278468ddea9f967019211c4330c6f03'
if subprocess.run(['git', '-C', root, 'cat-file', '-e', base], capture_output=True).returncode == 0:
    path = 'kernel/sched/cpufreq_schedutil.c'
    original = subprocess.check_output(['git', '-C', root, 'show', base + ':' + path])
    expected = original.decode().splitlines(keepends=True)
    # Only these edits at these exact base offsets are permitted. Pin the
    # complete added sysfs block rather than deleting arbitrary functions.
    attrs = gov[gov.index('static ssize_t iowait_boost_enable_show'):
                gov.index('static struct governor_attr up_rate_limit_us')]
    assert sha256(attrs.encode()).hexdigest() == '0048913e3120f0ec2d7336a2d344624c738f798ae36c7d06ed9e79e7af46cc1d'
    guard = '!READ_ONCE(sg_cpu->sg_policy->tunables->iowait_boost_enable)'
    expected[44] = '\traw_spinlock_t update_lock;  /* Serializes updates and IOWAIT reset */\n'
    expected[287] = f'\tif (!boost_util ||\n\t    {guard})\n'
    expected[412] = '\t\tgoto unlock;\n'
    expected[416] = ''
    rates = gov[gov.index('/* Serialize rate pairs'):gov.index('static ssize_t hispeed_load_show')]
    assert sha256(rates.encode()).hexdigest() == '1fa54804652297c92a75c4d14c817645407b36405805358ade2ef24007300886'
    # Preserve original indices for all subsequent insertions.
    expected[646:718] = [rates] + [''] * 71
    expected[1073:1078] = ['\tmutex_lock(&rate_limit_lock);\n',
                           '\tsugov_update_rate_limits(sg_policy);\n',
                           '\tmutex_unlock(&rate_limit_lock);\n', '', '']
    additions = {
        797: '#ifdef CONFIG_LGE_PERF_SCHEDUTIL_COMPAT\n\t&rate_limit_us.attr,\n#endif\n',
        922: '\tmutex_lock(&rate_limit_lock);\n',
        924: '\tmutex_unlock(&rate_limit_lock);\n',
        14: '#include <linux/math64.h>\n',
        36: '\tbool iowait_boost_enable;\n',
        270: f'\tif ({guard})\n\t\treturn;\n\n',
        408: '\traw_spin_lock(&sg_policy->update_lock);\n',
        462: 'unlock:\n',
        788: attrs,
        793: 'static struct governor_attr iowait_boost_enable = __ATTR_RW(iowait_boost_enable);\n',
        800: '\t&iowait_boost_enable.attr,\n',
        920: '\tcached->iowait_boost_enable = READ_ONCE(tunables->iowait_boost_enable);\n',
        942: '\ttunables->iowait_boost_enable = cached->iowait_boost_enable;\n',
        992: '\ttunables->iowait_boost_enable = true;\n',
        1071: '\tunsigned long flags;\n',
        1084: '\traw_spin_lock_irqsave(&sg_policy->update_lock, flags);\n',
        1093: '\traw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);\n',
    }
    for offset in sorted(additions, reverse=True):
        expected.insert(offset, additions[offset])
    assert (root / path).read_bytes() == ''.join(expected).encode(), path
    path = 'drivers/cpufreq/Kconfig'
    assert (root / path).read_bytes() == subprocess.check_output(['git', '-C', root, 'show', base + ':' + path]), path
    print('PASS historical schedutil with exact math64/IOWAIT/rate delta and unchanged CPUFreq choices', flush=True)
else:
    print('SKIP historical comparison: base object unavailable', flush=True)
subprocess.run([sys.executable, '-I', here / 'default_tests.py', '--src', root, '--out', out], check=True)
