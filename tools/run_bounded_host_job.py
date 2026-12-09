#!/usr/bin/env python3
"""Run one host build/analysis job without exhausting the desktop's resources."""
import argparse
import fcntl
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
GIB = 1024 ** 3

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', action='store_true')
    parser.add_argument('command', nargs=argparse.REMAINDER)
    args = parser.parse_args()
    memory = dict(line.split(':', 1) for line in Path('/proc/meminfo').read_text().splitlines())
    available = int(memory['MemAvailable'].split()[0]) * 1024
    free = shutil.disk_usage(ROOT).free
    print(f'Available RAM {available / GIB:.2f} GiB; disk {free / GIB:.2f} GiB', flush=True)
    if available < 2 * GIB or free < 4 * GIB:
        print('Refusing heavy host work: require 2 GiB available RAM and 4 GiB free disk.', file=sys.stderr)
        return 2
    if args.check:
        return 0
    command = args.command
    if command[:1] == ['--']:
        command = command[1:]
    if not command:
        parser.error('command required')
    if not shutil.which('systemd-run'):
        parser.error('systemd-run required; no unbounded fallback')
    runtime = Path(os.environ.get('XDG_RUNTIME_DIR', f'/run/user/{os.getuid()}'))
    with (runtime / 'mgr-heavy-host-job.lock').open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print('Another bounded host job is running.', file=sys.stderr)
            return 2
        return subprocess.run([
            'systemd-run', '--user', '--scope', '--quiet', '--collect',
            f'--unit=mgr-host-budget-{os.getpid()}',
            '-p', 'MemoryHigh=640M', '-p', 'MemoryMax=768M',
            '-p', 'MemorySwapMax=256M',
            'taskset', '-c', '0,1', 'nice', '-n', '15', 'ionice', '-c', '3',
            *command,
        ], pass_fds=(lock.fileno(),)).returncode

if __name__ == '__main__':
    raise SystemExit(main())
