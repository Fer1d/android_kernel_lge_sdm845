# SPDX-License-Identifier: GPL-2.0
"""Resolve G7 and isolated Kconfigs, then host-link the actual default providers."""
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess

setup = runpy.run_path(str(Path(__file__).with_name('test_support.py')))['setup']
root, out = setup('Default governor and elevator source regression tests')

# Build only the shipped host parser, not a kernel or any target objects.
ksrc = root / 'scripts/kconfig'
for name in ('zconf.tab', 'zconf.lex', 'zconf.hash'):
    shutil.copyfile(ksrc / (name + '.c_shipped'), out / (name + '.c'))
conf = out / 'conf'
subprocess.run(['cc', '-std=gnu99', '-D_GNU_SOURCE', '-I', ksrc,
                ksrc / 'conf.c', out / 'zconf.tab.c', '-o', conf], check=True)

# ARM64 always has SMP. Use the real choice menus in a small wrapper to
# exercise unavailable dependencies and selects independently of G7 defaults.
kfile = out / 'Kconfig.test'
kfile.write_text('mainmenu "Host default tests"\n' + ''.join(
    f'config {name}\n\tbool "{name}"\n'
    for name in ('MODULES', 'BLOCK', 'SMP', 'THERMAL', 'BLK_CGROUP', 'IRQ_WORK', 'SRCU')) +
    'source "block/Kconfig.iosched"\nsource "drivers/cpufreq/Kconfig"\n')


def resolve(name, lines=None):
    work = out / name
    work.mkdir()
    config = work / '.config'
    env = dict(os.environ, srctree=str(root), ARCH='arm64', SRCARCH='arm64',
               KERNELVERSION='4.9.337', KCONFIG_CONFIG=str(config),
               KCONFIG_AUTOCONFIG=str(work / 'auto.conf'),
               KCONFIG_AUTOHEADER=str(work / 'autoconf.h'))
    if lines is None:
        args = ['--defconfig=' + str(root / 'arch/arm64/configs/STB_EM_defconfig'),
                root / 'Kconfig']
    else:
        config.write_text('\n'.join(lines) + '\n')
        args = ['--olddefconfig', kfile]
    result = subprocess.run([conf, *args], cwd=work, env=env,
                            text=True, capture_output=True)
    assert result.returncode == 0 and 'warning:' not in result.stderr, result.stderr
    return dict(re.findall(r'^CONFIG_(\w+)=(.*)$', config.read_text(), re.M))


choice = 'CPU_FREQ_DEFAULT_GOV_'
base = ['CONFIG_BLOCK=y', 'CONFIG_CPU_FREQ=y', 'CONFIG_SMP=y']
select = 'CONFIG_CPU_FREQ_DEFAULT_GOV_SCHEDUTIL=y'
g7 = resolve('g7')
active = resolve('adios', base + [select, 'CONFIG_DEFAULT_ADIOS=y',
    'CONFIG_IOSCHED_ADIOS=y', 'CONFIG_IOSCHED_ANXIETY=y',
    '# CONFIG_CPU_FREQ_GOV_SCHEDUTIL is not set',
    '# CONFIG_CPU_FREQ_GOV_PERFORMANCE is not set'])
for cfg in (g7, active):
    assert [k for k, v in cfg.items() if k.startswith(choice) and v == 'y'] == [choice + 'SCHEDUTIL']
    for symbol in ('CPU_FREQ_GOV_SCHEDUTIL',
                   'CPU_FREQ_GOV_PERFORMANCE', 'IRQ_WORK', 'CPU_FREQ_GOV_ATTR_SET',
                   'IOSCHED_ADIOS', 'IOSCHED_ANXIETY'):
        assert cfg.get(symbol) == 'y', symbol
for symbol in ('LTO_NONE', 'SCHED_WALT', 'UCLAMP_TASK', 'DEFAULT_ANXIETY'):
    assert g7.get(symbol) == 'y', symbol
assert g7['DEFAULT_IOSCHED'] == '"anxiety"'
assert active['DEFAULT_ADIOS'] == 'y' and active['DEFAULT_IOSCHED'] == '"adios"'
for name, dep in (('no-smp', 'CPU_FREQ'), ('no-cpufreq', 'SMP')):
    cfg = resolve(name, [f'CONFIG_{dep}=y', select, 'CONFIG_CPU_FREQ_GOV_SCHEDUTIL=y'])
    assert cfg.get(choice + 'SCHEDUTIL') != 'y' and cfg.get('CPU_FREQ_GOV_SCHEDUTIL') != 'y', name
