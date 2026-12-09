#!/usr/bin/env python3
"""Run the full-catalog CPU build, adding observed missing entries until a boundary."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--exe',type=Path,default=ROOT/'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe')
p.add_argument('--batches',type=Path,default=ROOT/'analysis/arm64-batches')
p.add_argument('--output',type=Path,default=ROOT/'analysis/arm64-full')
p.add_argument('--softfloat',type=Path,required=True)
p.add_argument('--steps',type=int,default=1)
p.add_argument('--timeout',type=int,default=60)
p.add_argument('--direct',action='store_true',help='execute directly on an AArch64 host instead of QEMU')
a=p.parse_args()
if a.steps<1 or a.timeout<1:p.error('Positive step and execution limits required')
os.sched_setaffinity(0,sorted(os.sched_getaffinity(0))[:2]);os.nice(15)
out=a.output.resolve();out.mkdir(parents=True,exist_ok=True)
prior=[int(path.stem.rsplit('-',1)[1]) for path in out.glob('run-*.log')]
first=max(prior,default=-1)+1
for iteration in range(first,first+a.steps):
    command=[sys.executable,ROOT/'tools/link_arm64_batches.py','--batches',a.batches.resolve(),'--output',out,'--softfloat',a.softfloat.resolve()]
    with (out/'link.log').open('w') as log:subprocess.run(list(map(str,command)),cwd=ROOT,stdout=log,stderr=subprocess.STDOUT,check=True)
    command=[str(out/'mgr-cpu'),str(a.exe.resolve())]
    if not a.direct:command.insert(0,'qemu-aarch64-static')
    try:result=subprocess.run(command,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=a.timeout)
    except subprocess.TimeoutExpired as error:
        output=error.stdout or b''
        if isinstance(output,bytes):output=output.decode(errors='replace')
        (out/f'run-{iteration:03}.log').write_text(output+'\nCPU execution timeout\n')
        p.exit(124,'CPU execution timed out; inspect the numbered run log\n')
    (out/f'run-{iteration:03}.log').write_text(result.stdout)
    (out/'runtime.log').write_text(result.stdout)
    print(result.stdout,end='',flush=True)
    if result.returncode!=70:sys.exit(result.returncode)
    match=re.search(r'STOP status=70 pc=([0-9a-f]+)',result.stdout)
    if not match:p.exit(1,'Missing-code exit without guest PC\n')
    pc=match.group(1)
    entries=a.batches/'batch-extra-runtime/entries.txt'
    known={int(x,16) for x in entries.read_text().split()} if entries.exists() else set()
    if int(pc,16) in known:p.exit(1,f'Previously lifted extra PC {pc} still missing; inspect linker metadata\n')
    command=[sys.executable,ROOT/'tools/lift_arm64_extra.py','--exe',a.exe.resolve(),'--batches',a.batches.resolve(),'--softfloat',a.softfloat.resolve(),'--entry',pc]
    with (out/'extra.log').open('w') as log:subprocess.run(list(map(str,command)),cwd=ROOT,stdout=log,stderr=subprocess.STDOUT,check=True)
p.exit(70,'Execution step limit reached; extra entries and logs preserved\n')
