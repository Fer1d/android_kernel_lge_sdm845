# SPDX-License-Identifier: GPL-2.0
"""Shared CLI and isolated build directory for host tests."""
import argparse
import os
from pathlib import Path
import tempfile


def setup(description):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument('--src', type=Path, default=Path(__file__).resolve().parents[4],
                        help='kernel source root (default: tree containing this script)')
    parser.add_argument('--out', type=Path, required=True,
                        help='directory outside the kernel tree for retained artifacts')
    args = parser.parse_args()
    src, parent = args.src.resolve(), args.out.resolve()
    if not __debug__:
        parser.error('assertions must be enabled')
    if not (src / 'kernel/sched/cpufreq_schedutil.c').is_file():
        parser.error('--src must contain schedutil')
    if parent == src or src in parent.parents:
        parser.error('--out must be outside the source tree')
    parent.mkdir(parents=True, exist_ok=True)
    out = Path(tempfile.mkdtemp(prefix='schedutil-', dir=parent))
    os.environ['TMPDIR'] = str(out)
    os.chdir(out)
    print('Generated test artifacts:', out, flush=True)
    return src, out
