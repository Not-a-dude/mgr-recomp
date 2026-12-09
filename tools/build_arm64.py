#!/usr/bin/env python3
"""Build local AArch64/native CPU execution probe from a user-supplied PE."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]

def run(args):
    subprocess.run([str(a) for a in args], cwd=ROOT, check=True)

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--exe', type=Path, default=ROOT/'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe')
    p.add_argument('--output', type=Path, default=ROOT/'analysis/arm64')
    p.add_argument('--entries', type=Path)
    p.add_argument('--lifter', type=Path, default=ROOT/'tools/bin/arm64-lift-driver')
    p.add_argument('--native', action='store_true')
    p.add_argument('--reuse-ir', action='store_true')
    p.add_argument('--incremental', action='store_true', help='reuse matching translated code while rebuilding changed runtime sources')
    p.add_argument('--softfloat', type=Path, help='directory with arm64-fp80-legalize and target-matching libmgr-softfloat80.a')
    a = p.parse_args()
    available = sorted(os.sched_getaffinity(0))
    os.sched_setaffinity(0, available[:2])
    os.nice(15)
    expected = '7174741f46ab4c222304b0f1b9291a2281d53368016347e65d2ea404ff07ad34'
    if hashlib.file_digest(a.exe.open('rb'), 'sha256').hexdigest() != expected:
        p.error('Game EXE hash differs from the verified local build; refresh analysis before lifting')
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    entries = a.entries or out/'entries.txt'
    if not entries.exists():
        entries.write_text('00FDEB47\n00FEDA9E\n00FDE9DA\n')
    def sha(path):
        with path.open('rb') as source:
            return hashlib.file_digest(source, 'sha256').hexdigest()

    if not a.lifter.exists() and not a.reuse_ir:
        run(['python3', ROOT/'tools/build_arm64_lifter.py', '--output', a.lifter])
    ranges = ROOT/'analysis/catalog/full/function_ranges.tsv'
    switches = ROOT/'analysis/catalog/full/verified_switch_targets.tsv'
    lift_key = [expected, sha(entries), sha(ranges), sha(switches), sha(a.lifter) if a.lifter.exists() else None]
    lift_stamp = out/'lift-input.json'
    cached_lift = (a.incremental and lift_stamp.exists()
                   and json.loads(lift_stamp.read_text()) == lift_key
                   and (out/'game.bc').exists() and (out/'game.tsv').exists())
    if not a.reuse_ir and not cached_lift:
      if not a.lifter.exists():
          run(['python3', ROOT/'tools/build_arm64_lifter.py', '--output', a.lifter])
      run([a.lifter, '--exe', a.exe.resolve(), '--ranges', ROOT/'analysis/catalog/full/function_ranges.tsv',
         '--switch-targets', ROOT/'analysis/catalog/full/verified_switch_targets.tsv',
         '--entries-file', entries.resolve(), '--output', out/'game.bc', '--metadata', out/'game.tsv'])
      lift_stamp.write_text(json.dumps(lift_key))
    traces = {int(r['address'],16):r['name'] for r in csv.DictReader((out/'game.tsv').open(), delimiter='\t') if r['kind']=='trace'}
    lookup = '#include "runtime.h"\n'
    lookup += ''.join(f'extern "C" Memory *{name}(State *, uint32_t, Memory *);\n' for name in traces.values())
    lookup += 'extern "C" MgrLiftedFunction __mgr_lookup(uint32_t pc) { switch(pc) {\n'
    lookup += ''.join(f'case 0x{pc:x}: return &{name};\n' for pc,name in sorted(traces.items()))
    lookup += 'default: return nullptr; }}\n'
    lookup_file = out/'lookup.cpp'
    if not lookup_file.exists() or lookup_file.read_text() != lookup:
        lookup_file.write_text(lookup)
    target = 'x86_64-linux-gnu' if a.native else 'aarch64-linux-gnu'
    target_file = out/'target.txt'
    if target_file.exists() and target_file.read_text() != target:
        p.error('Output directory belongs to a different CPU target; select another output directory')
    target_file.write_text(target)
    code = out/'game.bc'
    if a.softfloat:
        code = out/'game-soft.bc'
        soft_key = [sha(out/'game.bc'), sha(a.softfloat/'arm64-fp80-legalize')]
        soft_stamp = out/'soft-input.json'
        if not (a.incremental and code.exists() and soft_stamp.exists()
                and json.loads(soft_stamp.read_text()) == soft_key):
            run([a.softfloat/'arm64-fp80-legalize', out/'game.bc', code])
            soft_stamp.write_text(json.dumps(soft_key))
    code_key = [sha(code), target, 'O1', 'pic', subprocess.check_output(['llc', '--version'], text=True)]
    code_stamp = out/'codegen-input.json'
    cached_code = (a.incremental and (out/'game.o').exists() and code_stamp.exists()
                   and json.loads(code_stamp.read_text()) == code_key)
    manual_reuse = (a.reuse_ir and (out/'game.o').exists()
                    and (out/'game.o').stat().st_mtime >= code.stat().st_mtime)
    if not (cached_code or manual_reuse):
        pending = out/'game.o.pending'
        run(['llc', '-mtriple='+target, '-filetype=obj', '-relocation-model=pic', '-O1', code, '-o', pending])
        pending.replace(out/'game.o')
        code_stamp.write_text(json.dumps(code_key))
    flags = ['clang++', '--target='+target]
    if not a.native: flags += ['--sysroot=/usr/aarch64-linux-gnu']
    flags += ['-std=c++17', '-O1', '-DADDRESS_SIZE_BITS=32', '-isystem', ROOT/'third_party/remill/include', '-I', ROOT/'runtime/arm64']
    objects = [out/'game.o']
    for src in [*map(lambda n: ROOT/'runtime/arm64'/n, ['guest_memory.cpp','pe_image.cpp','win32_bootstrap.cpp','win32_files.cpp','win32_sync.cpp','runtime.cpp','main.cpp']), out/'lookup.cpp']:
        obj = out/(src.stem+'.o')
        dependencies = [src, *list((ROOT/'runtime/arm64').glob('*.h'))]
        if not obj.exists() or obj.stat().st_size == 0 or any(d.stat().st_mtime > obj.stat().st_mtime for d in dependencies):
            pending = obj.with_suffix('.o.pending')
            run([*flags, '-c', src, '-o', pending])
            pending.replace(obj)
        objects.append(obj)
    if a.softfloat: objects.append(a.softfloat/'libmgr-softfloat80.a')
    link_flags = [] if a.native else ['-static', '-fuse-ld=lld']
    run([*flags, *link_flags, *objects, '-pthread', '-lm', '-o', out/'mgr-cpu'])
    print(f'Built {target}: {out / "mgr-cpu"}; {len(traces)} translated traces')

if __name__ == '__main__': main()
