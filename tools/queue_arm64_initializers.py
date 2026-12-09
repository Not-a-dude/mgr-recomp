#!/usr/bin/env python3
"""Recover exact CRT initializer tables from the pinned user-provided PE."""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import struct

import pefile
from lift_arm64_batches import ROOT, PINNED

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--exe',type=Path,default=ROOT/'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe')
p.add_argument('--output',type=Path,default=ROOT/'analysis/arm64/constructor-entries.txt')
a=p.parse_args()
data=a.exe.read_bytes()
if hashlib.sha256(data).hexdigest()!=PINNED:p.error('Unexpected game EXE hash')
pe=pefile.PE(data=data,fast_load=True)
base=pe.OPTIONAL_HEADER.ImageBase
# _cinit's actual loop loads begin in EAX and end in ESI before CALL EAX.
code=pe.get_data(0xfe87bf-base,10)
if code[0]!=0xb8 or code[5]!=0xbe:p.error('CRT initializer-bound instructions differ')
begin=struct.unpack_from('<I',code,1)[0];end=struct.unpack_from('<I',code,6)[0]
if begin>=end or (end-begin)%4 or (end-begin)//4>1000000:p.error('Invalid CRT initializer bounds')
known={int(r['entry'],16) for r in csv.DictReader((ROOT/'analysis/catalog/full/function_ranges.tsv').open(),delimiter='\t')}
words=struct.unpack('<'+'I'*((end-begin)//4),pe.get_data(begin-base,end-begin))
entries=sorted(set(words)-{0})
for pc in entries:
    if not any(s.Characteristics&0x20000000 and base+s.VirtualAddress<=pc<base+s.VirtualAddress+s.Misc_VirtualSize for s in pe.sections):
        p.error(f'Initializer target {pc:08x} is outside executable PE sections')
a.output.parent.mkdir(parents=True,exist_ok=True)
a.output.write_text(''.join(f'{pc:08x}\n' for pc in entries))
report={'sha256':PINNED,'loop_address':'00fe87bf','begin':f'{begin:08x}','end_exclusive':f'{end:08x}','slots':len(words),'nonzero_entries':sum(bool(x) for x in words),'unique_entries':len(entries),'missing_catalog_entries':len(set(entries)-known)}
a.output.with_suffix('.json').write_text(json.dumps(report,indent=2)+'\n')
print(json.dumps(report))
