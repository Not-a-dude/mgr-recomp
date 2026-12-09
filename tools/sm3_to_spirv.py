#!/usr/bin/env python3
"""Offline user-supplied SM3 -> GLSL450 -> SPIR-V, without DXVK or execution.

Generated sources/IR/SPIR-V belong in ignored analysis/graphics-shaders only.
Compilation and spirv-val establish structural validity, not visual equivalence.
"""
import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
from private_outputs import require_private_output
import struct
import subprocess

from catalog_graphics_assets import dat_entries, decode_sm3_instruction, u32

ROOT = Path(__file__).resolve().parents[1]
ABI_VERSION = 1
REGISTER_LOWERING = 'static-scalars-v1'
SHADOW_RECEIVER_INPUT = '04eb778e43e91e254c37fc13fa796056f08cb57be96b2fd5ba7621585fc28bcb'
SHADOW_ZERO_REGISTERS = (10, 11, 28, 29, 31, 34)
POINT_SPRITE_INPUTS = frozenset({
    'e2d07404f4d4cd91f7dd2b6af07f281048a6f278724cd00add55f96fd1729c8e',
})


def preserve_float32_special_values(path):
    """Declare the tested FP32 contract before optimizer/driver specialization."""
    dis = subprocess.check_output(['spirv-dis', str(path)], text=True)
    lines = dis.splitlines()
    entry = next(line.split()[2] for line in lines
                 if 'OpEntryPoint Fragment ' in line)
    mode = f'OpExecutionMode {entry} SignedZeroInfNanPreserve 32'
    if any(mode in line for line in lines):
        return
    last_cap = max(i for i, line in enumerate(lines) if 'OpCapability ' in line)
    additions = []
    if not any('OpCapability SignedZeroInfNanPreserve' in line for line in lines):
        additions.append('               OpCapability SignedZeroInfNanPreserve')
    if not any('OpExtension "SPV_KHR_float_controls"' in line for line in lines):
        additions.append('               OpExtension "SPV_KHR_float_controls"')
    lines[last_cap+1:last_cap+1] = additions
    first_mode = next(i for i, line in enumerate(lines) if 'OpExecutionMode ' in line)
    lines.insert(first_mode+1, '               '+mode)
    result = subprocess.run(['spirv-as', '--target-env', 'vulkan1.1', '-', '-o', str(path)],
                            input='\n'.join(lines)+'\n', text=True, capture_output=True)
    if result.returncode:
        raise Unsupported('FP32 float controls assembly: '+result.stderr)
def float_defs(ir):
    # Match Emitter's final-definition map without float conversions.
    defs={i['operands'][0]['register_index']:i['literal_bits']
          for i in ir['instructions'] if i['op']==81}
    return [{'register':n,'bits':bits} for n,bits in sorted(defs.items())]


def ubo_def_eligible(ir):
    """Select the ABI1 transformation by semantics, independently of asset names.

    The runtime overlays every final DEF's raw bytes in a private per-draw VS
    constant snapshot. Thus a relative read can use that same UBO directly,
    including negative offsets which reach DEF registers. Static DEF reads,
    integer/boolean banks, the index expression and its bounds stay unchanged.
    Emitter validation still rejects unsupported operands/instructions.
    """
    definitions = float_defs(ir)
    return (ir['stage'] == 'vert' and bool(definitions) and
            all(0 <= d['register'] < 256 and len(d['bits']) == 4
                for d in definitions) and
            any(op['role'] == 'source' and op['register_type'] == 'float_const'
                and 'relative_address' in op
                for ins in ir['instructions'] for op in ins['operands']))


def uniform_texture_spec(slot):
    base=64+slot*10
    return {'enable':{'id':base,'type':'bool','default':False},
            'value':[{'id':base+1+i,'type':'float32','default':0.0} for i in range(4)],
            'border_axes':{'id':base+5,'type':'uint32','default':0,'u_bit':1,'v_bit':2},
            'border':[{'id':base+6+i,'type':'float32','default':0.0} for i in range(4)]}


def uniform_texture_source(slot):
    base=64+slot*10; p=f'mgr_ut{slot}'
    lines=[f'layout(constant_id={base}) const bool {p}_enable=false;']
    for i,component in enumerate('rgba'):
        lines += [f'layout(constant_id={base+1+i}) const float {p}_{component}=0.0;']
    lines += [f'layout(constant_id={base+5}) const uint {p}_axes=0u;']
    for i,component in enumerate('rgba'):
        lines += [f'layout(constant_id={base+6+i}) const float {p}_border_{component}=0.0;']
    lines += [f'vec4 {p}_sample(vec2 uv) {{',
              f'if ({p}_enable && (floatBitsToUint(uv.x)&0x7fffffffu)<=0x7f7fffffu && (floatBitsToUint(uv.y)&0x7fffffffu)<=0x7f7fffffu) {{',
              f'bool border=(({p}_axes&1u)!=0u && (uv.x<0.0 || uv.x>=1.0)) || (({p}_axes&2u)!=0u && (uv.y<0.0 || uv.y>=1.0));',
              f'if(border) return vec4({",".join(p+"_border_"+c for c in "rgba")});',
              f'return vec4({",".join(p+"_"+c for c in "rgba")});',
              '}',f'return texture(s{slot},uv);','}']
    return lines
LAYOUT = {
    'abi_version': ABI_VERSION,
    'constants': {'set': 0, 'vertex_binding': 0, 'fragment_binding': 1,
                  'float_vec4_count': 256, 'int_ivec4_count': 16, 'bool_uvec4_count': 16,
                  'byte_size': 4608},
    'samplers': {'vertex_set': 1, 'vertex_count': 4, 'fragment_set': 2, 'fragment_count': 16},
    'push_constants': {'bytes': 32, 'position_fix': 0, 'fragment_fix': 16},
    'varyings': {'texcoord0_9': list(range(10)), 'color0': 10, 'color1': 11,
                 'fog0': 12, 'normal0': 13, 'tangent0': 14, 'binormal0': 15},
}

# Optional fragment variant; descriptor/push ABI stays unchanged. Values use
# uint32 storage in VkSpecializationInfo, including the VkBool32 enable value.
ALPHA_TEST_SPECIALIZATION = {
    'enable': {'id': 0, 'type': 'bool', 'default': False},
    'compare': {'id': 1, 'type': 'uint32', 'default': 8, 'minimum': 1, 'maximum': 8},
    'reference': {'id': 2, 'type': 'uint32', 'default': 0, 'minimum': 0, 'maximum': 255},
    'source': 'color_output_0_alpha',
}


