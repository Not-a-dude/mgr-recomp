#!/usr/bin/env python3
"""Bounded closure of statically known external call targets from completed lifts.

This adds only executable PE targets named by `external` metadata. It does not
guess code pointers or establish runtime coverage of indirect calls.
"""
import argparse
import csv
import fcntl
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

from lift_arm64_batches import PINNED, ROOT, digest

POLICY='completed-direct-external-closure-v1'

def atomic_json(path,value):
    pending=path.with_suffix(path.suffix+'.pending')
    pending.write_text(json.dumps(value,sort_keys=True,indent=2)+'\n')
    pending.replace(path)

def pe_layout(path):
    with path.open('rb') as f:
        dos=f.read(64)
        if len(dos)!=64 or dos[:2]!=b'MZ': raise ValueError('Invalid DOS header')
        f.seek(struct.unpack_from('<I',dos,60)[0])
        header=f.read(24)
        if header[:4]!=b'PE\0\0': raise ValueError('Invalid PE header')
        count=struct.unpack_from('<H',header,6)[0]
        optional=f.read(struct.unpack_from('<H',header,20)[0])
        if struct.unpack_from('<H',optional)[0]!=0x10b: raise ValueError('Expected PE32 image')
        base=struct.unpack_from('<I',optional,28)[0]
        size=struct.unpack_from('<I',optional,56)[0]
        sections=[]
        for _ in range(count):
            section=f.read(40)
            virtual_size,rva,raw_size=struct.unpack_from('<III',section,8)
            if struct.unpack_from('<I',section,36)[0]&0x20000000:
                sections.append((base+rva,base+rva+max(virtual_size,raw_size)))
        return base,base+size,sections

def snapshot(batches,layout):
    traces=set(); external=set(); sources=[]; skipped=[]
    for batch in sorted(batches.glob('batch-*')):
        marker=batch/'complete.json'
        try:
            before=marker.stat()
            provenance=marker.read_bytes()
            json.loads(provenance)
            metadata=(batch/'game.tsv').read_bytes()
            if not (batch/'game.bc').is_file():
                skipped.append(batch.name); continue
            after=marker.stat()
            if (before.st_ino,before.st_mtime_ns,before.st_size)!=(after.st_ino,after.st_mtime_ns,after.st_size) or marker.read_bytes()!=provenance:
                skipped.append(batch.name); continue
        except (FileNotFoundError,json.JSONDecodeError):
            skipped.append(batch.name); continue
        reader=csv.DictReader(io.StringIO(metadata.decode()),delimiter='\t')
        if not reader.fieldnames or not {'kind','address'}.issubset(reader.fieldnames):
            raise ValueError(f'Malformed completed metadata: {batch}')
        rows=list(reader)
        for row in rows:
            if row['kind']=='trace': traces.add(int(row['address'],16))
            elif row['kind']=='external': external.add(int(row['address'],16))
        sources.append({'batch':batch.name,'complete_sha256':hashlib.sha256(provenance).hexdigest(),
                        'metadata_sha256':hashlib.sha256(metadata).hexdigest()})
    base,end,sections=layout
    missing=external-traces
    valid=sorted(pc for pc in missing if any(lo<=pc<hi for lo,hi in sections))
    outside=sorted(pc for pc in missing if not base<=pc<end)
    nonexec=sorted(pc for pc in missing if base<=pc<end and not any(lo<=pc<hi for lo,hi in sections))
    return {'policy':POLICY,'exe_sha256':PINNED,'sources':sources,'skipped_incomplete':skipped,
            'trace_count':len(traces),'external_count':len(external),
            'missing_executable':[f'{pc:08x}' for pc in valid],
            'out_of_image':[f'{pc:08x}' for pc in outside],
            'nonexecutable_in_image':[f'{pc:08x}' for pc in nonexec]}

