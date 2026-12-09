#!/usr/bin/env python3
"""Link verified local AArch64 batch objects with the CPU port runtime.

Requires compiled coverage of the complete catalog by default. --allow-partial
is for development probes and does not establish a complete game port.
"""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

ROOT=Path(__file__).resolve().parents[1]

def run(command): subprocess.run(list(map(str,command)),check=True,cwd=ROOT)
def digest(path):
    with path.open('rb') as f: return hashlib.file_digest(f,'sha256').hexdigest()

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--batches',type=Path,default=ROOT/'analysis/arm64-batches')
    p.add_argument('--output',type=Path,default=ROOT/'analysis/arm64-full')
    p.add_argument('--softfloat',type=Path,required=True)
    p.add_argument('--allow-partial',action='store_true')
    p.add_argument('--unix-library',action='store_true',help='link a Wine Unix library instead of the standalone CPU executable')
    p.add_argument('--libm',type=Path,help='target libm.so.6 for the intended Wine sysroot, avoiding newer cross-sysroot symbol versions')
    a=p.parse_args()
    os.sched_setaffinity(0,sorted(os.sched_getaffinity(0))[:2]); os.nice(15)
    out=a.output.resolve(); out.mkdir(parents=True,exist_ok=True)
    legalizer_hash=digest(a.softfloat/'arm64-fp80-legalize')
    covered=set(); symbols={}; objects=[]; seen=set(); sources=[]
    for batch in sorted(a.batches.resolve().glob('batch-*')):
        marker=batch/'complete.json'; stamp=batch/'aarch64-codegen.json'; obj=batch/'game-aarch64.o'
        if not(marker.exists() and stamp.exists() and obj.exists()): continue
        build=json.loads(stamp.read_text())
        if build['status']!='ok' or build['key'][0][0]!=legalizer_hash or build['key'][1]!=digest(batch/'game.bc'): continue
        roots=json.loads(marker.read_text())[1]
        covered.update(roots)
        traces={int(row['address'],16):row['name'] for row in csv.DictReader((batch/'game.tsv').open(),delimiter='\t') if row['kind']=='trace'}
        duplicates=set(traces.values()) & seen
        if duplicates:
            destination=out/(batch.name+'.o')
            shutil.copyfile(obj,destination)
            # Equivalent independently lifted switch entries can occur in two
            # batches. Preserve the first strong body and weaken later copies.
            run(['llvm-objcopy',*[f'--weaken-symbol={name}' for name in sorted(duplicates)],destination])
            obj=destination
        seen.update(traces.values()); symbols.update(traces); objects.append(obj); sources.append(batch.name)
    catalog={int(row['entry'],16) for row in csv.DictReader((ROOT/'analysis/catalog/full/function_ranges.tsv').open(),delimiter='\t')}
    missing=catalog-covered
    catalog_covered=covered & catalog
    extra=covered-catalog
    print(f'Compiled catalog roots {len(catalog_covered)}/{len(catalog)}; extra observed roots {len(extra)}; dispatch traces {len(symbols)}; batches {len(objects)}',flush=True)
    if missing and not a.allow_partial: p.exit(1,f'{len(missing)} function roots lack verified AArch64 objects; complete codegen first\n')
    if not objects: p.exit(1,'No verified objects to link\n')
    declarations=''.join(f'extern "C" Memory *{name}(State *,uint32_t,Memory *);\n' for name in sorted(set(symbols.values())))
    source='#include "runtime.h"\n'+declarations
    source+='struct Entry {uint32_t pc; MgrLiftedFunction function;};\nstatic const Entry entries[]={\n'
    source+=''.join(f'{{0x{pc:x},&{name}}},\n' for pc,name in sorted(symbols.items()))
    source+='''};
extern "C" MgrLiftedFunction __mgr_lookup(uint32_t pc) {
  size_t lo=0, hi=sizeof(entries)/sizeof(entries[0]);
  while(lo<hi) {size_t mid=lo+(hi-lo)/2; if(entries[mid].pc<pc) lo=mid+1; else hi=mid;}
  return lo<sizeof(entries)/sizeof(entries[0]) && entries[lo].pc==pc ? entries[lo].function : nullptr;
}
'''
    lookup=out/'lookup.cpp'
    if not lookup.exists() or lookup.read_text()!=source: lookup.write_text(source)
    flags=['clang++','--target=aarch64-linux-gnu','--sysroot=/usr/aarch64-linux-gnu','-std=c++17','-O2','-march=armv8.2-a+fp16+dotprod+simd','-fPIC','-DADDRESS_SIZE_BITS=32','-isystem',ROOT/'third_party/remill/include','-I',ROOT/'runtime/arm64']
    runtime_sources=['guest_memory.cpp','pe_image.cpp','win32_bootstrap.cpp','win32_files.cpp','win32_sync.cpp','runtime.cpp']
    runtime_sources += ['wow64_context.cpp','wine_thread_fastpath.cpp','wine_game_unix.cpp'] if a.unix_library else ['main.cpp']
    for src in [*[ROOT/'runtime/arm64'/n for n in runtime_sources],lookup]:
        obj=out/(src.stem+'.o')
        dependencies=[src,*list((ROOT/'runtime/arm64').glob('*.h'))]
        if not obj.exists() or obj.stat().st_size==0 or any(d.stat().st_mtime>obj.stat().st_mtime for d in dependencies):
            pending=obj.with_suffix('.o.pending')
            run([*flags,'-c',src,'-o',pending])
            pending.replace(obj)
        objects.append(obj)
    # A response file avoids the host argument-size limit for large catalogs.
    response=out/'objects.rsp'
    response.write_text(''.join('"'+str(obj).replace('\\','\\\\').replace('"','\\"')+'"\n' for obj in objects))
    product=out/('mgr_wine_aot.so' if a.unix_library else 'mgr-cpu')
    link_flags=['-shared','-Wl,-z,defs','-Wl,-Bsymbolic','-Wl,--exclude-libs,ALL'] if a.unix_library else ['-static']
    math_library = [a.libm.resolve()] if a.libm else ['-lm']
    run([*flags,*link_flags,'-fuse-ld=lld','@'+str(response),a.softfloat/'libmgr-softfloat80.a','-pthread',*math_library,'-o',product])
    (out/'coverage.json').write_text(json.dumps({'catalog_functions':len(catalog),'compiled_functions':len(catalog_covered),'extra_roots':[f'{pc:08x}' for pc in sorted(extra)],'lookup_traces':len(symbols),'batches':sources,'partial':bool(missing)},indent=2)+'\n')
    print(f'Linked {product}')

if __name__=='__main__':main()