def alpha_test_source():
    """D3DCMPFUNC on FP32 output alpha against the normalized 8-bit reference.

    GLSL relational operators retain ordered comparisons; != is true for NaN.
    Invalid specialization values fail closed. Native callers must reject them.
    """
    return [
        'layout(constant_id=0) const bool mgr_alpha_test_enable = false;',
        'layout(constant_id=1) const uint mgr_alpha_compare = 8u;',
        'layout(constant_id=2) const uint mgr_alpha_reference = 0u;',
        # Construct correctly rounded FP32 r/255 with integer arithmetic.
        # A plain float(r)/255 can be strength-reduced into a reciprocal
        # multiplication and double-round (e.g. r=127), changing EQUAL coverage.
        # All inputs are specialization constants, allowing pipeline compilation
        # to fold these operations; CPU tests verify elimination in SPIR-V Tools.
        'uint mgr_alpha_reference_bits() {',
        'uint r = mgr_alpha_reference;',
        'if (r == 0u) return 0u;',
        'if (r >= 255u) return 0x3f800000u;',
        'uint msb = r >= 128u ? 7u : r >= 64u ? 6u : r >= 32u ? 5u : r >= 16u ? 4u : r >= 8u ? 3u : r >= 4u ? 2u : r >= 2u ? 1u : 0u;',
        'uint numerator = r << (31u - msb);',
        'uint significand = numerator / 255u + uint((numerator % 255u) > 127u);',
        'return ((msb + 119u) << 23u) | (significand - 0x800000u);',
        '}',
        'bool mgr_alpha_pass(float alpha) {',
        'if (mgr_alpha_reference > 255u) return false;',
        'float reference = uintBitsToFloat(mgr_alpha_reference_bits());',
        'switch (mgr_alpha_compare) {',
        'case 1u: return false;',
        'case 2u: return alpha < reference;',
        'case 3u: return alpha == reference;',
        'case 4u: return alpha <= reference;',
        'case 5u: return alpha > reference;',
        'case 6u: return alpha != reference;',
        'case 7u: return alpha >= reference;',
        'case 8u: return true;',
        'default: return false;',
        '}',
        '}',
    ]


class Unsupported(ValueError):
    pass


def parse_shader(blob):
    if len(blob) < 8 or len(blob) % 4 or u32(blob) not in (0xfffe0300, 0xffff0300):
        raise Unsupported('expected complete little-endian VS/PS 3.0 token stream')
    stage = 'vert' if u32(blob) == 0xfffe0300 else 'frag'
    offset, instructions, ended = 4, [], False
    while offset < len(blob):
        token = u32(blob, offset); op = token & 0xffff
        if op == 0xffff:
            offset += 4; ended = True; break
        if op == 0xfffe:
            n = token >> 16 & 0x7fff
            if offset + 4 + n*4 > len(blob): raise Unsupported('truncated comment')
            offset += 4 + n*4; continue
        n = token >> 24 & 15
        if offset + 4 + n*4 > len(blob): raise Unsupported('truncated instruction')
        words = struct.unpack_from('<' + str(n) + 'I', blob, offset+4)
        ins = decode_sm3_instruction(token, words)
        ins['op'] = op
        if 'immediates' in ins:
            ins['literal_bits'] = list(words[-ins['immediates']['count']:])
        instructions.append(ins); offset += 4+n*4
    if not ended or any(blob[offset:]): raise Unsupported('missing END or nonzero trailing bytes')
    return {'stage': stage, 'instructions': instructions,
            'sha256': hashlib.sha256(blob).hexdigest()}


def semantic_location(d):
    name, index = d['semantic'], d['semantic_index']
    if name == 'texcoord' and 0 <= index <= 9: return index
    if name == 'color' and index in (0, 1): return 10+index
    if index == 0 and name in ('fog', 'normal', 'tangent', 'binormal'):
        return {'fog': 12, 'normal': 13, 'tangent': 14, 'binormal': 15}[name]
    raise Unsupported(f'no ABI location for semantic {name}{index}')


def key(op):
    return op['register_type'], op['register_index']


def sensitive_registers(ir):
    """Conservative whole-register, whole-shader closure, including all redefs.

    All VS data remains FP32. Fragment texture/derivative/control/depth/kill
    inputs and every producer contributing to those inputs remain FP32.
    """
    deps, roots = {}, set()
    for ins in ir['instructions']:
        if ins['op'] in (31,47,48,81): continue
        dst = [op for op in ins['operands'] if op['role'] == 'destination']
        src = [op for op in ins['operands'] if op['role'] == 'source']
        reads = {key(op) for op in src}
        for op in ins['operands']:
            if 'relative_address' in op: roots.add(key(op['relative_address']))
        for op in dst: deps.setdefault(key(op), set()).update(reads)
        if ir['stage'] == 'vert' or ins['op'] in (38,40,41,45,65,66,91,92,93,95):
            roots.update(reads)
            if ins['op'] == 65: roots.update(key(op) for op in dst)
        if any(op['register_type'] == 'depth_out' for op in dst): roots.update(reads)
    todo = list(roots)
    while todo:
        for parent in deps.get(todo.pop(), ()):
            if parent not in roots: roots.add(parent); todo.append(parent)
    return roots


def half_candidates(ir):
    """Definition-aware liveness for straight-line PS; conservative CFG fallback.

    Reused temporary registers do not taint unrelated later definitions. Source
    component propagation is deliberately conservative (all swizzle components).
    Any control flow uses the older whole-register fixed-point closure instead.
    """
    if ir['stage']!='frag':return set()
    flow=any(ins['op'] in (25,26,27,28,29,30,38,39,40,41,42,43,44,45,96)
             for ins in ir['instructions'])
    sensitive=sensitive_registers(ir) if flow else set()
    live=set(); candidates=set()
    def components(op):
        return {(op['register_type'],op['register_index'],c) for c in op.get('swizzle','xyzw')}
    for index in reversed(range(len(ir['instructions']))):
        ins=ir['instructions'][index]
        if ins['op'] in (31,47,48,81):continue
        dst=next((p for p in ins['operands'] if p['role']=='destination'),None)
        sources=[p for p in ins['operands'] if p['role']=='source']
        written={(dst['register_type'],dst['register_index'],c) for c in dst['write_mask']} if dst and ins['op']!=65 else set()
        important=bool(written&live) or bool(dst and dst['register_type']=='depth_out')
        if (dst and dst['register_type']=='temp' and dst['destination_modifier']&2 and
            ins['op'] in (1,2,4,5,8,9,10,11,18) and not important and
            (not flow or key(dst) not in sensitive)):
            candidates.add(index)
        live-=written
        sink=ins['op'] in (38,40,41,45,66,91,92,93,95)
        if important or sink:
            for op in sources:live.update(components(op))
        if ins['op']==65 and dst:
            live.update((dst['register_type'],dst['register_index'],c) for c in 'xyz')
        for op in ins['operands']:
            if 'relative_address' in op:live.update(components(op['relative_address']))
    return candidates


