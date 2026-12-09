#!/usr/bin/env python3
"""Extend a pinned full AOT Unix library with verified supplemental batches.

Reuses all original object bodies and runtime objects, replaces only the lookup
object, and never installs or runs the resulting library.
"""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
PINNED = '7174741f46ab4c222304b0f1b9291a2281d53368016347e65d2ea404ff07ad34'


def sha(path):
    with path.open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def run(*command):
    subprocess.run([str(x) for x in command], check=True, cwd=ROOT)


def version_requirements(path):
    output = subprocess.check_output(['readelf', '--version-info', str(path)], text=True)
    needs = output.split('Version needs section', 1)
    return set(re.findall(r'Name: ((?:GLIBC|GLIBCXX|CXXABI|GCC)_[\w.]+)',
                          needs[1] if len(needs) == 2 else ''))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base', type=Path, required=True)
    parser.add_argument('--expected-base-sha256', required=True)
    parser.add_argument('--supplement', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--softfloat', type=Path, required=True)
    parser.add_argument('--libm', type=Path, required=True)
    parser.add_argument('--override-batch', type=Path, action='append', default=[],
                        help='Recodegen of an unchanged baseline bitcode batch')
    parser.add_argument('--runtime-source', type=Path, action='append', default=[],
                        help='Explicit native runtime source overlay')
    args = parser.parse_args()
    os.sched_setaffinity(0, {0, 1} & os.sched_getaffinity(0))
    if os.getpriority(os.PRIO_PROCESS, 0) < 15:
        os.setpriority(os.PRIO_PROCESS, 0, 15)
    base, output = (p.resolve() for p in (args.base, args.output))
    supplement = args.supplement.resolve() if args.supplement else None
    if output in (base, supplement) or output.is_relative_to(base):
        parser.error('Output must be separate from the baseline and supplements')
    exe = ROOT/'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe'
    if sha(exe) != PINNED:
        parser.error('Unsupported user-supplied game input')
    base_library = base/'mgr_wine_aot.so'
    if sha(base_library) != args.expected_base_sha256:
        parser.error('Base library identity differs from the selected artifact')
    coverage = json.loads((base/'coverage.json').read_text())
    catalog_file = ROOT/'analysis/catalog/full/function_ranges.tsv'
    catalog = {int(row['entry'], 16) for row in
               csv.DictReader(catalog_file.open(), delimiter='\t')}
    if (coverage['partial'] or coverage['compiled_functions'] != len(catalog)
            or coverage['catalog_functions'] != len(catalog)):
        parser.error('Base library does not retain complete catalog coverage')
    original_lookup = (base/'lookup.cpp').read_text()
    pairs = re.findall(r'\{0x([0-9a-f]+),&(\w+)\},', original_lookup)
    symbols = {int(pc, 16): name for pc, name in pairs}
    if len(symbols) != len(pairs) or len(symbols) != coverage['lookup_traces']:
        parser.error('Base lookup and coverage receipt disagree')
    base_symbols = set(symbols.values())
    original_objects = [Path(p) for p in shlex.split((base/'objects.rsp').read_text())]
    old_lookup = base/'lookup.o'
    if original_objects.count(old_lookup) != 1:
        parser.error('Base response must select exactly one original lookup object')
    for path in original_objects:
        if not path.is_file() or path.stat().st_mtime_ns > base_library.stat().st_mtime_ns:
            parser.error('Missing or newer-than-library baseline object: '+str(path))
    output.mkdir(parents=True, exist_ok=True)
    objects = [p for p in original_objects if p != old_lookup]
    legalizer_sha = sha(args.softfloat/'arm64-fp80-legalize')
    records, replacements, new_roots = [], [], set()
    for batch in (p.resolve() for p in args.override_batch):
        origin = json.loads((batch/'baseline-source.json').read_text())
        original_batch = Path(origin['path'])
        if (sha(original_batch/'game.bc') != origin['game_bc_sha256'] or
                sha(batch/'game.bc') != origin['game_bc_sha256']):
            parser.error('Override changes the original lifted bitcode')
        stamp = json.loads((batch/'aarch64-codegen.json').read_text())
        if (stamp['status'] != 'ok' or stamp['key'][0][0] != legalizer_sha or
                stamp['key'][1] != sha(batch/'game.bc')):
            parser.error('Override lacks matching verified codegen')
        candidates = [p for p in objects if p.parent.name == original_batch.name or
                      p.name == original_batch.name+'.o']
        if len(candidates) != 1:
            parser.error('Override must replace exactly one baseline object')
        previous = candidates[0]
        # Preserve all weak/strong choices from the baseline link, including
        # independently lifted shared switch entries.
        names = subprocess.check_output(
            ['llvm-nm', '--defined-only', '--format=posix', str(previous)], text=True)
        weak = [r.split()[0] for r in names.splitlines()
                if len(r.split()) >= 2 and r.split()[1] in ('W', 'V')]
        replacement = output/(original_batch.name+'.recodegen.o')
        shutil.copyfile(batch/'game-aarch64.o', replacement)
        if weak:
            run('llvm-objcopy', *['--weaken-symbol='+name for name in weak], replacement)
        objects[objects.index(previous)] = replacement
        replacements.append(dict(kind='recodegen', previous=str(previous),
                                 previous_sha256=sha(previous), replacement=str(replacement),
                                 replacement_sha256=sha(replacement),
                                 unchanged_bitcode_sha256=origin['game_bc_sha256'],
                                 preserved_weak_symbols=weak))
    supplement_batches = sorted(supplement.glob('batch-*')) if supplement else []
    for batch in supplement_batches:
        stamp = json.loads((batch/'aarch64-codegen.json').read_text())
        marker = json.loads((batch/'complete.json').read_text())
        obj = batch/'game-aarch64.o'
        if (marker[0][0] != PINNED or stamp['status'] != 'ok'
                or stamp['key'][0][0] != legalizer_sha
                or stamp['key'][1] != sha(batch/'game.bc') or not obj.is_file()):
            parser.error('Supplement lacks verified matching codegen: '+str(batch))
        traces = {int(row['address'], 16): row['name'] for row in
                  csv.DictReader((batch/'game.tsv').open(), delimiter='\t')
                  if row['kind'] == 'trace'}
        roots = set(marker[1])
        if not roots <= traces.keys():
            parser.error('Supplement roots lack real lifted traces')
        for pc, name in traces.items():
            if pc in symbols and symbols[pc] != name:
                parser.error('Conflicting lookup body at '+hex(pc))
        duplicate_names = base_symbols & set(traces.values())
        linked_obj = obj
        if duplicate_names:
            linked_obj = output/(batch.name+'.o')
            shutil.copyfile(obj, linked_obj)
            run('llvm-objcopy', *['--weaken-symbol='+s for s in sorted(duplicate_names)],
                linked_obj)
        added = traces.keys() - symbols.keys()
        symbols.update(traces)
        base_symbols.update(traces.values())
        new_roots.update(roots)
        objects.append(linked_obj)
        records.append(dict(path=str(batch), object_sha256=sha(obj),
                            roots=sorted(roots), added_traces=len(added),
                            weakened_duplicates=sorted(duplicate_names)))
    if not records and not replacements and not args.runtime_source:
        parser.error('No supplemental traces or explicit object overlays selected')
    declarations = ''.join('extern "C" Memory *'+name+'(State *,uint32_t,Memory *);\n'
                           for name in sorted(set(symbols.values())))
    source = '#include "runtime.h"\n'+declarations
    source += 'struct Entry {uint32_t pc; MgrLiftedFunction function;};\n'
    source += 'static const Entry entries[]={\n'
    source += ''.join('{0x%x,&%s},\n' % (pc, name) for pc, name in sorted(symbols.items()))
    source += '''};
extern "C" MgrLiftedFunction __mgr_lookup(uint32_t pc) {
  size_t lo=0, hi=sizeof(entries)/sizeof(entries[0]);
  while(lo<hi) {size_t mid=lo+(hi-lo)/2; if(entries[mid].pc<pc) lo=mid+1; else hi=mid;}
  return lo<sizeof(entries)/sizeof(entries[0]) && entries[lo].pc==pc ? entries[lo].function : nullptr;
}
'''
    lookup = output/'lookup.cpp'
    lookup.write_text(source)
    flags = ['clang++', '--target=aarch64-linux-gnu', '--sysroot=/usr/aarch64-linux-gnu',
             '-std=c++17', '-O1', '-fPIC', '-DADDRESS_SIZE_BITS=32', '-isystem',
             ROOT/'third_party/remill/include', '-I', ROOT/'runtime/arm64']
    for source_path in args.runtime_source:
        source_path = source_path.resolve()
        if source_path.parent != ROOT/'runtime/arm64' or source_path.suffix != '.cpp':
            parser.error('Runtime overlays must be explicit runtime/arm64 C++ sources')
        previous = base/(source_path.stem+'.o')
        if objects.count(previous) != 1:
            parser.error('Runtime overlay must replace exactly one original object')
        replacement = output/(source_path.stem+'.o')
        run(*flags, '-c', source_path, '-o', replacement)
        objects[objects.index(previous)] = replacement
        replacements.append(dict(kind='runtime', previous=str(previous),
                                 previous_sha256=sha(previous), source=str(source_path),
                                 source_sha256=sha(source_path),
                                 replacement_sha256=sha(replacement)))
    run(*flags, '-c', lookup, '-o', output/'lookup.o')
    objects.append(output/'lookup.o')
    response = output/'objects.rsp'
    response.write_text(''.join('"'+str(p).replace('\\', '\\\\').replace('"', '\\"')+'"\n'
                                for p in objects))
    product = output/'mgr_wine_aot.so'
    run(*flags, '-shared', '-Wl,-z,defs', '-Wl,-Bsymbolic', '-Wl,--exclude-libs,ALL',
        '-fuse-ld=lld', '@'+str(response), args.softfloat/'libmgr-softfloat80.a',
        '-pthread', args.libm.resolve(), '-o', product)
    added_requirements = version_requirements(product) - version_requirements(base_library)
    if added_requirements:
        parser.error('Extension adds target runtime requirements: '+
                     ', '.join(sorted(added_requirements))+
                     '; select the preserved target sysroot libm')
    updated = dict(coverage)
    updated.update(extra_roots=[f'{pc:08x}' for pc in
                               sorted({int(s, 16) for s in coverage['extra_roots']}
                                      | (new_roots-catalog))],
                   lookup_traces=len(symbols),
                   batches=coverage['batches']+[str(batch) for batch in supplement_batches])
    (output/'coverage.json').write_text(json.dumps(updated, indent=2)+'\n')
    receipt = dict(base_library=str(base_library), base_sha256=sha(base_library),
                   base_lookup_sha256=sha(base/'lookup.cpp'),
                   exe_sha256=PINNED, catalog_sha256=sha(catalog_file),
                   supplements=records, replacements=replacements,
                   baseline_objects_retained=len(original_objects)-1-len(replacements),
                   baseline_traces=len(pairs), lookup_traces=len(symbols),
                   compiled_catalog_roots=len(catalog), partial=False,
                   library_sha256=sha(product), lookup_sha256=sha(lookup),
                   softfloat_sha256=sha(args.softfloat/'libmgr-softfloat80.a'),
                   libm_sha256=sha(args.libm), baseline_response_sha256=sha(base/'objects.rsp'),
                   cached_baseline_x87_tags_unmodified=True,
                   version_requirements=sorted(version_requirements(product)),
                   abi_requirements_not_extended=True,
                   tool_sha256=sha(Path(__file__).resolve()))
    (output/'extension-receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print(json.dumps(receipt, indent=2))


if __name__ == '__main__':
    main()
