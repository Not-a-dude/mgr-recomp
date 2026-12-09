#!/usr/bin/env python3
"""Prepare guarded, exact-value specializations of the two executed water PSes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess
from catalog_graphics_assets import dat_entries
from sm3_to_spirv import compile_shader

KEYS={'7ef8dd0ebb056c269f4df5d8dde2f0a00582c6a3c798149b6fdf275721e1b713',
      'bce23082b5e2177fd65ed50c79094c82ad00b6428d371329a0df6d31ad0caa72'}
VS='e87faf79e6ae5438d4c2dee5483e19a80b2b40a7d6c4659a872adb4ef27840e2'


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--shader-dat',type=Path,required=True)
    parser.add_argument('--shader-root',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();os.sched_setaffinity(0,{0,1});os.nice(15)
    resource.setrlimit(resource.RLIMIT_AS,(512*1024**2,512*1024**2))
    data=args.shader_dat.read_bytes()
    assert hashlib.sha256(data).hexdigest()=='69ff94fae3a74e40b932a41b8bfb6405187274047bfd9a7d14d8ce82ded99e6a'
    manifest=json.loads((args.shader_root/'manifest.json').read_text());args.output.mkdir(parents=True,exist_ok=True)
    rows=[];pairs=[]
    for entry in dat_entries(data):
        payload=data[entry['offset']:entry['offset']+entry['size']];key=hashlib.sha256(payload).hexdigest()
        if key not in KEYS or any(row['sha256']==key for row in rows):continue
        original=manifest[key];assert original['chain_half_abi']==6 and not original['writes_depth']
        row=compile_shader(payload,args.output/'shaders',color_fp16=True,alpha_test=True,color_fp16_texture=True,color_fp16_sfu=True)
        spv=Path(row['spirv']);glsl=spv.with_suffix('.frag');source=glsl.read_text()
        source=source.replace('vec4 get_c(int n) {',
            'layout(constant_id=604) const bool mgr_water_unit_44=false;\n'
            'layout(constant_id=605) const bool mgr_water_unit_45=false;\nvec4 get_c(int n) {')
        assert source.count('return constants.c[n];')==1
        source=source.replace('return constants.c[n];',
            'if(n==44 && mgr_water_unit_44) return uintBitsToFloat(uvec4(0x3f800000u,0x3f800000u,0x3f4ccccdu,0x3f4ccccdu));\n'
            'if(n==45 && mgr_water_unit_45) return vec4(60.0,300.0,0.0,constants.c[n].w);\n'
            'return constants.c[n];')
        glsl.write_text(source)
        for command in (['glslangValidator','-V','--target-env','vulkan1.1','-Od','-S','frag',str(glsl),'-o',str(spv)],
                        ['spirv-opt','--target-env=vulkan1.1','-O',str(spv),'-o',str(spv)],
                        ['spirv-val','--target-env','vulkan1.1',str(spv)]):subprocess.run(command,check=True,capture_output=True)
        row.update(name=original['name'],glsl_sha256=hashlib.sha256(source.encode()).hexdigest(),spirv_sha256=hashlib.sha256(spv.read_bytes()).hexdigest(),
                   guarded_spec_ids=[604,605],precision='Same protected ABI6color policy; coordinates/depth/coverage remainFP32')
        rows.append(row)
        common=dict(vs=str(args.shader_root/manifest[VS]['file']),samples=1,color_count=1,color_format=44,depth_test=True,depth_write=True)
        pairs.append(dict(common,label=original['name']+':deployed',ps=str(args.shader_root/original['chain_half_file']),specializations=[dict(id=400,value=1),dict(id=401,value=1)]))
        for mask in (0,1,2,3):
            pairs.append(dict(common,label=original['name']+':params-'+str(mask),ps=str(spv),
                specializations=[dict(id=400,value=1),dict(id=401,value=1),dict(id=604,value=mask&1),dict(id=605,value=(mask>>1)&1)]))
        print(row['name'],flush=True)
    assert len(rows)==2
    (args.output/'report.json').write_text(json.dumps(dict(entries=rows,errors=0),indent=2)+'\n')
    (args.output/'audit.json').write_text(json.dumps(dict(pairs=pairs),indent=2)+'\n')


if __name__=='__main__':main()