def color_half_masks(ir, protect_alpha=True, texture_outputs=False, sfu_outputs=False):
    """Component/definition-aware RGB islands; every coordinate/coverage root is FP32.

    Caller must opt in only for color shaders: encoded depth in oC*.rgb is not
    identifiable from SM3 alone. Loops/branches fall back to FP32. SFU operations
    stay FP32; independent color inputs may be rounded. This is an aggressive
    visual-quality policy, not a numerical-equivalence or range guarantee.
    """
    if ir['stage'] != 'frag' or any(i['op'] in
            (25,26,27,28,29,30,38,39,40,41,42,43,44,45,96)
            for i in ir['instructions']): return {}
    protected = {('color_out',n,'w') for i in ir['instructions']
                 for p in i['operands'] if p['register_type']=='color_out'
                 for n in [p['register_index']]} if protect_alpha else set()
    rgb = {('color_out',n,c) for i in ir['instructions']
           for p in i['operands'] if p['register_type']=='color_out'
           for n in [p['register_index']] for c in ('xyz' if protect_alpha else 'xyzw')}
    samplers = {i['operands'][0]['register_index']:i['declaration']['sampler_type']
                for i in ir['instructions'] if i['op']==31 and
                i['operands'][0]['register_type']=='sampler'}
    result = {}
    def read(p, lanes):
        if p['register_type']=='sampler': return set()
        sw = p.get('swizzle','xyzw')
        return {(p['register_type'],p['register_index'],sw['xyzw'.index(c)]) for c in lanes}
    def reads(ins, lanes):
        src=[p for p in ins['operands'] if p['role']=='source']
        op=ins['op']
        if op in (6,7,14,15,32,37): return set().union(*(read(p,'x') for p in src))
        if op in (8,9,36): return set().union(*(read(p,'xyz' if op!=9 else 'xyzw') for p in src))
        if op==90:
            return set().union(*(read(p,'xy' if n<2 else 'x') for n,p in enumerate(src)))
        if op in (66,95):
            dim=samplers.get(src[1]['register_index'])
            lanes='xy' if dim=='2d' else 'xyz'
            if op==95 or ins['instruction_control']:lanes+='w'
            return read(src[0],lanes)
        return set().union(*(read(p,lanes) for p in src))
    for index in reversed(range(len(ir['instructions']))):
        ins=ir['instructions'][index];op=ins['op']
        if op in (0,31,47,48,81):continue
        dst=next((p for p in ins['operands'] if p['role']=='destination'),None)
        written={(dst['register_type'],dst['register_index'],c) for c in dst['write_mask']} if dst and op!=65 else set()
        hi=written & protected; lo=written & rgb
        if dst and dst['register_type']=='depth_out':hi=written
        # Coordinate, derivative and discard dependencies stay FP32 through
        # every upstream operation, including normal/reflection/SFU math.
        sensitive = op in (65,66,91,92,95)
        if sensitive:
            if op==65 and dst:
                protected.update((dst['register_type'],dst['register_index'],c) for c in 'xyz')
            else:hi_reads=reads(ins,'xyzw')
        if dst and dst['register_type'] in ('temp','color_out') and (
                op in (1,2,3,4,5,8,9,10,11,18,35) or texture_outputs and op in (66,95) or
                sfu_outputs and op in (6,7,12,13,14,15,19,32,36,88,90)):
            mask=''.join(c for c in dst['write_mask'] if (dst['register_type'],dst['register_index'],c) in lo-hi)
            if mask:result[index]=mask
        protected-=written;rgb-=written
        if hi:protected.update(reads(ins,{v[2] for v in hi}))
        if lo:rgb.update(reads(ins,{v[2] for v in lo}))
        if sensitive and op!=65:protected.update(hi_reads)
        for p in ins['operands']:
            if 'relative_address' in p:protected.update(read(p['relative_address'],'xyzw'))
    return result


def packed_color_sources(ir, masks):
    """Reserve c208..255 only when the original shader cannot read that range."""
    if ir['stage']!='frag' or any('relative_address' in p or
            (p['register_type']=='float_const' and p['register_index']>=208)
            for ins in ir['instructions'] for p in ins['operands']):
        raise Unsupported('Packed color constants require static PS constants below c208')
    definitions={d['register'] for d in float_defs(ir)}
    sources=sorted({p['register_index'] for serial,ins in enumerate(ir['instructions'])
                    if masks.get(serial) for p in ins['operands']
                    if p['role']=='source' and p['register_type']=='float_const' and
                    p['register_index'] not in definitions})
    if not sources or len(sources)>96:raise Unsupported('Packed color constant range is empty or exceeds c208..255')
    return sources

def color_predicate_folds(ir, masks):
    """Fold CMP(-w,0,1); CMP(w,-0,-1); ADD; CMP(s,-s,-0).

    Keep the first result; replace the other three with w>0 ? -1 : -0.
    Only scalar unmodified color-half definitions qualify. The threshold and
    both final register values are preserved, including NaN/signed-zero cases.
    """
    definitions={d['register']:d['bits'] for d in float_defs(ir)}
    def source(p, lane, modifier='none'):
        if p.get('source_modifier','none')!=modifier or 'relative_address' in p:return None
        return (*key(p),p.get('swizzle','xyzw')['xyzw'.index(lane)])
    def literal(p,lane,bits):
        s=source(p,lane)
        return bool(s and s[0]=='float_const' and s[1] in definitions and
                    definitions[s[1]]['xyzw'.index(s[2])]==bits)
    result={}
    instructions=ir['instructions']
    for start in range(len(instructions)-3):
        group=instructions[start:start+4]
        if [i['op'] for i in group]!=[88,88,2,88]:continue
        if any(i['predicated'] or i['coissue'] or i['instruction_control'] for i in group):continue
        operands=[i['operands'] for i in group]
        dest=[a[0] for a in operands]
        if any(p['register_type']!='temp' or len(p['write_mask'])!=1 or
               p['destination_modifier'] or p['destination_shift'] or
               masks.get(start+n)!=p['write_mask'] for n,p in enumerate(dest)):continue
        lanes=[p['write_mask'] for p in dest]
        ids=[(*key(p),lane) for p,lane in zip(dest,lanes)]
        a,b=ids[:2]
        if a==b or ids[2:]!=[b,b]:continue
        x,y,z,t=operands
        if (source(x[1],lanes[0],'negate')!=b or
            not literal(x[2],lanes[0],0) or not literal(x[3],lanes[0],0x3f800000) or
            source(y[1],lanes[1])!=b or not literal(y[2],lanes[1],0x80000000) or
            not literal(y[3],lanes[1],0xbf800000) or
            {source(z[1],lanes[2]),source(z[2],lanes[2])}!={a,b} or
            source(t[1],lanes[3])!=b or source(t[2],lanes[3],'negate')!=b or
            not literal(t[3],lanes[3],0x80000000)):continue
        result[start+1]='positive-mask'
        result[start+2]=result[start+3]='skip'
    return result


