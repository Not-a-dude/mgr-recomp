#!/usr/bin/env python3
"""Read-only DAT shaders / CPK directory catalog; writes metadata, never payloads.

No game execution, DLL loading, decompression or network access. CPK metadata
packets are capped at 32 MiB; output is bounded by archive directory sizes.
"""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
from private_outputs import require_private_output
import struct


def u32(b, o=0):
    return struct.unpack_from('<I', b, o)[0]


def zstr(b, o):
    if not 0 <= o < len(b):
        raise ValueError('string offset out of bounds')
    end = b.find(b'\0', o)
    if end < 0:
        raise ValueError('unterminated string')
    return b[o:end].decode('utf-8', errors='replace')


def dat_entries(b):
    if b[:4] != b'DAT\0':
        raise ValueError('not DAT')
    count, offsets, extensions, names, sizes, hashes = struct.unpack_from('<6I', b, 4)
    if count > 100000 or max(offsets + count*4, extensions + count*4, sizes + count*4, names+4) > len(b):
        raise ValueError('invalid DAT directory')
    stride = u32(b, names)
    if not stride or names+4+stride*count > len(b):
        raise ValueError('invalid DAT name slots')
    out = []
    for i in range(count):
        off, size = u32(b, offsets+i*4), u32(b, sizes+i*4)
        if off+size > len(b):
            raise ValueError('invalid DAT member extent')
        out.append({'index': i, 'name': zstr(b[names+4+i*stride:names+4+(i+1)*stride], 0),
                    'extension': b[extensions+i*4:extensions+(i+1)*4].split(b'\0')[0].decode('ascii'),
                    'offset': off, 'size': size})
    return out


# D3D9 token fields: /usr/include/wine/windows/d3d9types.h. Shapes are
# SM3-only; unsupported opcode/shape fails instead of guessing an operand role.
REGISTER_TYPES = {
    0:'temp',1:'input',2:'float_const',3:'addr_or_texture',4:'raster_out',
    5:'attribute_out',6:'output',7:'int_const',8:'color_out',9:'depth_out',
    10:'sampler',11:'float_const2',12:'float_const3',13:'float_const4',
    14:'bool_const',15:'loop',16:'temp_float16',17:'misc',18:'label',19:'predicate',
}
SOURCE_MODIFIERS = {
    0:'none',1:'negate',2:'bias',3:'bias_negate',4:'sign',5:'sign_negate',
    6:'complement',7:'times_two',8:'times_two_negate',9:'divide_z',10:'divide_w',
    11:'absolute',12:'absolute_negate',13:'logical_not',
}
SEMANTICS = {0:'position',1:'blend_weight',2:'blend_indices',3:'normal',4:'point_size',
             5:'texcoord',6:'tangent',7:'binormal',8:'tess_factor',9:'position_t',
             10:'color',11:'fog',12:'depth',13:'sample'}
# opcode -> (destination count, source count). DCL and literal definitions special.
SM3_SHAPES = {}
for _op in (0,28,29,39,42,43,44): SM3_SHAPES[_op]=(0,0)
for _op in (1,6,7,14,15,16,19,35,36,37,46,65,91,92): SM3_SHAPES[_op]=(1,1)
for _op in (2,3,5,8,9,10,11,12,13,17,20,21,22,23,24,32,33,66,95): SM3_SHAPES[_op]=(1,2)
for _op in (4,18,34,88,90): SM3_SHAPES[_op]=(1,3)
for _op in (25,30,38,40,96): SM3_SHAPES[_op]=(0,1)
for _op in (26,27,41,45): SM3_SHAPES[_op]=(0,2)
SM3_SHAPES[65]=(1,0)  # TEXKILL encodes its tested register as destination
SM3_SHAPES[93]=(1,4)
SM3_SHAPES[94]=(1,2)


