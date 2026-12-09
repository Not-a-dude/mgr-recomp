#!/usr/bin/env python3
"""Lift/cache additional game PCs observed at runtime outside catalog heads."""
import argparse
import csv
import json
import os
from pathlib import Path
import subprocess

from lift_arm64_batches import ROOT, PINNED, digest


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--entry',action='append',default=[],help='observed guest PC in hex')
    p.add_argument('--entries',type=Path,help='observed startup entry list; only noncatalog heads are selected')
    p.add_argument('--exe',type=Path,default=ROOT/'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe')
    p.add_argument('--batches',type=Path,default=ROOT/'analysis/arm64-batches')
    p.add_argument('--softfloat',type=Path,required=True)
    p.add_argument('--lifter',type=Path,default=ROOT/'tools/bin/arm64-lift-driver')
    a=p.parse_args()
    os.sched_setaffinity(0,sorted(os.sched_getaffinity(0))[:2]);os.nice(15)
    if digest(a.exe)!=PINNED:p.error('Unexpected game EXE hash')
    ranges=ROOT/'analysis/catalog/full/function_ranges.tsv'
    switches=ROOT/'analysis/catalog/full/verified_switch_targets.tsv'
    known={int(row['entry'],16) for row in csv.DictReader(ranges.open(),delimiter='\t')}
    batch=a.batches.resolve()/'batch-extra-runtime'; batch.mkdir(parents=True,exist_ok=True)
    entries=batch/'entries.txt'
    roots={int(x,16) for x in entries.read_text().split()} if entries.exists() else set()
    roots.update(int(x,16) for x in a.entry)
    if a.entries:roots.update(int(x,16) for x in a.entries.read_text().split() if int(x,16) not in known)
    if not roots:p.error('No observed extra PCs supplied')
    roots=sorted(roots)
    key=json.dumps([[PINNED,digest(a.lifter),digest(ranges),digest(switches)],roots])
    marker=batch/'complete.json'
    def run(command,log):subprocess.run(list(map(str,command)),cwd=ROOT,stdout=log,stderr=subprocess.STDOUT,check=True)
    if not(marker.exists() and marker.read_text()==key and (batch/'game.bc').exists()):
        marker.unlink(missing_ok=True)
        entries.write_text(''.join(f'{pc:08x}\n' for pc in roots))
        with (batch/'lift.log').open('w') as log:
            run([a.lifter.resolve(),'--exe',a.exe.resolve(),'--ranges',ranges,'--switch-targets',switches,'--entries-file',entries,'--output',batch/'game.bc','--metadata',batch/'game.tsv'],log)
        marker.write_text(key)
    legalizer=a.softfloat.resolve()/'arm64-fp80-legalize'
    code_key=[[digest(legalizer),subprocess.check_output(['llc','--version'],text=True)],digest(batch/'game.bc')]
    stamp=batch/'aarch64-codegen.json'
    obj=batch/'game-aarch64.o'
    if not(stamp.exists() and json.loads(stamp.read_text())=={'key':code_key,'status':'ok'} and obj.exists()):
        with (batch/'codegen.log').open('w') as log:
            run([legalizer,batch/'game.bc',batch/'game-soft.bc'],log)
            pending=batch/'game-aarch64.o.pending'
            run(['llc','-mtriple=aarch64-linux-gnu','-filetype=obj','-relocation-model=pic','-mattr=+v8.2a,+fp16,+dotprod','-O2',batch/'game-soft.bc','-o',pending],log)
            pending.replace(obj)
        stamp.write_text(json.dumps({'key':code_key,'status':'ok'}))
    print(f'Additional observed PCs: {len(roots)}; compiled {obj}')

if __name__=='__main__':main()
