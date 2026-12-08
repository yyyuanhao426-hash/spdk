#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Compile the real journal, block its sink, and stress publication locally."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--sanitize', action='store_true')
args = parser.parse_args()
flags = shlex.split(os.environ.get('CC', 'cc')) + [
    '-D_GNU_SOURCE', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-UNDEBUG',
    '-pthread', '-I' + str(ROOT / 'include')]
if args.sanitize:
    flags += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-no-pie']
with tempfile.TemporaryDirectory(prefix='spdk-diag-async-') as tmp:
    binary = str(Path(tmp) / 'test')
    subprocess.run(flags + [str(ROOT / 'test/diag_async/async.c'), '-o', binary], check=True)
    for mode in ([], ['stress']):
        subprocess.run([binary, *mode], check=True, timeout=15)