def decode_sm3_instruction(token, words):
    """Decode roles/fields, never execute; no full shader semantic validation.

    Returned metadata intentionally omits literal values/original token words.
    Predication token follows destination (if present), before source operands.
    """
    opcode=token&0xffff
    if len(words)!=(token>>24&15):
        raise ValueError('instruction word count mismatch')
    cursor=0
    def operand(role, relative_allowed=True):
        nonlocal cursor
        if cursor>=len(words):
            raise ValueError('missing operand/relative address token')
        t=words[cursor];cursor+=1
        if not t&0x80000000:
            raise ValueError('operand marker bit is clear')
        typ=(t>>28&7)|(t>>8&0x18)
        if typ not in REGISTER_TYPES:
            raise ValueError(f'unknown register type {typ}')
        result={'role':role,'register_type':REGISTER_TYPES[typ],'register_index':t&0x7ff}
        if role=='destination':
            result.update(write_mask=''.join(c for i,c in enumerate('xyzw') if t>>(16+i)&1),
                          destination_modifier=t>>20&15,destination_shift=t>>24&15)
        else:
            mod=t>>24&15
            if mod not in SOURCE_MODIFIERS:
                raise ValueError(f'unknown source modifier {mod}')
            result.update(swizzle=''.join('xyzw'[t>>(16+i*2)&3] for i in range(4)),
                          source_modifier=SOURCE_MODIFIERS[mod])
        if t&0x2000:
            if not relative_allowed:
                raise ValueError('nested relative addressing')
            result['relative_address']=operand('relative_address',False)
        return result
    result={'opcode':f'0x{opcode:04x}','instruction_control':token>>16&255,
            'predicated':bool(token&0x10000000),'coissue':bool(token&0x40000000),
            'operands':[]}
    if opcode==31:  # declaration token is not a register source
        if not words: raise ValueError('missing DCL semantic token')
        if result['predicated']: raise ValueError('predicated DCL unsupported')
        semantic=words[cursor];cursor+=1
        dst=operand('destination');result['operands'].append(dst)
        if dst['register_type']=='sampler':
            result['declaration']={'sampler_type':{0:'unknown',1:'1d',2:'2d',3:'cube',4:'volume'}.get(semantic>>27&15,'unsupported')}
        else:
            result['declaration']={'semantic':SEMANTICS.get(semantic&15,f'unknown_{semantic&15}'),
                                   'semantic_index':semantic>>16&15}
    elif opcode in (47,48,81):  # DEFB/DEFI/DEF literals must never be operands
        if result['predicated']: raise ValueError('predicated constant definition unsupported')
        result['operands'].append(operand('destination'))
        count=1 if opcode==47 else 4
        if len(words)-cursor!=count: raise ValueError('constant definition literal count mismatch')
        result['immediates']={'type':{47:'bool',48:'int32',81:'float32'}[opcode],'count':count}
        cursor+=count
    else:
        if opcode not in SM3_SHAPES: raise ValueError(f'unsupported SM3 opcode {opcode}')
        ndst,nsrc=SM3_SHAPES[opcode]
        for _ in range(ndst):result['operands'].append(operand('destination'))
        if result['predicated']:result['predicate']=operand('predicate')
        for _ in range(nsrc):result['operands'].append(operand('source'))
    if cursor!=len(words):
        raise ValueError(f'unconsumed instruction words: {len(words)-cursor}')
    return result