def execute(command):
    subprocess.run(list(map(str,command)),check=True,cwd=ROOT)

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--exe',type=Path,default=ROOT/'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe')
    p.add_argument('--batches',type=Path,default=ROOT/'analysis/arm64-batches')
    p.add_argument('--output',type=Path,default=ROOT/'analysis/arm64-call-closure')
    p.add_argument('--softfloat',type=Path,required=True)
    p.add_argument('--lifter',type=Path,default=ROOT/'tools/bin/arm64-lift-driver')
    p.add_argument('--batch-size',type=int,default=128)
    p.add_argument('--rounds',type=int,default=4,help='maximum new/resumed rounds this invocation')
    p.add_argument('--report-only',action='store_true')
    a=p.parse_args()
    if a.batch_size<1 or a.rounds<1: p.error('Positive batch size and round limit required')
    cpus={0,1}&os.sched_getaffinity(0)
    if not cpus: p.error('CPU cores 0 and 1 unavailable')
    os.sched_setaffinity(0,cpus)
    if os.getpriority(os.PRIO_PROCESS,0)<15: os.setpriority(os.PRIO_PROCESS,0,15)
    if shutil.which('ionice'): execute(['ionice','-c','3','-p',os.getpid()])
    if digest(a.exe)!=PINNED: p.error('Unexpected user game EXE hash')
    layout=pe_layout(a.exe)
    a.batches=a.batches.resolve(); a.output=a.output.resolve()
    a.output.mkdir(parents=True,exist_ok=True)
    lock=(a.output/'closure.lock').open('a')
    try: fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
    except BlockingIOError: p.error('Another closure process owns this output directory')
    identity={'policy':POLICY,'exe_sha256':PINNED,'batch_size':a.batch_size,
              'batches':str(a.batches),'lifter_sha256':digest(a.lifter)}
    for step in range(a.rounds+1):
        current=snapshot(a.batches,layout)
        atomic_json(a.output/'latest.json',current)
        print(f"Snapshot: {len(current['sources'])} completed batches, {current['trace_count']} traces, "
              f"{len(current['missing_executable'])} missing executable calls, "
              f"{len(current['out_of_image'])} out-of-image, {len(current['nonexecutable_in_image'])} nonexecutable",flush=True)
        if a.report_only: return
        manifests=sorted(a.output.glob('round-*.json'))
        pending=None
        for path in manifests:
            saved=json.loads(path.read_text())
            if saved['identity']!=identity: p.error('Closure provenance changed; use a new output directory')
            if saved['status']!='complete': pending=(path,saved); break
        if not pending and not current['missing_executable']:
            print('Static external-call executable closure reached for this snapshot',flush=True)
            return
        if step==a.rounds:
            print('Explicit closure round limit reached; see latest.json',flush=True)
            return
        if pending:
            manifest,saved=pending
        else:
            number=max([int(path.stem.split('-')[1]) for path in manifests],default=0)+1
            prefix=f'batch-extra-static-round{number}'
            manifest=a.output/f'round-{number:05}.json'
            saved={'identity':identity,'prefix':prefix,'entries':current['missing_executable'],
                   'snapshot':current,'status':'pending'}
            atomic_json(manifest,saved)
        entries=manifest.with_suffix('.entries.txt')
        content=''.join(pc+'\n' for pc in saved['entries'])
        if entries.exists() and entries.read_text()!=content: p.error('Round entries changed unexpectedly')
        entries.write_text(content)
        execute([sys.executable,ROOT/'tools/lift_arm64_batches.py','--exe',a.exe.resolve(),
                 '--output',a.batches,'--entries-file',entries,'--prefix',saved['prefix'],
                 '--batch-size',a.batch_size,'--count',0,'--lifter',a.lifter.resolve()])
        # Isolate selection from concurrently growing runtime batches. Symlinks
        # keep the original compiler/cache implementation and canonical outputs.
        with tempfile.TemporaryDirectory(prefix='compile-',dir=a.output) as temporary:
            selected=Path(temporary)
            expected=(len(saved['entries'])+a.batch_size-1)//a.batch_size
            for index in range(expected):
                batch=a.batches/f"{saved['prefix']}-{index:05}"
                if not (batch/'complete.json').is_file(): raise RuntimeError(f'Incomplete closure lift {batch}')
                (selected/batch.name).symlink_to(batch,target_is_directory=True)
            execute([sys.executable,ROOT/'tools/compile_arm64_batches.py','--batches',selected,
                     '--softfloat',a.softfloat.resolve(),'--count',0])
        saved['status']='complete'
        atomic_json(manifest,saved)

if __name__=='__main__': main()
