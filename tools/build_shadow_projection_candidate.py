#!/usr/bin/env python3
"""Prepare private FP32 vertex-projected receiver variants, without compilation."""
import argparse
import hashlib
import json
from pathlib import Path
from catalog_graphics_assets import dat_entries
from sm3_to_spirv import Emitter, parse_shader, SHADOW_RECEIVER_INPUT
from build_shadow_clip_candidate import source_for

VS_INPUT = 'beceb1b1e61498570c796b55d9097cee60a47b7b9a8426cda0f45e85e25a27df'
ROWS = (11, 10, 34, 28, 31, 29)


def fragment_source(ir):
    source = source_for(ir)
    # Policy1 is the deployed combined/edge variant; policy2 additionally
    # moves the affine ray projections to the vertex shader, all in FP32.
    source = source.replace('mgr_shadow_clip_policy==0u || mgr_shadow_clip_policy==1u',
                            'mgr_shadow_clip_policy==0u')
    source = source.replace('if (mgr_shadow_clip_policy==2u)',
                            'if (mgr_shadow_clip_policy>=1u)')
    source = source.replace('void main() {',
        'layout(constant_id=303) const uint mgr_shadow_projection_abi=1u;\nvoid main() {')
    source = source.replace('layout(location=0) out vec4 out_c0;',
        'layout(location=2) in vec4 mgr_projected_ray_a;\n'
        'layout(location=3) in vec2 mgr_projected_ray_b;\n'
        'layout(location=0) out vec4 out_c0;')
    distance = 'r0.z = (((r0).xxxx*(get_c(193)).yyyy+(get_c(193)).xxxx)).z;'
    assert source.count(distance) == 1
    source = source.replace(distance, distance + '\nfloat mgr_distance=r0.z;\n'
        'bool mgr_projected_valid=mgr_shadow_clip_policy==2u && mgr_shadow_projection_abi==1u && '
        '(floatBitsToUint(r0.x)&0x7fffffffu)<=0x7f7fffffu;')
    begin = source.index('r0.xy = (((r0).zzzz*(v1).xyzw)).xy;')
    end = source.index('r1.x = (vec4(dot(((r0).xyzw).xyzw,((get_c(11)).xyzw).xyzw))).x;', begin)
    source = source[:begin] + 'if (!mgr_projected_valid) {\n' + source[begin:end] + '}\n' + source[end:]
    for index, row in enumerate(ROWS):
        old = f'vec4(dot(((r0).xyzw).xyzw,((get_c({row})).xyzw).xyzw))'
        assert source.count(old) == 1
        lane = 'mgr_projected_ray_a.' + 'xyzw'[index] if index < 4 else 'mgr_projected_ray_b.' + 'xy'[index-4]
        new = f'vec4({lane}*mgr_distance+get_c({208+index}).w)'
        source = source.replace(old, '(mgr_projected_valid ? ' + new + ' : ' + old + ')')
    header,body=source.split('void main() {',1)
    body=body.rsplit('}',1)[0]
    fetch='r0.xyzw = (texture(s6,((v0).xyzw).xy)).xyzw;'
    assert body.count(fetch)==1
    body=body.replace(fetch,'r0.xyzw=mgr_depth;').replace('out_c0=oc0;','return oc0;')
    body=body.replace('if (mgr_shadow_clip_policy==0u) {',
        'if (mgr_shadow_clip_policy==0u || (mgr_projected_valid && mgr_shadow_early_projected)) {',3)
    guard='bool mgr_projected_valid=mgr_shadow_clip_policy==2u && mgr_shadow_projection_abi==1u && (floatBitsToUint(r0.x)&0x7fffffffu)<=0x7f7fffffu;'
    assert body.count(guard)==1
    original=body.replace(guard,'const bool mgr_projected_valid=false;')
    projected=body.replace(guard,'const bool mgr_projected_valid=true;')
    select=body.replace(guard,
        'uint mgr_bits=floatBitsToUint(r0.x);\n'
        'bool mgr_projected_valid=mgr_shadow_clip_policy==2u && mgr_shadow_projection_abi==1u && '
        'mgr_bits>0x358637bdu && mgr_bits<0x3f7fff00u;')
    # Reassociation is ill-conditioned exactly at the near/far clipping planes.
    # Preserve the original full FP32 path for these boundaries, signed zero,
    # NaN/Inf and out-of-range encoded depths. Keep one branch around each
    # complete path so the finite path need not evaluate the old matrix dots.
    return header+'layout(constant_id=304) const bool mgr_shadow_split_paths=true;\n'+\
        'layout(constant_id=305) const bool mgr_shadow_early_projected=true;\n'+\
        'vec4 mgr_selected(vec4 mgr_depth) {\n'+select+'}\n'+\
        'vec4 mgr_original(vec4 mgr_depth) {\n'+original+'}\n'+\
        'vec4 mgr_projected(vec4 mgr_depth) {\n'+projected+'}\n'+'''void main() {
vec4 mgr_depth=texture(s6,link0.xy);
if (!mgr_shadow_split_paths) { out_c0=mgr_selected(mgr_depth); return; }
uint mgr_depth_bits=floatBitsToUint(mgr_depth.x);
if (mgr_shadow_clip_policy==2u && mgr_shadow_projection_abi==1u &&
    mgr_depth_bits>0x358637bdu && mgr_depth_bits<0x3f7fff00u)
    out_c0=mgr_projected(mgr_depth);
else out_c0=mgr_original(mgr_depth);
}
'''


