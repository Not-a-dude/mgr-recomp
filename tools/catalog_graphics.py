#!/usr/bin/env python3
"""Static pinned-PE graphics evidence. Never executes the game or emits its bytes."""
import argparse
import bisect
import csv
import hashlib
import json
import re
import struct
import subprocess
from collections import Counter, defaultdict, deque
from pathlib import Path

import pefile
from catalog_havok_rtti import catalog
from verify_catalog import EXE, EXPECTED_SHA256, ROOT

GLOBALS = {0x01F206D8: 'IDirect3D9', 0x01F206D4: 'IDirect3DDevice9'}
REG = re.compile(r'^(?:e[abcd]x|e[sd]i|ebp|esp)$')
ALIASES = {alias: full for full, aliases in [('eax', ['eax','ax','al','ah']), ('ebx',['ebx','bx','bl','bh']), ('ecx',['ecx','cx','cl','ch']), ('edx',['edx','dx','dl','dh']), ('esi',['esi','si']), ('edi',['edi','di']), ('esp',['esp','sp']), ('ebp',['ebp','bp'])] for alias in aliases}
INSN = re.compile(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2}\s+)+)\s*([a-z][a-z0-9]*)\s*(.*?)\s*$')


def rows(path):
    with path.open() as f:
        return list(csv.DictReader(f, delimiter='\t'))


def write_tsv(path, fields, data):
    with path.open('w', newline='') as f:
        w = csv.DictWriter(f, fields, delimiter='\t', lineterminator='\n')
        w.writeheader()
        w.writerows(data)


def slot_names(header):
    text = header.read_text()
    result = {}
    for name in GLOBALS.values():
        body = re.search(r'DECLARE_INTERFACE_IID_\(' + name + r',.*?\n\{(.*?)\n\};', text, re.S).group(1)
        methods = re.findall(r'STDMETHOD(?:_\(\s*[^,]+,\s*|\(\s*)(\w+)\s*\)', body)
        result[name] = methods
    assert result['IDirect3D9'][16] == 'CreateDevice'
    assert result['IDirect3DDevice9'][17] == 'Present'
    assert result['IDirect3DDevice9'][91] == 'CreateVertexShader'
    return result