class Emitter:
    def __init__(self, ir, fp16=False, alpha_test=False, uniform_textures=False, ubo_def_overlay=False, point_sprite=False, color_fp16=False, query_counter=False, color_fp16_alpha=False, color_fp16_packed=False, color_fp16_texture=False, color_fp16_sfu=False, fold_color_predicates=False):
        self.ir, self.stage, self.fp16 = ir, ir['stage'], fp16
        self.query_counter=bool(query_counter)
        if color_fp16_alpha and (not color_fp16 or self.stage!='frag'):
            raise Unsupported('RGBA color policy requires an explicitly selected fragment color variant')
        if color_fp16_packed and not color_fp16:
            raise Unsupported('Packed constants require a selected color FP16 variant')
        if color_fp16_texture and (not color_fp16 or color_fp16_packed or color_fp16_alpha):
            raise Unsupported('Texture-half policy requires RGB precision with protected alpha and no packed constants')
        if color_fp16_sfu and (not color_fp16 or color_fp16_packed or color_fp16_alpha):
            raise Unsupported('Color chain policy requires protected alpha and no packed constants')
        self.color_fp16_sfu=color_fp16_sfu
        if query_counter and (self.stage!='frag' or fp16 or color_fp16 or alpha_test or
                point_sprite or uniform_textures or any(i['op']==65 for i in ir['instructions']) or
                any(p['role']=='destination' and p['register_type']=='depth_out'
                    for i in ir['instructions'] for p in i['operands'])):
            raise Unsupported('Counter variant requires original non-discarding FP32 fragment shader without depth output/alpha test')
        self.point_sprite = bool(point_sprite)
        if self.point_sprite and self.stage != 'frag':
            raise Unsupported('Point-sprite variant requires fragment stage')
        self.alpha_test = bool(alpha_test and self.stage == 'frag')
        self.sensitive = sensitive_registers(ir)
        # An optional fixed-function alpha comparison makes coverage depend on
        # output alpha. Until a coverage-aware SSA proof is implemented, this
        # variant retains all ALU at FP32, including otherwise safe color pp.
        self.half_candidates = half_candidates(ir) if fp16 and not self.alpha_test else set()
        self.color_half_masks = color_half_masks(ir,protect_alpha=not color_fp16_alpha,texture_outputs=color_fp16_texture,sfu_outputs=color_fp16_sfu) if color_fp16 else {}
        if fold_color_predicates and not color_fp16_sfu:
            raise Unsupported('Color predicate folding requires the protected RGB chain policy')
        self.color_predicate_folds=color_predicate_folds(ir,self.color_half_masks) if fold_color_predicates else {}
        self.packed_color_sources=packed_color_sources(ir,self.color_half_masks) if color_fp16_packed else []
        self.packed_color_map={register:index for index,register in enumerate(self.packed_color_sources)}
        self.color_fp16 = bool(color_fp16)
        # Current component definitions have independent storage classes. A
        # half result stays half until a genuine FP32 consumer needs it.
        self.half_values = set()
        self.fp16 |= bool(self.color_half_masks)
        self.declarations = {}
        self.samplers = {}
        self.defs = {'float_const': {}, 'int_const': {}, 'bool_const': {}}
        self.local_registers = set()
        self.uniform_slots = set()
        self.ubo_def_overlay=bool(ubo_def_overlay)
        if self.ubo_def_overlay and (fp16 or not ubo_def_eligible(ir)):
            raise Unsupported('DEF UBO variant requires FP32 vertex stage, float DEF and relative float-constant read')
        self.fp16_count = 0
        for ins in ir['instructions']:
            if ins['instruction_control'] and ins['op'] not in (41,45,66):
                raise Unsupported('unexpected instruction controls')
            for operand in ins['operands']:
                self.validate_operand(operand)
            if ins['op'] == 31:
                op = ins['operands'][0]
                if op['register_type'] == 'sampler': self.samplers[op['register_index']] = ins['declaration']['sampler_type']
                else: self.declarations[key(op)] = (ins['declaration'], op)
            elif ins['op'] in (47,48,81):
                op = ins['operands'][0]
                self.defs[op['register_type']][op['register_index']] = ins['literal_bits']
        if fp16:
            self.fp16 = bool(self.half_candidates)
        if self.alpha_test:
            self.local_registers.add(('color_out',0))
        if uniform_textures and self.stage=='frag':
            self.uniform_slots={i['operands'][2]['register_index'] for i in ir['instructions']
                                if i['op']==66 and i['instruction_control']==0 and
                                self.samplers.get(i['operands'][2]['register_index'])=='2d'}

    def validate_operand(self, op):
        counts={'temp':32,'input':16,'output':16,'color_out':4,'depth_out':1,
                'addr_or_texture':1,'float_const':256,'int_const':16,'bool_const':16,
                'sampler':4 if self.stage=='vert' else 16,'misc':2}
        typ,n=key(op)
        if typ not in counts or not 0<=n<counts[typ]:
            raise Unsupported(f'register outside supported ABI: {typ}{n}')
        if typ in ('temp','input','output','color_out','depth_out','addr_or_texture'):
            self.local_registers.add((typ,n))
        if typ=='sampler' and op.get('source_modifier','none')!='none':
            raise Unsupported('modified sampler operand')
        if 'relative_address' in op:
            if op['role']=='destination' or typ!='float_const':
                raise Unsupported('only source relative float constants supported')
            self.validate_operand(op['relative_address'])

    def reg(self, op):
        typ, n = key(op)
        if typ == 'temp': return f'r{n}'
        if typ == 'input': return f'v{n}'
        if typ == 'output': return f'o{n}'
        if typ == 'color_out': return f'oc{n}'
        if typ == 'depth_out': return 'od'
        if typ == 'addr_or_texture': return f'a{n}'
        if typ == 'misc':
            if self.stage != 'frag': raise Unsupported('misc input outside fragment shader')
            if n == 0: return '(gl_FragCoord + fix.fragment_fix)'
            if n == 1: return 'vec4(gl_FrontFacing ? 1.0 : -1.0)'
        if typ == 'float_const':
            idx = str(n)
            if 'relative_address' in op:
                idx += f' + int(({self.src(op["relative_address"])}).x)'
                if self.ubo_def_overlay:return f'constants.c[{idx}]'
            return f'get_c({idx})'
        if typ == 'int_const': return f'vec4(get_i({n}))'
        if typ == 'bool_const': return f'vec4(get_b({n}) ? 1.0 : 0.0)'
        raise Unsupported(f'unsupported register {typ}{n}')

    def read_register(self, op, half=False):
        if half and op['register_type']=='float_const' and op['register_index'] in self.packed_color_map:
            return f'(get_half_c({op["register_index"]})).{op.get("swizzle","xyzw")}'
        sw=op.get('swizzle','xyzw');name=self.reg(op)
        lanes=[(op['register_type'],op['register_index'],c) in self.half_values for c in sw]
        vec='f16vec4' if half else 'vec4'
        if not any(lanes):
            value=f'({name}).{sw}'
            return f'f16vec4({value})' if half else value
        if all(lanes):
            value=f'(mgr_half_{name}).{sw}'
            return value if half else f'vec4({value})'
        # Mixed registers never coerce a protected sibling through half.
        parts=[]
        for c,is_half in zip(sw,lanes):
            value=f'{"mgr_half_" if is_half else ""}{name}.{c}'
            if half and not is_half:value=f'float16_t({value})'
            if not half and is_half:value=f'float({value})'
            parts.append(value)
        return f'{vec}({",".join(parts)})'

    def src(self, op, half=False):
        v = self.read_register(op,half)
        mod = op.get('source_modifier', 'none')
        if mod == 'none': return v
        if mod == 'negate': return f'(-{v})'
        if mod == 'absolute': return f'abs({v})'
        if mod == 'absolute_negate': return f'(-abs({v}))'
        if mod == 'complement': return f'({"f16vec4" if half else "vec4"}(1.0)-{v})'
        raise Unsupported(f'source modifier {mod}')

    def assign(self, dst, expr, half=False):
        mask = dst['write_mask']
        if not mask: raise Unsupported('empty write mask')
        modifier = dst['destination_modifier']
        if modifier & ~3: raise Unsupported('unsupported arithmetic destination modifier')
        if dst['destination_shift']: raise Unsupported('destination shift unsupported')
        if modifier & 1:
            expr = f'clamp({expr}, {"f16vec4" if half else "vec4"}(0.0), {"f16vec4" if half else "vec4"}(1.0))'
        if half and not self.color_fp16: expr = f'vec4({expr})'
        name=('mgr_half_' if half and self.color_fp16 else '')+self.reg(dst)
        return f'{name}.{mask} = ({expr}).{mask};'

    def instruction(self, ins, serial, precision_override=None):
        if self.color_predicate_folds.get(serial)=='skip':return []
        op = ins['op']
        if ins['coissue'] or ins['predicated']: raise Unsupported('coissue/predication not implemented')
        if op in (0,31,47,48,81): return []
        args = ins['operands']
        dst = next((p for p in args if p['role'] == 'destination'), None)
        sources = [p for p in args if p['role'] == 'source']
        if precision_override is None and self.color_half_masks and dst and op!=65:
            mask=self.color_half_masks.get(serial,'')
            if op in (6,7,14,15,32,36) and mask:
                # Extend an existing half chain. Direct input/position or
                # uniform SFU math retains its original FP32 ingress.
                source=sources[0];lanes=source.get('swizzle','xyzw')[:3 if op==36 else 1]
                if not all((source['register_type'],source['register_index'],c) in self.half_values for c in lanes):
                    mask=''
            if op==1 and mask:
                # MOV propagates an existing half definition without adding a
                # gratuitous conversion for an otherwise full-precision copy.
                source=sources[0]
                mask=''.join(c for c in mask if
                    (source['register_type'],source['register_index'],
                     source.get('swizzle','xyzw')['xyzw'.index(c)]) in self.half_values)
            other=''.join(c for c in dst['write_mask'] if c not in mask)
            lines=[]
            # Compute the entire RHS before modifying either sibling: source
            # registers may alias the destination (SM3 read-modify-write).
            for half,part in [(False,other),(True,mask)]:
                if not part:continue
                copy=dict(ins);copy['operands']=[dict(p,write_mask=part) if p is dst else p for p in args]
                code=self.instruction(copy,serial,half)[0]
                rhs=code.split(' = ',1)[1].rstrip(';')
                vec='f16vec4' if half else 'vec4'
                lines.append(f'{vec} mgr_rgb{serial}_{int(half)}={vec}(0.0);')
                lines.append(f'mgr_rgb{serial}_{int(half)}.{part} = {rhs};')
            for half,part in [(False,other),(True,mask)]:
                if part:
                    name=('mgr_half_' if half else '')+self.reg(dst)
                    lines.append(f'{name}.{part} = mgr_rgb{serial}_{int(half)}.{part};')
            self.half_values.difference_update((dst['register_type'],dst['register_index'],c) for c in dst['write_mask'])
            self.half_values.update((dst['register_type'],dst['register_index'],c) for c in mask)
            return lines
        half = bool(self.fp16 and serial in self.half_candidates) if precision_override is None else precision_override
        half_sources=half and self.color_fp16 and op not in (66,95)
        s = [self.src(p,half_sources) if p['register_type'] != 'sampler' else '' for p in sources]
        if half:
            self.fp16_count += 1
            if op not in (66,95):s = [f'f16vec4({x})' for x in s]
        vec = 'f16vec4' if half else 'vec4'
        a = s[0] if s else None; b = s[1] if len(s)>1 else None; c = s[2] if len(s)>2 else None
        if self.color_predicate_folds.get(serial)=='positive-mask':
            assert half
            expr=f'mix(f16vec4(float16_t(-0.0)),f16vec4(-1.0),greaterThan({a},f16vec4(0.0)))'
        elif op == 1: expr = a
        elif op == 2: expr = f'({a}+{b})'
        elif op == 3: expr = f'({a}-{b})'
        elif op == 4: expr = f'({a}*{b}+{c})'
        elif op == 5: expr = f'({a}*{b})'
        elif op == 6: expr = f'f16vec4(float16_t(1.0)/({a}).x)' if half else f'vec4(1.0/({a}).x)'
        elif op == 7: expr = f'{vec}(inversesqrt(abs(({a}).x)))'
        elif op in (8,9):
            dims = 'xyz' if op == 8 else 'xyzw'
            expr = f'{vec}(dot(({a}).{dims},({b}).{dims}))'
        elif op in (10,11): expr = f'{"min" if op==10 else "max"}({a},{b})'
        elif op in (12,13): expr = f'{vec}({"lessThan" if op==12 else "greaterThanEqual"}({a},{b}))'
        elif op == 14: expr = f'{vec}(exp2(({a}).x))'
        elif op == 15: expr = f'{vec}(log2(abs(({a}).x)))'
        elif op == 18: expr = f'({a}*{b}+({vec}(1.0)-{a})*{c})'
        elif op == 19: expr = f'fract({a})'
        elif op == 32: expr = f'{vec}(pow(abs(({a}).x),({b}).x))'
        elif op == 35: expr = f'abs({a})'
        elif op == 36: expr = f'{vec}(normalize(({a}).xyz),0.0)'
        elif op == 37: expr = f'vec4(cos(({a}).x),sin(({a}).x),0.0,0.0)'
        elif op == 38: return [f'for (int rep{serial}=0, count{serial}=max(int(({a}).x),0); rep{serial}<count{serial}; ++rep{serial}) {{']
        elif op == 39: return ['}']
        elif op == 40: return [f'if (({a}).x != 0.0) {{']
        elif op in (41,45):
            cmp = {1:'>',2:'==',3:'>=',4:'<',5:'!=',6:'<='}.get(ins['instruction_control'])
            if not cmp: raise Unsupported('unsupported comparison control')
            condition = f'({a}).x {cmp} ({b}).x'
            return [f'if ({condition}) {{'] if op == 41 else [f'if ({condition}) break;']
        elif op == 42: return ['} else {']
        elif op == 43: return ['}']
        elif op == 44: return ['break;']
        elif op == 46: expr = f'roundEven({a})'
        elif op == 65:
            # SM3 TEXKILL tests xyz; the destination-shaped token has no mask role.
            return [f'if (any(lessThan(({self.reg(dst)}).xyz,vec3(0.0)))) discard;']
        elif op in (66,95):
            sampler = sources[1]['register_index']; dimension = self.samplers.get(sampler)
            if dimension not in ('2d','cube','volume'): raise Unsupported('missing/unsupported sampler declaration')
            coord = 'xy' if dimension == '2d' else 'xyz'
            control = ins['instruction_control']
            if op == 95:
                if control: raise Unsupported('TEXLDL instruction control unsupported')
                expr = f'textureLod(s{sampler},({a}).{coord},({a}).w)'
            elif control == 1:
                expr = f'texture(s{sampler},({a}).{coord}/({a}).w)'
            elif control == 2:
                if self.stage == 'vert': raise Unsupported('texture bias in vertex stage')
                expr = f'texture(s{sampler},({a}).{coord},({a}).w)'
            elif control == 0:
                expr = f'texture(s{sampler},({a}).{coord})' if self.stage == 'frag' else f'textureLod(s{sampler},({a}).{coord},0.0)'
                if sampler in self.uniform_slots:
                    expr=f'mgr_ut{sampler}_sample(({a}).xy)'
            else: raise Unsupported('unknown texture control')
            if half:expr=f'f16vec4({expr})'
        elif op == 88: expr = f'mix({c},{b},greaterThanEqual({a},{vec}(0.0)))'
        elif op == 90: expr = f'{vec}(dot(({a}).xy,({b}).xy)+({c}).x)'
        elif op in (91,92): expr = f'{"dFdx" if op==91 else "dFdy"}({a})'
        else: raise Unsupported(f'opcode {op} is not implemented')
        return [self.assign(dst, expr, half)]

    def emit(self):
        lines = ['#version 450']
        if self.query_counter:
            lines += ['layout(early_fragment_tests) in;',
                      'layout(set=0,binding=2,std430) buffer MgrQueryCounts { uint samples[]; } mgr_query_counts;']
        if self.fp16: lines += ['#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require']
        binding = 0 if self.stage == 'vert' else 1
        lines += [f'layout(set=0,binding={binding},std140) uniform Constants {{ vec4 c[256]; ivec4 i[16]; uvec4 b[16]; }} constants;',
                  'layout(push_constant) uniform Fix { vec4 position_fix; vec4 fragment_fix; '+
                  ('layout(offset=32) uint counter_slot; ' if self.query_counter else '')+'} fix;']
        if self.alpha_test:
            lines += alpha_test_source()
        for n, kind in sorted(self.samplers.items()):
            maximum = 4 if self.stage == 'vert' else 16
            if n >= maximum: raise Unsupported('sampler exceeds stage ABI')
            dim = {'2d':'2D','cube':'Cube','volume':'3D'}.get(kind)
            if not dim: raise Unsupported('unsupported sampler dimensionality')
            lines += [f'layout(set={1 if self.stage=="vert" else 2},binding={n}) uniform sampler{dim} s{n};']
        for n in sorted(self.uniform_slots):
            lines += uniform_texture_source(n)
        shadow_zero = bool(self.uniform_slots) and self.ir['sha256'] == SHADOW_RECEIVER_INPUT
        if shadow_zero:
            lines += ['layout(constant_id=300) const bool mgr_shadow_zero_cascade=false;',
                      'layout(constant_id=301) const bool mgr_shadow_unit_bounds=false;',
                      '// SignedZeroInfNanPreserve32 is applied before SPIR-V optimization.']
        for (typ,n),(decl,dst) in sorted(self.declarations.items()):
            if typ == 'input' and self.stage == 'vert':
                lines += [f'layout(location={n}) in vec4 in_v{n};']
            elif typ in ('output','input'):
                if decl['semantic'] in ('position','point_size'): continue
                if self.point_sprite and typ == 'input' and decl['semantic'] == 'texcoord': continue
                loc = semantic_location(decl)
                qualifier = 'centroid ' if dst['destination_modifier'] & 4 else ''
                lines += [f'layout(location={loc}) {qualifier}{"out" if self.stage=="vert" else "in"} vec4 link{loc};']
            elif typ != 'misc': raise Unsupported('unsupported declaration register')
        colors = sorted({p['register_index'] for ins in self.ir['instructions'] for p in ins['operands'] if p['register_type']=='color_out'})
        if self.stage == 'frag':
            lines += [f'layout(location={n}) out vec4 out_c{n};' for n in colors]
        for typ,prefix,rettype,count in [('float_const','c','vec4',256),('int_const','i','ivec4',16),('bool_const','b','bool',16)]:
            lines += [f'{rettype} get_{prefix}(int n) {{']
            for n,bits in sorted(self.defs[typ].items()):
                if typ == 'float_const': expr = 'uintBitsToFloat(uvec4('+','.join(f'0x{x:08x}u' for x in bits)+'))'
                elif typ == 'int_const': expr = 'ivec4(uvec4('+','.join(f'0x{x:08x}u' for x in bits)+'))'
                else: expr = 'true' if bits[0] else 'false'
                lines += [f'if (n=={n}) return {expr};']
            if shadow_zero and typ == 'float_const':
                # Substitute exact +0 input bits only. Retain every original
                # arithmetic/discard instruction, including nonfinite behavior.
                indices = ' || '.join(f'n=={index}' for index in SHADOW_ZERO_REGISTERS)
                lines += [f'if (mgr_shadow_zero_cascade && ({indices})) return uintBitsToFloat(uvec4(0u));']
                lines += ['if (mgr_shadow_unit_bounds && n==184) return vec4(constants.c[184].x, uintBitsToFloat(0u), uintBitsToFloat(0x3f800000u), constants.c[184].w);']
            tail = f'constants.{prefix}[n]' if typ != 'bool_const' else 'constants.b[n].x != 0u'
            lines += [f'return {tail};','}']
        if self.packed_color_sources:
            lines += ['f16vec4 get_half_c(int n) {']
            for n,index in self.packed_color_map.items():
                slot=208+index//2;lo,hi=('x','y') if index%2==0 else ('z','w')
                a=f'f16vec2(unpackHalf2x16(floatBitsToUint(constants.c[{slot}].{lo})))'
                b=f'f16vec2(unpackHalf2x16(floatBitsToUint(constants.c[{slot}].{hi})))'
                lines += [f'if(n=={n}) return f16vec4({a},{b});']
            lines += ['return f16vec4(get_c(n));','}']
        lines += ['void main() {']
        # Only constant-register source indexing can be relative in this SM3
        # frontend (validated above). Every local register therefore has a
        # static identity, so no local array or dynamic initialization loop is
        # needed. Keep the exact prior zero initialization/FP32 component
        # semantics for partial writes and real control flow.
        for typ,n in sorted(self.local_registers):
            lines += [f'vec4 {self.reg({"register_type":typ,"register_index":n})}=vec4(0.0);']
            if self.color_half_masks and typ in ('temp','color_out'):
                lines += [f'f16vec4 mgr_half_{self.reg({"register_type":typ,"register_index":n})}=f16vec4(0.0);']
        for (typ,n),(decl,dst) in sorted(self.declarations.items()):
            if typ == 'input':
                if self.stage == 'vert': expr = f'in_v{n}'
                elif decl['semantic'] == 'position': expr = '(gl_FragCoord+fix.fragment_fix)'
                elif self.point_sprite and decl['semantic'] == 'texcoord':
                    # Vulkan PointCoord and D3D9 sprite UVs both originate in
                    # the framebuffer's upper left. Negative viewport height
                    # changes vertex placement, not this built-in's origin.
                    expr = 'vec4(gl_PointCoord.xy,0.0,1.0)'
                else: expr = f'link{semantic_location(decl)}'
                lines += [f'v{n}={expr};']
        for serial, ins in enumerate(self.ir['instructions']): lines += self.instruction(ins, serial)
        if self.stage == 'vert':
            position = next((n for (typ,n),(d,_) in self.declarations.items() if typ=='output' and d['semantic']=='position'),None)
            if position is None: raise Unsupported('vertex shader has no declared position output')
            lines += [f'gl_Position=vec4(o{position}.xy+fix.position_fix.xy*o{position}.w, o{position}.z*fix.position_fix.z+o{position}.w*fix.position_fix.w,o{position}.w);']
            for (typ,n),(decl,_) in sorted(self.declarations.items()):
                if typ != 'output': continue
                if decl['semantic'] == 'position': continue
                if decl['semantic'] == 'point_size': lines += [f'gl_PointSize=o{n}.x;']
                else: lines += [f'link{semantic_location(decl)}=o{n};']
        else:
            if self.alpha_test:
                # D3D9 alpha testing uses render-target 0's alpha, before
                # blending/attachment conversion. Other MRTs never select it.
                lines += ['if (mgr_alpha_test_enable && !mgr_alpha_pass(oc0.a)) discard;']
            lines += [f'out_c{n}={self.read_register({"register_type":"color_out","register_index":n}) if self.color_half_masks else "oc"+str(n)};' for n in colors]
            if any(p['register_type']=='depth_out' for ins in self.ir['instructions'] for p in ins['operands']):
                lines += ['gl_FragDepth=od.x;']
            if self.query_counter:
                lines += ['if (fix.counter_slot != 0xffffffffu && !gl_HelperInvocation) {',
                          'uint mgr_bank=(uint(gl_FragCoord.x)&7u)|((uint(gl_FragCoord.y)&3u)<<3u);',
                          'atomicAdd(mgr_query_counts.samples[fix.counter_slot+mgr_bank],1u);',
                          '}']
        lines += ['}']
        return '\n'.join(lines)+'\n'


