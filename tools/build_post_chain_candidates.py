#!/usr/bin/env python3
"""Compile pinned executed postprocess color chains; no deployment or game run."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess
from catalog_graphics_assets import dat_entries
from sm3_to_spirv import compile_shader,Emitter,parse_shader


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--selection',type=Path,required=True)
    parser.add_argument('--game-data',type=Path,required=True)
    parser.add_argument('--shader-root',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args()
    resource.setrlimit(resource.RLIMIT_AS,(512*1024**2,512*1024**2))
    os.sched_setaffinity(0,{0,1});os.nice(15)
    selection=json.loads(args.selection.read_text())
    manifest=json.loads((args.shader_root/'manifest.json').read_text())
    args.output.mkdir(parents=True,exist_ok=True)
    rows=[];pairs=[]
    for item in selection:
        available=next(int(line.split()[1])*1024 for line in Path('/proc/meminfo').read_text().splitlines() if line.startswith('MemAvailable:'))
        assert available>=512*1024**2
        data=(args.game_data/item['archive']).read_bytes()
        assert hashlib.sha256(data).hexdigest()==item['archive_sha256']
        original=manifest[item['ps']]
        assert original['stage']=='frag' and not original['writes_depth'] and original['color0_output']
        payload=None
        for entry in dat_entries(data):
            value=data[entry['offset']:entry['offset']+entry['size']]
            if hashlib.sha256(value).hexdigest()==item['ps']:
                payload=value;break
        assert payload is not None
        row=compile_shader(payload,args.output/'shaders',color_fp16=True,alpha_test=True,
            color_fp16_texture=True,color_fp16_sfu=True)
        if item['ps']=='3873a79e238889938de201ebf25692d6b7bbf4d9a2ff894305cb086aa8888504':
            spv=Path(row['spirv']);glsl=spv.with_suffix('.frag');source=glsl.read_text()
            helpers=''
            for slot in (1,3):
                source=source.replace('texture(s'+str(slot)+',','mgr_post_sample_'+str(slot)+'(')
                helpers+=f'''layout(constant_id={512+slot}) const bool mgr_alpha_one_{slot}=false;
vec4 mgr_post_sample_{slot}(vec2 uv) {{
vec4 sampled=texture(s{slot},uv);
if (mgr_alpha_one_{slot}) sampled.a=1.0;
return sampled;
}}
'''
            source=source.replace('void main() {',helpers+'void main() {')
            source=source.replace('vec4 get_c(int n) {',
                'layout(constant_id=600) const bool mgr_post_unit_188=false;\n'
                'layout(constant_id=601) const bool mgr_post_unit_187_alpha=false;\nvec4 get_c(int n) {')
            assert source.count('return constants.c[n];')==1
            source=source.replace('return constants.c[n];',
                'if(n==188 && mgr_post_unit_188) return vec4(1.0);\n'
                'vec4 value=constants.c[n];\nif(n==187 && mgr_post_unit_187_alpha) value.w=1.0;\nreturn value;')
            glsl.write_text(source)
            subprocess.run(['glslangValidator','-V','--target-env','vulkan1.1','-Od','-S','frag',str(glsl),'-o',str(spv)],check=True,capture_output=True)
            subprocess.run(['spirv-opt','--target-env=vulkan1.1','-O',str(spv),'-o',str(spv)],check=True,capture_output=True)
            subprocess.run(['spirv-val','--target-env','vulkan1.1',str(spv)],check=True,capture_output=True)
            row.update(glsl_sha256=hashlib.sha256(source.encode()).hexdigest(),spirv_sha256=hashlib.sha256(spv.read_bytes()).hexdigest(),
                opaque_alpha_spec_ids=[513,515])
        row['name']=original['name'];rows.append(row)
        vs=args.shader_root/manifest[item['vs']]['file']
        common=dict(vs=str(vs),samples=1,color_count=1,color_format=44,depth_test=False,depth_write=False)
        pairs.append(dict(common,label=original['name']+':deployed',
            ps=str(args.shader_root/original.get('rgb_half_file',original['file'])),
            specializations=[dict(id=400,value=1)] if original.get('rgb_half_file') else []))
        pairs.append(dict(common,label=original['name']+':new-fp32',ps=row['spirv'],
            specializations=[dict(id=400,value=0),dict(id=401,value=0)]))
        for enabled in (0,1):
            pairs.append(dict(common,label=original['name']+':chain-'+str(enabled),ps=row['spirv'],
                specializations=[dict(id=400,value=1),dict(id=401,value=enabled)]))
        if row.get('opaque_alpha_spec_ids'):
            for mask in (1,2,3):
                pairs.append(dict(common,label=original['name']+':alpha-proof-'+str(mask),ps=row['spirv'],
                    specializations=[dict(id=400,value=1),dict(id=401,value=1),dict(id=513,value=mask&1),dict(id=515,value=(mask>>1)&1)]))
            pairs.append(dict(common,label=original['name']+':actual-discrete-units',ps=row['spirv'],
                specializations=[dict(id=400,value=1),dict(id=401,value=1),dict(id=515,value=1),dict(id=600,value=1),dict(id=601,value=1)]))
        else:
            source=Emitter(parse_shader(payload),alpha_test=True).emit()
            source=source.replace('vec4 get_c(int n) {',
                'layout(constant_id=602) const bool mgr_filter_unit_184=false;\n'
                'layout(constant_id=603) const bool mgr_filter_unit_184_zw=false;\nvec4 get_c(int n) {')
            source=source.replace('return constants.c[n];',
                'vec4 value=constants.c[n];\nif(n==184 && mgr_filter_unit_184_zw) value.zw=vec2(0.0,1.0);\nreturn value;')
            start=source.index('r0.x = (max((r1).xxxx,(r1).yyyy)).x;')
            end=source.index('if (mgr_alpha_test_enable',start)
            old=source[start:end]
            # InputUNORM8 colors/alpha and their original convex mixtures are
            # bounded[0,1]. This removes the half/double staircase in color
            # only; output alpha and both original sample coordinates remainFP32.
            new='''oc0.w=r1.w;
if(mgr_filter_unit_184) {
float peak=max(max(r1.x,r1.y),r1.z);
float luminance=dot(r1.xyz,get_c(0).yzw);
oc0.xyz=r1.xyz*(peak+luminance);
} else {
'''+old+'}\n'
            source=source[:start]+new+source[end:]
            glsl=args.output/'shaders/filter05-units.frag';spv=glsl.with_suffix('.spv');glsl.write_text(source)
            subprocess.run(['glslangValidator','-V','--target-env','vulkan1.1','-Od','-S','frag',str(glsl),'-o',str(spv)],check=True,capture_output=True)
            subprocess.run(['spirv-opt','--target-env=vulkan1.1','-O',str(spv),'-o',str(spv)],check=True,capture_output=True)
            subprocess.run(['spirv-val','--target-env','vulkan1.1',str(spv)],check=True,capture_output=True)
            row.update(filter_unit_spirv=str(spv),filter_unit_spirv_sha256=hashlib.sha256(spv.read_bytes()).hexdigest())
            for mask in (0,2,3):
                pairs.append(dict(common,label=original['name']+':units-'+str(mask),ps=str(spv),
                    specializations=[dict(id=602,value=mask&1),dict(id=603,value=(mask>>1)&1)]))
        print(row['name'],row['fp16_arithmetic_instructions'],flush=True)
    (args.output/'report.json').write_text(json.dumps(dict(entries=rows,errors=0),indent=2)+'\n')
    (args.output/'audit.json').write_text(json.dumps(dict(pairs=pairs),indent=2)+'\n')


if __name__=='__main__':main()