def vertex_source(ir):
    assert ir['sha256'] == VS_INPUT
    source = Emitter(ir).emit()
    source = source.replace('void main() {',
        'layout(constant_id=303) const uint mgr_shadow_projection_abi=1u;\nvoid main() {')
    source = source.replace('layout(location=1) out vec4 link1;',
        'layout(location=1) out vec4 link1;\n'
        'layout(location=2) out vec4 mgr_projected_ray_a;\n'
        'layout(location=3) out vec2 mgr_projected_ray_b;')
    extra = '\nvec3 mgr_view_ray=vec3(o2.x*o2.z,o2.y*o2.w,-1.0);\n'
    for index in range(6):
        lane = 'mgr_projected_ray_a.' + 'xyzw'[index] if index < 4 else 'mgr_projected_ray_b.' + 'xy'[index-4]
        extra += f'{lane}=mgr_shadow_projection_abi==1u ? dot(mgr_view_ray,get_c({208+index}).xyz) : 0.0;\n'
    assert source.count('link1=o2;') == 1
    return source.replace('link1=o2;', 'link1=o2;' + extra)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--shader-dat', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    data = args.shader_dat.read_bytes()
    assert hashlib.sha256(data).hexdigest() == '69ff94fae3a74e40b932a41b8bfb6405187274047bfd9a7d14d8ce82ded99e6a'
    args.output.mkdir(parents=True, exist_ok=True)
    found = {}
    for entry in dat_entries(data):
        if entry['name'] not in ('modelshadernewshadowreceiver.pso', 'modelshadernewshadowreceiver.vso'):
            continue
        payload = data[entry['offset']:entry['offset']+entry['size']]
        digest = hashlib.sha256(payload).hexdigest()
        if digest not in (SHADOW_RECEIVER_INPUT, VS_INPUT):
            continue
        ir = parse_shader(payload)
        source = fragment_source(ir) if ir['stage'] == 'frag' else vertex_source(ir)
        name = 'shadow-projection.' + ir['stage']
        (args.output / name).write_text(source)
        found[ir['stage']] = dict(input_sha256=digest, source_sha256=hashlib.sha256(source.encode()).hexdigest())
    assert set(found) == {'frag', 'vert'}
    (args.output / 'source-receipt.json').write_text(json.dumps(dict(shaders=found,
        composed_rows=list(ROWS), composed_register_base=208,
        precision='FP32 coordinates/depth throughout; CPU row composition accumulates in FP64 then stores FP32',
        policies={'0': 'original', '1': 'combined-kill+edge', '2': 'combined-kill+edge+vertex-projected-rays'}), indent=2) + '\n')
    print(args.output)


if __name__ == '__main__':
    main()