def compile_shader(blob, directory, fp16=False, prior=None, alpha_test=False, uniform_textures=False, ubo_def_overlay=False, point_sprite=False, color_fp16=False, query_counter=False, color_fp16_alpha=False, color_fp16_packed=False, color_fp16_texture=False, color_fp16_sfu=False, fold_color_predicates=False):
    require_private_output(directory)
    ir = parse_shader(blob)
    emitter = Emitter(ir, fp16, alpha_test, uniform_textures,ubo_def_overlay,point_sprite,color_fp16,query_counter,color_fp16_alpha,color_fp16_packed,color_fp16_texture,color_fp16_sfu,fold_color_predicates)
    source = emitter.emit()
    if color_fp16 and emitter.color_half_masks:
        # Compile both policies into one module. A specialization constant
        # removes the inactive path before native shader compilation, enabling
        # same-process comparisons without reloads or changed game state.
        ordinary=Emitter(ir,False,alpha_test,uniform_textures,False,point_sprite).emit()
        marker='void main() {\n'
        header,body=source.split(marker,1)
        normal=ordinary.split(marker,1)[1]
        half_body=body.rsplit('}',1)[0]
        if fold_color_predicates:
            original=Emitter(ir,fp16,alpha_test,uniform_textures,ubo_def_overlay,point_sprite,color_fp16,query_counter,color_fp16_alpha,color_fp16_packed,color_fp16_texture,color_fp16_sfu).emit()
            header+='layout(constant_id=402) const bool mgr_color_predicates_enable=true;\n'
            half_body='if (mgr_color_predicates_enable) {\n'+half_body+'} else {\n'+original.split(marker,1)[1].rsplit('}',1)[0]+'}\n'
        if color_fp16_sfu:
            legacy=Emitter(ir,False,alpha_test,uniform_textures,False,point_sprite,True).emit()
            legacy_body=legacy.split(marker,1)[1].rsplit('}',1)[0]
            header+='layout(constant_id=401) const bool mgr_chain_half_enable=true;\n'
            half_body='if (mgr_chain_half_enable) {\n'+half_body+'} else {\n'+legacy_body+'}\n'
        guard='mgr_rgb_half_enable'+(' && !mgr_alpha_test_enable' if color_fp16_alpha and alpha_test else '')
        source=(header+'layout(constant_id=400) const bool mgr_rgb_half_enable=true;\n'+
                marker+'if ('+guard+') {\n'+half_body+
                '} else {\n'+normal.rsplit('}',1)[0]+'}\n}\n')
    directory.mkdir(parents=True, exist_ok=True)
    basename = ir['sha256']+('-color16-chain-v6' if color_fp16_sfu else '-color16-tex-v5' if color_fp16_texture else '-color16-packed-rgba-v4' if color_fp16_packed and color_fp16_alpha else '-color16-packed-rgb-v4' if color_fp16_packed else '-color16-rgba-v3' if color_fp16_alpha else '-color16-v2' if color_fp16 else '-f16' if emitter.fp16_count else '-f32')+('-alpha' if emitter.alpha_test else '')+('-uniform-tex' if emitter.uniform_slots else '')+('-ubo-def' if emitter.ubo_def_overlay else '')+('-point-sprite' if emitter.point_sprite else '')+('-query-counter' if query_counter else '')
    glsl = directory / (basename+'.'+ir['stage'])
    if fold_color_predicates:basename+='-predicates-v1';glsl=directory/(basename+'.'+ir['stage'])
    spv = directory / (basename+'.spv')
    cached = (prior and prior.get('sha256')==ir['sha256'] and prior.get('spirv')==str(spv) and
              glsl.exists() and glsl.read_text()==source and spv.exists() and
              prior.get('spirv_sha256')==hashlib.sha256(spv.read_bytes()).hexdigest())
    if not cached:
        glsl.write_text(source)
        result = subprocess.run(['glslangValidator','-V','--target-env','vulkan1.1','-Od','-S',ir['stage'],'-o',str(spv),str(glsl)],capture_output=True,text=True)
        if result.returncode: raise Unsupported('GLSL compilation: '+result.stdout+result.stderr)
    preserve_special = bool(emitter.uniform_slots) and ir['sha256'] == SHADOW_RECEIVER_INPUT
    if preserve_special:
        preserve_float32_special_values(spv)
    result = subprocess.run(['spirv-opt','--target-env=vulkan1.1','-O',str(spv),'-o',str(spv)],capture_output=True,text=True)
    if result.returncode: raise Unsupported('SPIR-V optimization: '+result.stdout+result.stderr)
    result = subprocess.run(['spirv-val','--target-env','vulkan1.1',str(spv)],capture_output=True,text=True)
    if result.returncode: raise Unsupported('SPIR-V validation: '+result.stdout+result.stderr)
    return {'sha256':ir['sha256'],'stage':ir['stage'],'spirv':str(spv),'fp16_arithmetic_instructions':emitter.fp16_count,
            'query_counter_abi':2 if query_counter else 0,
            'query_counter_banks':32 if query_counter else 0,
            'color_fp16_abi':6 if color_fp16_sfu else 5 if color_fp16_texture else 4 if color_fp16_packed else 3 if color_fp16_alpha else 2 if color_fp16 else 0,
            'color_fp16_sfu':bool(color_fp16_sfu),
            'color_fp16_chain_spec_id':401 if color_fp16_sfu else None,
            'color_predicate_spec_id':402 if fold_color_predicates else None,
            'color_predicate_folds':sum(v=='positive-mask' for v in emitter.color_predicate_folds.values()),
            'color_fp16_texture':bool(color_fp16_texture),
            'color_fp16_packed_sources':emitter.packed_color_sources,
            'color_fp16_packed_base':208 if color_fp16_packed else None,
            'color_fp16_alpha':bool(color_fp16_alpha),
            'color_fp16_alpha_test_guard':bool(color_fp16_alpha and alpha_test),
            'color_fp16_spec_id':400 if color_fp16 and emitter.color_half_masks else None,
            'color_fp16_masks':{str(i):m for i,m in emitter.color_half_masks.items()},
            'register_lowering':REGISTER_LOWERING,
            'ubo_override_abi':1 if emitter.ubo_def_overlay else 0,
            'point_sprite_abi':1 if emitter.point_sprite else 0,
            'point_sprite_texcoord_mask':sum(1<<index for index in
                {decl['semantic_index'] for (typ,_),(decl,_) in emitter.declarations.items()
                 if typ=='input' and decl['semantic']=='texcoord'}) if emitter.point_sprite else 0,
            'point_coord_origin':'upper-left' if emitter.point_sprite else None,
            'float_defs':float_defs(ir) if emitter.ubo_def_overlay else [],
            'uniform_texture_sampler_mask':sum(1<<n for n in emitter.uniform_slots),
            'uniform_texture_spec':{str(n):uniform_texture_spec(n) for n in sorted(emitter.uniform_slots)},
            'float32_signed_zero_inf_nan_preserve':preserve_special,
            'has_discard':any(i['op']==65 for i in ir['instructions']) or emitter.alpha_test,
            'original_discard':any(i['op']==65 for i in ir['instructions']),
            'alpha_test_specialization':ALPHA_TEST_SPECIALIZATION if emitter.alpha_test else None,
            'alpha_test_missing_color0':emitter.alpha_test and not any(p['register_type']=='color_out' and p['register_index']==0 for i in ir['instructions'] for p in i['operands']),
            'writes_depth':any(p['register_type']=='depth_out' for i in ir['instructions'] for p in i['operands']),
            'spirv_sha256':hashlib.sha256(spv.read_bytes()).hexdigest(),
            'glsl_sha256':hashlib.sha256(source.encode()).hexdigest(),
            'samplers':[{'binding':n,'set':1 if ir['stage']=='vert' else 2,'dimension':kind}
                        for n,kind in sorted(emitter.samplers.items())],
            'declarations':[{'register_type':typ,'register_index':n,**decl}
                            for (typ,n),(decl,_) in sorted(emitter.declarations.items())]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--shader',type=Path)
    parser.add_argument('--game-data',type=Path,default=ROOT/'METAL GEAR RISING REVENGEANCE/GameData')
    parser.add_argument('--output',type=Path)
    parser.add_argument('--fp16-safe-pp',action='store_true',help='opt-in native half arithmetic only for non-sensitive explicit pp destinations; requires shaderFloat16')
    parser.add_argument('--fp16-color',action='store_true',help='explicit color-only PS experiment: protected coordinate/depth/alpha/derivative/coverage/SFU islands remain FP32; never use for encoded-depth outputs')
    parser.add_argument('--alpha-test-support',action='store_true',help='fragment specialization IDs 0 enable, 1 D3DCMPFUNC, 2 alphaRef; coverage-sensitive variant stays FP32')
    parser.add_argument('--uniform-texture-specialization',action='store_true',help='optional proven-uniform nearest single-mip 2D image specialization; disabled by default')
    parser.add_argument('--ubo-def-overlay',action='store_true',help='FP32 variant for every VS with relative float-constant reads and DEF; requires exact per-draw DEF byte overlay ABI1')
    parser.add_argument('--point-sprite',action='store_true',help='fragment TEXCOORD inputs use D3D9 point-sprite coordinates; archive mode selects only observed pinned sprite shaders')
    parser.add_argument('--query-counter',action='store_true',help='FP32 early-tests striped fragment sample counter; explicitly selected eligible --shader only')
    parser.add_argument('--fp16-color-alpha',action='store_true',help='Explicit selected color RGBA policy; alpha-tested pipelines retain the FP32 branch')
    parser.add_argument('--fp16-color-chain',action='store_true',help='Selected RGB texture/ALU/SFU chains, highp coverage/coordinates; original RGB policy retained under specialization401')
    parser.add_argument('--fold-color-predicates',action='store_true',help='Exact scalar color CMP folding; specialization402 retains the unfused chain')
    parser.add_argument('--limit',type=int,default=0)
    args=parser.parse_args()
    if args.query_counter and not args.shader:
        parser.error('Counter compilation requires an explicitly selected --shader')
    if args.fp16_color_alpha and not args.fp16_color:
        parser.error('RGBA policy requires --fp16-color')
    if args.fp16_color_chain and (not args.fp16_color or args.fp16_color_alpha):
        parser.error('Color chain requires --fp16-color without --fp16-color-alpha')
    if args.fold_color_predicates and not args.fp16_color_chain:
        parser.error('Predicate folding requires --fp16-color-chain')
    if args.fp16_color and (args.fp16_safe_pp or args.ubo_def_overlay):
        parser.error('Color FP16 cannot be combined with pp or vertex DEF overlays')
    if args.fp16_color and not args.shader:
        parser.error('Color FP16 requires an explicitly selected color --shader; encoded depth outputs cannot be inferred from SM3')
    if args.output is None:
        args.output=ROOT/('analysis/graphics-shaders-query-counter' if args.query_counter else
                          'analysis/graphics-shaders-color16' if args.fp16_color else
                          'analysis/graphics-shaders-point-sprite' if args.point_sprite else
                          'analysis/graphics-shaders-ubo-def' if args.ubo_def_overlay else
                          'analysis/graphics-shaders-uniform-texture' if args.uniform_texture_specialization else
                          'analysis/graphics-shaders-alpha' if args.alpha_test_support else 'analysis/graphics-shaders')
    require_private_output(args.output)
    available=os.sched_getaffinity(0);allowed=available.intersection({0,1})
    if allowed:os.sched_setaffinity(0,allowed)
    if os.getpriority(os.PRIO_PROCESS,0)<15:os.setpriority(os.PRIO_PROCESS,0,15)
    args.output.mkdir(parents=True,exist_ok=True)
    previous={}
    if (args.output/'report.json').exists():
        try:previous={row['sha256']:row for row in json.loads((args.output/'report.json').read_text())['entries'] if 'error' not in row}
        except (ValueError,KeyError):pass
    inputs=[]
    if args.shader:inputs=[(str(args.shader),args.shader.read_bytes())]
    else:
        for archive in sorted(args.game_data.glob('shader*.dat')):
            data=archive.read_bytes()
            inputs.extend((archive.name+':'+row['name'],data[row['offset']:row['offset']+row['size']]) for row in dat_entries(data))
    if args.limit:inputs=inputs[:args.limit]
    if args.ubo_def_overlay and not args.shader:
        inputs=[(name,data) for name,data in inputs if ubo_def_eligible(parse_shader(data))]
        if not inputs:parser.error('No vertex shaders with relative float-constant reads and DEF found')
    if args.point_sprite and not args.shader:
        inputs=[(name,data) for name,data in inputs if hashlib.sha256(data).hexdigest() in POINT_SPRITE_INPUTS]
        if not inputs:parser.error('No pinned point-sprite shader inputs found')
    report={'layout':LAYOUT,'entries':[],'unique_payloads':0,'compiler':'SM3 local translator + glslangValidator / spirv-opt -O / spirv-val Vulkan1.1',
            'precision':'color-islands-chain-abi6' if args.fp16_color_chain else 'color-islands-rgba-abi3' if args.fp16_color_alpha else 'color-islands-abi2' if args.fp16_color else 'safe-explicit-pp' if args.fp16_safe_pp else 'fp32',
            'alpha_test_support':args.alpha_test_support,
            'uniform_texture_specialization':args.uniform_texture_specialization,
            'ubo_def_overlay':args.ubo_def_overlay,
            'point_sprite':args.point_sprite,
            'alpha_test_specialization':ALPHA_TEST_SPECIALIZATION if args.alpha_test_support else None,
            'limitations':['No game execution or image equivalence is established.','Shader pairs and bound vertex declarations are not observed.','NaN/denormal/transcendental differences need reference testing.']}
    done={}
    for name,blob in inputs:
        digest=hashlib.sha256(blob).hexdigest()
        if digest not in done:
            try:done[digest]=compile_shader(blob,args.output,args.fp16_safe_pp,previous.get(digest),args.alpha_test_support,args.uniform_texture_specialization,args.ubo_def_overlay,args.point_sprite,args.fp16_color,args.query_counter,args.fp16_color_alpha,False,args.fp16_color_chain,args.fp16_color_chain,args.fold_color_predicates)
            except (ValueError,struct.error) as exc:done[digest]={'sha256':digest,'error':str(exc)}
        report['entries'].append(dict(name=name,**done[digest]))
    report['unique_payloads']=len(done)
    report['errors']=sum('error' in row for row in report['entries'])
    (args.output/'report.json').write_text(json.dumps(report,indent=2)+'\n')
    report_name=('report-color16' if args.fp16_color else 'report-safe-pp' if args.fp16_safe_pp else 'report-fp32')+('-alpha' if args.alpha_test_support else '')+'.json'
    (args.output/report_name).write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps({'entries':len(inputs),'unique_payloads':len(done),'errors':report['errors'],
                      'fp16_instructions_unique':sum(row.get('fp16_arithmetic_instructions',0) for row in done.values())}))
    if report['errors']:raise SystemExit(1)


if __name__=='__main__':main()