cfg = resolve('no-adios', base + ['CONFIG_DEFAULT_ADIOS=y'])
assert cfg.get('DEFAULT_ADIOS') != 'y' and cfg['DEFAULT_IOSCHED'] == '"cfq"'
cfg = resolve('built-in', base + ['CONFIG_CPU_FREQ_GOV_SCHEDUTIL=y', 'CONFIG_IOSCHED_ADIOS=y'])
assert cfg['CPU_FREQ_GOV_SCHEDUTIL'] == cfg['IOSCHED_ADIOS'] == 'y'
assert cfg[choice + 'PERFORMANCE'] == 'y' and cfg['DEFAULT_IOSCHED'] == '"cfq"'
print('PASS G7 non-LTO defconfig: schedutil + Anxiety; explicit ADIOS, selects and unavailable choices')

# Strip kernel includes at the host boundary only. Check provider identity
# against independent targets, not against a name inferred from the return.
targets = {'PERFORMANCE': 'cpufreq_gov_performance', 'POWERSAVE': 'cpufreq_gov_powersave',
           'USERSPACE': 'cpufreq_gov_userspace', 'ONDEMAND': 'od_dbs_gov.gov',
           'CONSERVATIVE': 'cs_governor.gov', 'INTERACTIVE': 'interactive_gov.gov',
           'SCHEDUTIL': 'schedutil_gov'}
drivers = root / 'drivers/cpufreq'
paths = list(drivers.glob('*.c')) + [root / 'kernel/sched/cpufreq_schedutil.c']
signature = r'struct cpufreq_governor \*cpufreq_default_governor\(void\)'
providers = [p for p in paths if re.search('^' + signature, p.read_text(), re.M)]
assert len(providers) == len(targets), providers
body = signature + r'\s*\{[^}]*\}'
weak = re.search('__weak ' + body, (drivers / 'cpufreq.c').read_text()).group()
weakfile = out / 'weak.c'
weakfile.write_text('#define __weak __attribute__((weak))\n#define NULL ((void *)0)\n'
                    'struct cpufreq_governor;\n' + weak)


def preprocess(path, cfg):
    text = re.sub(r'^\s*#\s*include[^\n]*', '', path.read_text(), flags=re.M)
    defines = ['-DCONFIG_' + k for k, v in cfg.items() if v == 'y']
    return subprocess.check_output(['cc', '-E', '-P', *defines, '-x', 'c', '-'],
                                   input=text, text=True)


for name, target in targets.items():
    cfg = g7 if name == 'SCHEDUTIL' else resolve(name, base + ['CONFIG_' + choice + name + '=y'])
    assert [k for k, v in cfg.items() if k.startswith(choice) and v == 'y'] == [choice + name]
    assert cfg['CPU_FREQ_GOV_' + name] == 'y'
    bodies = [b for path in providers for b in re.findall(body, preprocess(path, cfg))]
    assert len(bodies) == 1, (name, bodies)
    decl = ('static struct { struct cpufreq_governor gov; } ' + target.split('.')[0]
            if '.' in target else 'static struct cpufreq_governor ' + target)
    unit = out / ('provider-' + name.lower() + '.c')
    unit.write_text('struct cpufreq_governor { int unused; };\n' + decl + ';\n' + bodies[0] +
                    '\nint main(void) { return cpufreq_default_governor() != &' + target + '; }\n')
    exe = unit.with_suffix('')
    subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', unit, weakfile, '-o', exe], check=True)
    subprocess.run([exe], check=True)
perf = preprocess(drivers / 'cpufreq_performance.c', g7)
assert re.search(r'cpufreq_fallback_governor\(void\)\s*\{\s*return &cpufreq_gov_performance;', perf)
assert 'fs_initcall(cpufreq_gov_performance_init);' in perf
assert 'fs_initcall(sugov_register);' in preprocess(root / 'kernel/sched/cpufreq_schedutil.c', g7)
print('PASS seven singleton strong defaults linked with weak core, performance fallback and initcalls')
