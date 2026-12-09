#!/usr/bin/env python3
"""Cache bounded batches of locally supplied game code for the AArch64 port.

This prepares LLVM bitcode only. It does not assert that every batch can already
be legalized, linked or executed. Resume skips batches with matching input keys.
"""
import argparse
import csv
import hashlib
import json
import os
import re
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PINNED = '7174741f46ab4c222304b0f1b9291a2281d53368016347e65d2ea404ff07ad34'

def digest(path):
    with path.open('rb') as f: return hashlib.file_digest(f, 'sha256').hexdigest()

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--exe', type=Path, default=ROOT/'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe')
    p.add_argument('--output', type=Path, default=ROOT/'analysis/arm64-batches')
    p.add_argument('--batch-size', type=int, default=128)
    p.add_argument('--start', type=int, default=0)
    p.add_argument('--count', type=int, default=1, help='number of batches; zero means all remaining')
    p.add_argument('--lifter', type=Path, default=ROOT/'tools/bin/arm64-lift-driver')
    p.add_argument('--entries-file', type=Path, help='explicit hexadecimal roots, one per line, or entry/address TSV')
    p.add_argument('--prefix', default='batch', help='safe batch directory prefix (batch or batch-...)')
    a = p.parse_args()
    if a.batch_size < 1 or a.start < 0 or a.count < 0: p.error('Invalid batch interval')
    if not re.fullmatch(r'batch(?:-[a-z0-9]+(?:-[a-z0-9]+)*)?',a.prefix):
        p.error('Prefix must be batch or batch- followed by lowercase alphanumeric words')
    if a.entries_file and a.prefix=='batch':
        p.error('Explicit entries require a separate --prefix to protect catalog batches')
    os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])
    os.nice(15)
    if digest(a.exe) != PINNED: p.error('Unexpected game EXE hash')
    if not a.lifter.exists():
        subprocess.run([sys.executable, ROOT/'tools/build_arm64_lifter.py', '--output', a.lifter], check=True)
    tables = [ROOT/'analysis/catalog/full/function_ranges.tsv', ROOT/'analysis/catalog/full/verified_switch_targets.tsv']
    if a.entries_file:
        lines=[line for line in a.entries_file.read_text().splitlines() if line.strip() and not line.lstrip().startswith('#')]
        if lines and '\t' in lines[0]:
            rows=csv.DictReader(lines,delimiter='\t')
            field='entry' if 'entry' in rows.fieldnames else 'address'
            entries=sorted({int(row[field],16) for row in rows})
        else:
            entries=sorted({int(line.strip(),16) for line in lines})
        if any(entry<0 or entry>0xffffffff for entry in entries): p.error('Root outside 32-bit address space')
    else:
        with tables[0].open() as f:
            entries = sorted({int(row['entry'],16) for row in csv.DictReader(f, delimiter='\t')})
    fingerprint = [PINNED, digest(a.lifter), *map(digest, tables)]
    if a.entries_file: fingerprint.append(['explicit-entries-v1',digest(a.entries_file)])
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    total = (len(entries) + a.batch_size - 1)//a.batch_size
    end = total if not a.count else min(total, a.start+a.count)
    failures = []
    for index in range(a.start,end):
        group = entries[index*a.batch_size:(index+1)*a.batch_size]
        batch = out/f'{a.prefix}-{index:05}'
        batch.mkdir(exist_ok=True)
        key = json.dumps([fingerprint, group])
        marker = batch/'complete.json'
        if marker.exists() and marker.read_text() == key and (batch/'game.bc').exists() and (batch/'game.tsv').exists():
            print(f'{index+1}/{total}: cached', flush=True)
            continue
        marker.unlink(missing_ok=True)
        (batch/'entries.txt').write_text(''.join(f'{entry:08x}\n' for entry in group))
        command = [a.lifter.resolve(), '--exe', a.exe.resolve(), '--ranges', tables[0],
                   '--switch-targets', tables[1], '--entries-file', batch/'entries.txt',
                   '--output', batch/'game.bc', '--metadata', batch/'game.tsv']
        with (batch/'lift.log').open('w') as log:
            result = subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT)
        if result.returncode:
            failures.append(index)
            print(f'{index+1}/{total}: FAILED ({result.returncode}); see {batch / "lift.log"}', flush=True)
        else:
            pending=marker.with_suffix('.json.pending')
            pending.write_text(key)
            pending.replace(marker)
            print(f'{index+1}/{total}: lifted {len(group)} function roots', flush=True)
    if failures: p.exit(1, f'Failed batch indices: {failures}\n')

if __name__ == '__main__': main()