def summarize_sm3_features(decoded):
    """Aggregate token metadata, not a retained disassembly or shader payload."""
    features={key:Counter() for key in ('source_modifiers','source_swizzles','destination_masks',
          'destination_modifiers','destination_shifts','instruction_controls','relative_registers',
          'declarations','literal_definitions')}
    features.update(predicated_instructions=0,coissued_instructions=0,registers={})
    def record(op):
        role=op['role'];typ=op['register_type']
        key=role+':'+typ
        reg=features['registers'].setdefault(key,{'references':0,'maximum_static_index':-1})
        reg['references']+=1;reg['maximum_static_index']=max(reg['maximum_static_index'],op['register_index'])
        if role=='destination':
            features['destination_masks'][op['write_mask']]+=1
            features['destination_modifiers'][str(op['destination_modifier'])]+=1
            features['destination_shifts'][str(op['destination_shift'])]+=1
        else:
            features['source_modifiers'][op['source_modifier']]+=1
            features['source_swizzles'][op['swizzle']]+=1
        if 'relative_address' in op:
            features['relative_registers'][key]+=1
            record(op['relative_address'])
    for ins in decoded:
        features['predicated_instructions']+=ins['predicated']
        features['coissued_instructions']+=ins['coissue']
        if ins['instruction_control']:
            features['instruction_controls'][ins['opcode']+':'+str(ins['instruction_control'])]+=1
        for op in ins['operands']:record(op)
        if 'predicate' in ins:record(ins['predicate'])
        if 'declaration' in ins:
            d=ins['declaration']
            name='sampler:'+d['sampler_type'] if 'sampler_type' in d else d['semantic']+':'+str(d['semantic_index'])
            features['declarations'][name]+=1
        if 'immediates' in ins:features['literal_definitions'][ins['immediates']['type']]+=1
    return features


def shader_metadata(b):
    if len(b) < 8 or len(b) % 4:
        raise ValueError('invalid shader size')
    version = u32(b)
    if version not in (0xfffe0300, 0xffff0300):
        raise ValueError(f'unsupported shader version {version:x}')
    result = {'stage': 'vertex' if version>>16 == 0xfffe else 'fragment', 'model': '3.0',
              'sha256': hashlib.sha256(b).hexdigest()}
    instructions = Counter()
    decoded = []
    constants = []
    o, ended = 4, False
    while o < len(b):
        token = u32(b, o); opcode = token & 0xffff
        if opcode == 0xffff:
            ended = True; o += 4; break
        if opcode == 0xfffe:
            size = (token >> 16 & 0x7fff)*4
            payload = b[o+4:o+4+size]
            if len(payload) != size:
                raise ValueError('truncated shader comment')
            if payload[:4] == b'CTAB':
                c = payload[4:]
                if len(c) < 28:
                    raise ValueError('truncated CTAB')
                hdr_size, creator, cversion, n, infos, flags, target = struct.unpack_from('<7I', c)
                if infos+n*20 > len(c):
                    raise ValueError('CTAB constants exceed comment')
                result['compiler'] = zstr(c, creator)
                result['ctab_target'] = zstr(c, target)
                for j in range(n):
                    name, regset, regidx, regcount, reserved, typ, default = struct.unpack_from('<I4H2I', c, infos+j*20)
                    if typ+16 > len(c):
                        raise ValueError('CTAB type exceeds comment')
                    cls, base, rows, cols, elements, members, memberinfo = struct.unpack_from('<6HI', c, typ)
                    constants.append({'name': zstr(c, name), 'register_set': regset, 'register_index': regidx,
                                      'register_count': regcount, 'class': cls, 'type': base,
                                      'rows': rows, 'columns': cols, 'elements': elements,
                                      'struct_members': members, 'has_default': bool(default)})
            o += 4+size
        else:
            n = (token >> 24) & 15
            if not n and opcode not in (0, 28, 29, 39, 42, 43, 44):
                raise ValueError(f'zero-length SM3 instruction {opcode} at {o:x}')
            if o+4+n*4 > len(b):
                raise ValueError('instruction exceeds member')
            words = struct.unpack_from('<'+str(n)+'I', b, o+4)
            decoded.append(decode_sm3_instruction(token, words))
            instructions[f'0x{opcode:04x}'] += 1
            o += 4+n*4
        if o > len(b):
            raise ValueError('instruction exceeds member')
    if not ended or any(b[o:]):
        raise ValueError('missing END or nonzero trailing bytes')
    result.update(constants=constants, instruction_opcodes=dict(instructions),
                  instruction_count=sum(instructions.values()), features=summarize_sm3_features(decoded))
    return result


