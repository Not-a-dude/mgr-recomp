#!/usr/bin/env python3
"""Legalize/cache AArch64 objects from locally lifted batches; retain failures."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]

def sha(path):
    with path.open('rb') as f: return hashlib.file_digest(f,'sha256').hexdigest()

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--batches',type=Path,default=ROOT/'analysis/arm64-batches')
    p.add_argument('--softfloat',type=Path,required=True)
    p.add_argument('--start',type=int,default=0)
    p.add_argument('--count',type=int,default=1,help='zero means all currently completed batches')
    a=p.parse_args()
    if a.start<0 or a.count<0: p.error('Invalid batch interval')
    os.sched_setaffinity(0,sorted(os.sched_getaffinity(0))[:2])
    os.nice(15)
    legalizer=a.softfloat.resolve()/'arm64-fp80-legalize'
    tool_key=[sha(legalizer),subprocess.check_output(['llc','--version'],text=True)]
    batches=sorted(a.batches.resolve().glob('batch-*'))
    selected=batches[a.start:a.start+a.count if a.count else None]
    failures=[]
    for batch in selected:
        if not (batch/'complete.json').exists():
            print(f'{batch.name}: pending lift',flush=True)
            continue
        key=[tool_key,sha(batch/'game.bc')]
        stamp=batch/'aarch64-codegen.json'
        obj=batch/'game-aarch64.o'
        if stamp.exists():
            saved=json.loads(stamp.read_text())
            if saved['key']==key and (saved['status']!='ok' or obj.exists()):
                print(f'{batch.name}: cached {saved["status"]}',flush=True)
                if saved['status']!='ok': failures.append(batch.name)
                continue
        status='ok'
        commands=[[legalizer,batch/'game.bc',batch/'game-soft.bc'],
                  ['llc','-mtriple=aarch64-linux-gnu','-filetype=obj','-relocation-model=pic','-O1',batch/'game-soft.bc','-o',obj]]
        with (batch/'codegen.log').open('w') as log:
            for command in commands:
                result=subprocess.run(list(map(str,command)),stdout=log,stderr=subprocess.STDOUT)
                if result.returncode:
                    status='failed'
                    obj.unlink(missing_ok=True)
                    failures.append(batch.name)
                    break
        stamp.write_text(json.dumps({'key':key,'status':status}))
        print(f'{batch.name}: {status}',flush=True)
    if failures: p.exit(1,f'Codegen failures: {failures}\n')

if __name__=='__main__': main()
