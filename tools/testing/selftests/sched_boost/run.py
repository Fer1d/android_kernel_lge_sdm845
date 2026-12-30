#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host-only sched_boost regression. Run with python3 run.py [TMPDIR]."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
KERNEL = HERE.parents[3] / 'kernel'
SCHED = KERNEL / 'sched'
OPTION = 'CONFIG_LGE_PERF_SCHED_BOOST_COMPAT'


def section(text, start, stop):
    pos = text.index(start)
    return text[pos:text.index(stop, pos)]


def function(text, start):
    return section(text, start, '\n}') + '\n}\n'


def source():
    ctl = (KERNEL / 'sysctl.c').read_text()
    boost = (SCHED / 'boost.c').read_text()
    tune = (SCHED / 'tune.c').read_text()
    walt = (SCHED / 'walt.c').read_text()
    header = (SCHED / 'sched.h').read_text()
    assert ctl.count('"sched_boost"') == 1
    entry = section(ctl, '#ifdef ' + OPTION, '#endif')
    assert '"sched_boost"' in entry
    return '\n'.join([
        section(header, 'enum sched_boost_policy {', '\n/*'),
        section(ctl, '#define SYSCTL_WRITES_LEGACY', '\nstatic int proc_'),
        function(ctl, 'static void proc_skip_spaces('),
        section(ctl, '#define TMPBUFLEN', 'static int do_proc_douintvec_conv('),
        section(ctl, 'static const char proc_wspace_sep[]', '/**\n * proc_dointvec -'),
        section(ctl, 'struct do_proc_dointvec_minmax_conv_param {',
                'static int do_proc_dointvec_minmax_conv('),
        function(ctl, 'static int do_proc_dointvec_minmax_conv('),
        function(ctl, 'int proc_dointvec_minmax('),
        function(tune, 'void update_cgroup_boost_settings('),
        function(tune, 'void restore_cgroup_boost_settings('),
        function(walt, 'unsigned int update_freq_aggregate_threshold('),
        section(boost, 'unsigned int sysctl_sched_boost;', 'static inline void boost_kick('),
        '#define update_cgroup_boost_settings() (updates++, update_cgroup_boost_settings())',
        '#define restore_cgroup_boost_settings() (restores++, restore_cgroup_boost_settings())',
        '#define update_freq_aggregate_threshold(t) (thresholds++, update_freq_aggregate_threshold(t))',
        section(boost, 'static void set_boost_policy(', 'void sched_boost_parse_dt('),
        boost[boost.index('int sched_set_boost('):],
        'static struct ctl_table entries[] = {', entry, '#endif', '{ 0 } };',
    ])


def main():
    with tempfile.TemporaryDirectory(dir=sys.argv[1] if len(sys.argv) > 1 else None) as tmp:
        work = Path(tmp).resolve()
        (work / 'actual.h').write_text(source())
        exe = work / 'test'
        cmd = shlex.split(os.environ.get('HOSTCC', 'cc'))
        cmd += ['-std=gnu11', '-Wall', '-Werror', '-I', str(work),
                str(HERE / 'test.c'), '-o', str(exe)]
        for opts in ([], ['-D' + OPTION]):
            subprocess.run(cmd + opts, check=True, env=dict(os.environ, TMPDIR=str(work)))
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    main()