def merge_shader_features(rows):
    merged = {}
    for row in rows:
        for key, value in row.get('features', {}).items():
            if isinstance(value, int):
                merged[key] = merged.get(key, 0) + value
            elif key == 'registers':
                out = merged.setdefault(key, {})
                for name, stats in value.items():
                    current = out.setdefault(name, {'references': 0, 'maximum_static_index': -1})
                    current['references'] += stats['references']
                    current['maximum_static_index'] = max(current['maximum_static_index'], stats['maximum_static_index'])
            else:
                merged.setdefault(key, Counter()).update(value)
    return merged


def utf_table(b):
    if b[:4] != b'@UTF':
        raise ValueError('encrypted/unsupported UTF table')
    total, ro, so, do, table_name, cols, width, count = struct.unpack_from('>5I2HI', b, 4)
    limit = total+8
    if limit > len(b) or max(ro+8+width*count, so+8, do+8) > limit or count > 1000000:
        raise ValueError('invalid UTF extent')
    b = b[:limit]
    def string(off):
        return zstr(b[:limit], so+8+off)
    def value(typ, pos):
        formats = {0:'B',1:'b',2:'H',3:'h',4:'I',5:'i',6:'Q',7:'q',8:'f',9:'d',10:'I',11:'2I'}
        fmt = '>'+formats[typ]
        vals = struct.unpack_from(fmt,b,pos); pos += struct.calcsize(fmt)
        v = string(vals[0]) if typ == 10 else list(vals) if typ == 11 else vals[0]
        return v,pos
    schema=[]; pos=32
    for _ in range(cols):
        flag=b[pos]; name=string(struct.unpack_from('>I',b,pos+1)[0]); pos+=5
        storage,typ=flag&0xf0,flag&0xf
        const=None
        if storage == 0x30:
            const,pos=value(typ,pos)
        elif storage not in (0x10,0x50):
            raise ValueError(f'unsupported UTF storage {storage:x}')
        schema.append((name,storage,typ,const))
    rows=[]
    for i in range(count):
        pos=ro+8+i*width; row={}
        for name,storage,typ,const in schema:
            if storage == 0x50:
                v,pos=value(typ,pos)
            else:
                v=const if storage == 0x30 else 0
            row[name]=v
        if pos > ro+8+(i+1)*width:
            raise ValueError('UTF row overflow')
        rows.append(row)
    return rows


def cpk_packet(f, off, magic):
    f.seek(off); h=f.read(16)
    if len(h) != 16 or h[:4] != magic:
        raise ValueError('CPK packet magic mismatch')
    size=struct.unpack_from('<Q',h,8)[0]
    if size > 32*1024*1024:
        raise ValueError('CPK metadata packet exceeds safety cap')
    b=f.read(size)
    if len(b)!=size:
        raise ValueError('truncated CPK metadata')
    return utf_table(b)


