#!/usr/bin/env python3
"""Grow translated startup coverage at observed missing guest PCs; stop at real errors."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--exe', type=Path, default=ROOT/'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe')
p.add_argument('--output', type=Path, default=ROOT/'analysis/arm64')
p.add_argument('--steps', type=int, default=32)
p.add_argument('--native', action='store_true')
p.add_argument('--softfloat', type=Path)
a = p.parse_args()
os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])
os.nice(15)
out = a.output.resolve()
out.mkdir(parents=True, exist_ok=True)
entries = out/'entries.txt'
if not entries.exists(): entries.write_text('00fdeb47\n00feda9e\n00fde9da\n')
for iteration in range(a.steps):
    build = [sys.executable, str(ROOT/'tools/build_arm64.py'), '--exe', str(a.exe.resolve()), '--output', str(out), '--entries', str(entries), '--incremental']
    if a.native: build.append('--native')
    if a.softfloat: build += ['--softfloat', str(a.softfloat.resolve())]
    with (out/'build.log').open('w') as log:
        subprocess.run(build, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, check=True)
    command = [str(out/'mgr-cpu'), str(a.exe.resolve())]
    if not a.native: command.insert(0, 'qemu-aarch64-static')
    result = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
    print(result.stdout, end='', flush=True)
    (out/f'run-{iteration:03}.log').write_text(result.stdout)
    if result.returncode != 70: sys.exit(result.returncode)
    missing = re.search(r'STOP status=70 pc=([0-9a-f]+)', result.stdout)
    if not missing: sys.exit('Missing-code exit without address')
    roots = set(entries.read_text().lower().split())
    pc = missing.group(1)
    if pc in roots: sys.exit(f'Already translated PC {pc} still missing; lifter/runtime defect')
    roots.add(pc)
    entries.write_text('\n'.join(sorted(roots))+'\n')
sys.exit('Growth step budget exhausted; entries preserved for next run')