def find_typed_calls(insns, entries, names, owner=lambda va: ''):
    by_pc = {v[0]: n for n,v in enumerate(insns)}
    incoming = {}
    queue = deque()
    def merge(pc, tags):
        if pc not in by_pc: return
        if pc not in incoming:
            incoming[pc] = dict(tags)
            queue.append(pc)
        else:
            common = {k:v for k,v in incoming[pc].items() if tags.get(k) == v}
            if common != incoming[pc]:
                incoming[pc] = common
                queue.append(pc)
    if insns: merge(insns[0][0], {})
    for entry in entries: merge(entry, {})
    # Also examine code after terminal instructions in this fixed objdump window.
    # These are disassembly seeds, not newly authenticated function boundaries.
    for n, (_, op, _) in enumerate(insns[:-1]):
        if op in ('int3','ud2'):
            merge(insns[n+1][0], {})
    def transfer(va, op, operands, tags):
        tags = dict(tags)
        parts = [v.strip() for v in operands.split(',')]
        if op == 'call':
            for reg in ('eax','ecx','edx'): tags.pop(reg, None)
            return tags
        if op in ('cmp','test','push','nop'): return tags
        if op in ('xchg','cmpxchg','cmpxchg8b','mul','div','idiv','cdq','cwd','cwde','cbw','cpuid','rdtsc','rdtscp','popa','popad','pusha','pushad','leave') or (op == 'imul' and len(parts) == 1) or op.startswith(('rep','lods','stos','movs','scas','cmps','loop')):
            return {}
        if not parts or parts[0] not in ALIASES: return tags
        dst = ALIASES[parts[0]]
        old = dict(tags)
        tags.pop(dst, None)
        if op != 'mov' or len(parts) != 2 or parts[0] != dst: return tags
        src = parts[1]
        if src in old:
            tags[dst] = old[src]
            return tags
        m = re.fullmatch(r'(?:DWORD PTR )?ds:0x([0-9a-f]+)', src)
        if m and int(m[1],16) in GLOBALS:
            tags[dst] = ('object', GLOBALS[int(m[1],16)], va)
            return tags
        m = re.fullmatch(r'DWORD PTR \[(e\w+)(?:\+0x([0-9a-f]+))?\]', src)
        if not m: return tags
        tag = old.get(m[1]); offset = int(m[2],16) if m[2] else 0
        if tag and tag[0] == 'object' and offset == 0:
            tags[dst] = ('vtable', tag[1], tag[2], va)
        elif tag and tag[0] == 'vtable' and offset % 4 == 0:
            tags[dst] = ('method', tag[1], offset//4, tag[2], tag[3], va)
        return tags
    while queue:
        pc = queue.popleft()
        n = by_pc[pc]
        va, op, operands = insns[n]
        tags = transfer(va, op, operands, incoming[pc])
        if op.startswith('ret') or op in ('int3','int','ud2'): continue
        if op.startswith('j'):
            q = re.match(r'(?:0x)?([0-9a-f]+)', operands)
            if q: merge(int(q[1],16), tags)
            if op == 'jmp': continue
        if n+1 < len(insns): merge(insns[n+1][0], tags)
    calls = []
    for va, op, operands in insns:
        if op != 'call': continue
        current = incoming.get(va, {})
        tag = current.get(operands)
        m = re.fullmatch(r'DWORD PTR \[(e\w+)(?:\+0x([0-9a-f]+))?\]', operands)
        if m:
            vt = current.get(m[1]); offset = int(m[2],16) if m[2] else 0
            if vt and vt[0] == 'vtable' and offset % 4 == 0:
                tag = ('method', vt[1], offset//4, vt[2], vt[3], va)
        if tag and tag[0] == 'method':
            _, interface, slot, origin, vload, mload = tag
            method = names[interface][slot] if slot < len(names[interface]) else 'OUT_OF_RANGE'
            calls.append(dict(source=f'{va:08X}', function_entry=owner(va), interface=interface, slot=slot, method=method, global_load=f'{origin:08X}', vtable_load=f'{vload:08X}', method_load=f'{mload:08X}'))
    return calls


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--exe', type=Path, default=EXE)
    p.add_argument('--output', type=Path, default=ROOT / 'analysis/graphics-code')
    p.add_argument('--header', type=Path, default=Path('/usr/include/wine/windows/d3d9.h'))
    p.add_argument('--start', type=lambda s: int(s, 0), default=0x00F90000)
    p.add_argument('--end', type=lambda s: int(s, 0), default=0x00FAA000)
    args = p.parse_args()
    image = args.exe.read_bytes()
    digest = hashlib.sha256(image).hexdigest()
    if digest != EXPECTED_SHA256:
        p.error('unsupported EXE SHA-256: ' + digest)
    args.output.mkdir(parents=True, exist_ok=True)
    pe = pefile.PE(data=image)
    base = pe.OPTIONAL_HEADER.ImageBase
    imports = {}
    for d in pe.DIRECTORY_ENTRY_IMPORT:
        if d.dll.lower() in (b'd3d9.dll', b'd3dx9_43.dll'):
            for i in d.imports:
                imports[i.address] = (d.dll.decode(), i.name.decode())
    direct = rows(ROOT / 'analysis/catalog/full/direct_calls.tsv')
    indirect = rows(ROOT / 'analysis/catalog/full/indirect_assembly.tsv')
    refs = []
    thunks = {}
    for r in indirect:
        m = re.search(r'\[0x([0-9a-fA-F]+)\]', r['assembly'])
        if m and int(m[1], 16) in imports:
            iat = int(m[1], 16)
            dll, name = imports[iat]
            if r['kind'] == 'jump' and r['function_entry'] == r['source']:
                thunks[int(r['source'], 16)] = (iat, dll, name)
            else:
                refs.append(dict(dll=dll, name=name, iat=f'{iat:08X}', thunk='',
                                 function_entry=r['function_entry'], source=r['source'], route='IAT'))
    for r in direct:
        if int(r['target'], 16) in thunks:
            iat, dll, name = thunks[int(r['target'], 16)]
            refs.append(dict(dll=dll, name=name, iat=f'{iat:08X}', thunk=r['target'],
                             function_entry=r['function_entry'], source=r['source'], route='direct-thunk'))
    refs.sort(key=lambda r: (r['iat'], r['source']))
    write_tsv(args.output / 'import_calls.tsv', ['dll', 'name', 'iat', 'thunk', 'function_entry', 'source', 'route'], refs)
    ranges = sorted((int(r['start'],16), int(r['end_exclusive'],16), r['entry']) for r in rows(ROOT / 'analysis/catalog/full/function_ranges_after_switch.tsv'))
    starts = [r[0] for r in ranges]
    def owner(va):
        n = bisect.bisect_right(starts, va) - 1
        return ranges[n][2] if n >= 0 and va < ranges[n][1] else ''
    global_refs = []
    for block in pe.DIRECTORY_ENTRY_BASERELOC:
        for reloc in block.entries:
            if reloc.type != 3:
                continue
            sec = pe.get_section_by_rva(reloc.rva)
            if sec is None or not sec.Characteristics & 0x20000000:
                continue
            val = struct.unpack('<I', pe.get_data(reloc.rva, 4))[0]
            if val in GLOBALS:
                va = base + reloc.rva
                global_refs.append(dict(operand_va=f'{va:08X}', global_va=f'{val:08X}', interface=GLOBALS[val], function_entry=owner(va)))
    write_tsv(args.output / 'global_operands.tsv', ['operand_va','global_va','interface','function_entry'], global_refs)
    # Only direct global->object->vtable->slot register chains in a bounded CFG.
    # At CFG merges retain only identical tags; no stack or alias propagation.
    raw = subprocess.check_output(['objdump','-d','-Mintel',f'--start-address={args.start}',f'--stop-address={args.end}',str(args.exe)], text=True)
    insns = []
    targets = set()
    for line in raw.splitlines():
        m = INSN.match(line)
        if not m:
            continue
        va, op, operands = int(m[1],16), m[3], m[4].split('#')[0].strip()
        insns.append((va, op, operands))
        if op.startswith('j'):
            q = re.match(r'(?:0x)?([0-9a-f]+)', operands)
            if q: targets.add(int(q[1],16))
    names = slot_names(args.header)
    entries = {int(r['entry'],16) for r in rows(ROOT / 'analysis/catalog/full/functions_after_switch.tsv')}
    calls = find_typed_calls(insns, entries, names, owner)
    write_tsv(args.output / 'typed_calls.tsv', ['source','function_entry','interface','slot','method','global_load','vtable_load','method_load'], calls)
    tables = catalog(image)
    rx = re.compile(r'render|shader|texture|material|graphic|model|mesh|light|camera|vertex|indexbuffer', re.I)
    rt = [dict(table_va=f'{t.address:08X}', name=t.name, slots=len(t.slots)) for t in tables if rx.search(t.name)]
    write_tsv(args.output / 'rtti_candidates.tsv', ['table_va','name','slots'], rt)
    summary = dict(exe_sha256=digest, image_base=f'{base:08X}', static_only=True,
                   import_count=len(imports), import_call_sites=len(refs),
                   imports=[dict(dll=dll,name=name,iat=f'{iat:08X}',calls=sum(r['iat']==f'{iat:08X}' for r in refs)) for iat,(dll,name) in imports.items()],
                   global_operand_count=len(global_refs), bounded_range=[f'{args.start:08X}',f'{args.end:08X}'],
                   typed_call_sites=len(calls), methods=dict(Counter(r['interface']+'::'+r['method'] for r in calls)),
                   rtti_candidates=len(rt), header=str(args.header), header_sha256=hashlib.sha256(args.header.read_bytes()).hexdigest(),
                   limitations=['Existing Ghidra direct/indirect/range catalogs may omit sites.', 'Global operands are relocation candidates, not instruction starts.', 'Typed calls use a bounded conservative register-chain CFG scan; omit memory aliases and stack spills. CFG merges require identical provenance.', 'The two globals are manually verified from Direct3DCreate9 return and CreateDevice output.', 'No runtime frequency or active frame/pass order is established.', 'RTTI names are candidate discovery only.', 'The bounded objdump scan seeds known entries and instructions after INT3/UD2 padding bytes; missing catalog owner stays blank, not a guessed function.'])
    (args.output/'summary.json').write_text(json.dumps(summary,indent=2)+'\n')
    print(json.dumps({k:v for k,v in summary.items() if k not in ('imports','methods')},indent=2))


if __name__ == '__main__':
    main()
