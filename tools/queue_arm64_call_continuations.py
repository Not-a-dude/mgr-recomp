#!/usr/bin/env python3
"""Decode exact return PCs for catalogued indirect CALL sites in the pinned PE."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

import pefile
from lift_arm64_batches import ROOT, PINNED


def sha(path):
    with path.open('rb') as source:return hashlib.file_digest(source,'sha256').hexdigest()


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe',type=Path,default=ROOT/'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe')
    parser.add_argument('--catalog',type=Path,default=ROOT/'analysis/catalog/full/indirect_assembly.tsv')
    parser.add_argument('--batches',type=Path,default=ROOT/'analysis/arm64-batches')
    parser.add_argument('--output',type=Path,default=ROOT/'analysis/arm64/indirect-call-continuations.txt')
    parser.add_argument('--allow-partial',action='store_true',help='queue only validated CALLs, explicitly retaining rejected catalog sites')
    parser.add_argument('--compile-queued',action='store_true',help='reuse existing queue and lift/codegen CRT first, then remaining roots')
    parser.add_argument('--softfloat',type=Path,default=ROOT/'analysis/arm64-softfloat-pic')
    parser.add_argument('--direct-crt',action='store_true',help='independent direct-CALL queue in CRT [FD0000,1004000)')
    args=parser.parse_args()
    os.sched_setaffinity(0,{0,1}&os.sched_getaffinity(0))
    if os.getpriority(os.PRIO_PROCESS,0)<15:os.setpriority(os.PRIO_PROCESS,0,15)
    if args.compile_queued:
        out=args.output.resolve()
        audit=json.loads(out.with_suffix('.audit.json').read_text())
        catalog=Path(audit.get('catalog_path',str(args.catalog)))
        if sha(args.exe)!=PINNED or audit['exe_sha256']!=PINNED or audit['catalog_sha256']!=sha(catalog):
            parser.error('Existing queue input identities do not match')
        for name,digest in audit['queue_sha256'].items():
            if sha(out.parent/name)!=digest:parser.error('Queued roots changed: '+name)
        groups=(
            ('-crt','arm64-continuations-crt','batch-extra-api-continuations-crt'),
            ('-remaining','arm64-continuations-api','batch-extra-api-continuations'))
        if out.name=='direct-crt-call-continuations.txt':
            groups=(('', 'arm64-continuations-direct-crt','batch-extra-direct-crt-continuations'),)
        for suffix,directory,prefix in groups:
            entries=out.with_name(out.stem+suffix+'.txt')
            total=(len(entries.read_text().splitlines())+127)//128
            batches=ROOT/'analysis'/directory
            for index in range(total):
                for command in (
                    ['python',ROOT/'tools/lift_arm64_batches.py','--exe',args.exe,'--entries-file',entries,
                     '--prefix',prefix,'--output',batches,'--batch-size','128','--start',str(index),'--count','1'],
                    ['python',ROOT/'tools/compile_arm64_batches.py','--batches',batches,'--softfloat',args.softfloat,
                     '--start',str(index),'--count','1']):
                    subprocess.run(list(map(str,command)),check=True,cwd=ROOT)
                print(f'{directory}: CONTINUATION_COMPILED {index+1}/{total}',flush=True)
        return
    if args.direct_crt:
        args.catalog=ROOT/'analysis/catalog/full/direct_calls.tsv'
        args.output=ROOT/'analysis/arm64/direct-crt-call-continuations.txt'
    if sha(args.exe)!=PINNED:parser.error('EXE differs from pinned Steam build')
    rows=list(csv.DictReader(args.catalog.open(),delimiter='\t'))
    sites={int(row['source'],16) for row in rows
           if (0xfd0000<=int(row['source'],16)<0x1004000 if args.direct_crt else row['kind']=='call')}
    image=pefile.PE(str(args.exe));base=image.OPTIONAL_HEADER.ImageBase
    executable=[(base+s.VirtualAddress,base+s.VirtualAddress+max(s.Misc_VirtualSize,s.SizeOfRawData))
                for s in image.sections if s.Characteristics&0x20000000]
    def contains(pc):return any(start<=pc<end for start,end in executable)
    known=set()
    for metadata in args.batches.glob('batch-*/game.tsv'):
        if not (metadata.parent/'complete.json').is_file():continue
        with metadata.open() as source:
            known.update(int(row['address'],16) for row in csv.DictReader(source,delimiter='\t') if row['kind']=='trace')
    decoded={};errors=[]
    # One full disassembler stream. Only exact catalogued source addresses are
    # selected; no byte-pattern guesses or independent per-address decodes.
    command=['llvm-objdump','-d']
    if args.direct_crt:command+=['--start-address=0xfd0000','--stop-address=0x1004000']
    process=subprocess.Popen([*command,str(args.exe)],
                             stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    pattern=re.compile(r'^\s*([0-9a-fA-F]+):\s+((?:[0-9a-fA-F]{2}\s+)+)(\S+)')
    assert process.stdout is not None
    for line in process.stdout:
        match=pattern.match(line)
        if not match:continue
        pc=int(match.group(1),16)
        if pc not in sites:continue
        raw=bytes.fromhex(match.group(2));mnemonic=match.group(3).lower()
        continuation=pc+len(raw)
        if not mnemonic.startswith('call') or not 1<=len(raw)<=15:
            errors.append(f'{pc:08x}: not a decoded CALL: {line.strip()}');continue
        if not contains(pc) or not contains(continuation):
            errors.append(f'{pc:08x}: source or return outside executable section');continue
        original=image.get_data(pc-base,len(raw))
        if original!=raw:errors.append(f'{pc:08x}: disassembler bytes differ from PE');continue
        decoded[pc]=(continuation,len(raw),mnemonic)
    stderr=process.stderr.read() if process.stderr else ''
    if process.wait():raise RuntimeError(f'objdump failed: {stderr}')
    missing=sites-decoded.keys()
    if missing:errors.append('Missing exact decoded CALL sites: '+','.join(f'{pc:08x}' for pc in sorted(missing)))
    out=args.output.resolve();out.parent.mkdir(parents=True,exist_ok=True)
    audit=out.with_suffix('.audit.json')
    if errors and not args.allow_partial:
        audit.write_text(json.dumps({'exe_sha256':PINNED,'errors':errors},indent=2)+'\n')
        raise RuntimeError(f'CALL decoding incomplete; inspect {audit}')
    roots={value[0] for value in decoded.values()}
    fresh=roots-known
    priority=sorted(pc for pc in fresh if 0xfde000<=pc<0x1004000)
    remainder=sorted(fresh-set(priority))
    def save(path,pcs):path.write_text(''.join(f'{pc:08x}\n' for pc in pcs))
    save(out,priority+remainder)
    save(out.with_name(out.stem+'-crt.txt'),priority)
    save(out.with_name(out.stem+'-remaining.txt'),remainder)
    with out.with_suffix('.decoded.tsv').open('w') as result:
        result.write('call_pc\treturn_pc\tinstruction_length\talready_lifted\n')
        for pc,(ret,length,_) in sorted(decoded.items()):result.write(f'{pc:08x}\t{ret:08x}\t{length}\t{int(ret in known)}\n')
    summary={'exe_sha256':PINNED,'catalog_sha256':sha(args.catalog),'catalog_path':str(args.catalog.resolve()),
             'objdump_version':subprocess.check_output(['llvm-objdump','--version'],text=True),
             'call_sites':len(sites),'decoded_call_sites':len(decoded),'unique_return_pcs':len(roots),
             'already_lifted':len(roots&known),'fresh_return_pcs':len(fresh),
             'priority_crt':len(priority),'remaining':len(remainder),'errors':errors,
             'coverage':'partial' if errors else 'complete',
             'queue_sha256':{path.name:sha(path) for path in (
                 out,out.with_name(out.stem+'-crt.txt'),out.with_name(out.stem+'-remaining.txt'))}}
    audit.write_text(json.dumps(summary,indent=2)+'\n')
    print(json.dumps(summary,indent=2))


if __name__=='__main__':main()