def cpk_directory(path):
    with path.open('rb') as f:
        head=cpk_packet(f,0,b'CPK ')[0]
        toc_off=head.get('TocOffset')
        if not toc_off:
            raise ValueError('no TOC; ITOC not implemented')
        toc=cpk_packet(f,toc_off,b'TOC ')
        base=min(head['ContentOffset'],toc_off)
        for entry in toc:
            off=base+entry['FileOffset']; size=entry['FileSize']
            if off+size>path.stat().st_size:
                raise ValueError('CPK member exceeds file')
            entry['absolute_offset']=off
        return head,toc


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--game-data',type=Path,default=Path(__file__).resolve().parents[1]/'METAL GEAR RISING REVENGEANCE/GameData')
    ap.add_argument('--output',type=Path,default=Path('analysis/graphics-assets'))
    ap.add_argument('--shaders-only',action='store_true',help='Skip all CPK metadata and resource samples')
    args=ap.parse_args(); require_private_output(args.output); args.output.mkdir(parents=True,exist_ok=True)
    summary={'shader_archives':{},'cpk_archives':{}}
    shader_rows = []
    for path in sorted(args.game_data.glob('shader*.dat')):
        b=path.read_bytes(); entries=dat_entries(b)
        for row in entries:
            try:
                row.update(shader_metadata(b[row['offset']:row['offset']+row['size']]))
            except (ValueError,struct.error,KeyError) as exc:
                row['error']=str(exc)
        summary['shader_archives'][path.name]={'size':len(b),'sha256':hashlib.sha256(b).hexdigest(),
          'count':len(entries),'stages':dict(Counter(e.get('stage','unknown') for e in entries)),
          'errors':sum('error' in e for e in entries),'unique_payloads':len({e.get('sha256') for e in entries})}
        shader_rows.extend(entries)
        (args.output/(path.name+'.json')).write_text(json.dumps(entries,indent=2)+'\n')
    unique = list({r['sha256']:r for r in shader_rows if 'sha256' in r}.values())
    features = {'entry_count':len(shader_rows), 'decoded_count':sum('features' in r for r in shader_rows),
                'unique_payload_count':len(unique), 'all_entries':merge_shader_features(shader_rows),
                'unique_payloads':merge_shader_features(unique),
                'by_stage':{stage:merge_shader_features([r for r in shader_rows if r.get('stage')==stage])
                            for stage in ('vertex','fragment')}}
    (args.output/'shader-features.json').write_text(json.dumps(features,indent=2)+'\n')
    if args.shaders_only:
        (args.output/'shader-summary.json').write_text(json.dumps(summary['shader_archives'],indent=2)+'\n')
        print(json.dumps(summary['shader_archives'],indent=2))
        return
    samples = []
    for path in sorted(args.game_data.glob('*.cpk')):
        head,rows=cpk_directory(path)
        summary['cpk_archives'][path.name]={'size':path.stat().st_size,'header':head,'count':len(rows),
          'extensions':dict(Counter(Path(r['FileName']).suffix.lower() for r in rows)),
          'compressed':sum(r['FileSize']!=r['ExtractSize'] for r in rows)}
        (args.output/(path.name+'.json')).write_text(json.dumps(rows,indent=2)+'\n')
        # Tiny selected samples only: never decompress or write payloads.
        picks = {'core.dat', 'pl0010.dat', 'wp0070.dat', 'ba0012.dtt', 'pl0000.dat', 'color_table.wtb', 'wp0070.dtt', 'ba0012.dat'}
        with path.open('rb') as f:
            for row in rows:
                if row['FileName'] not in picks or not row['FileSize']:
                    continue
                f.seek(row['absolute_offset']); prefix=f.read(min(64,row['FileSize']))
                sample = {'archive': path.name, 'directory': row['DirName'], 'name': row['FileName'],
                          'offset': row['absolute_offset'], 'size': row['FileSize'],
                          'extracted_size': row['ExtractSize'], 'header_hex': prefix.hex()}
                if row['FileSize']==row['ExtractSize'] and prefix[:4]==b'DAT\0' and row['FileSize']<=32*1024*1024:
                    f.seek(row['absolute_offset']); blob=f.read(row['FileSize'])
                    members=dat_entries(blob)
                    for m in members:
                        m['absolute_offset']=row['absolute_offset']+m['offset']
                        m['header_hex']=blob[m['offset']:m['offset']+min(32,m['size'])].hex()
                    sample['members']=members
                samples.append(sample)
    (args.output/'resource-samples.json').write_text(json.dumps(samples,indent=2)+'\n')
    (args.output/'summary.json').write_text(json.dumps(summary,indent=2)+'\n')
    print(json.dumps(summary,indent=2))

if __name__ == '__main__':
    main()
