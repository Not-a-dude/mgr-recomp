#!/usr/bin/env python3
"""Search protected RGB island boundaries for the executed filter05 shader."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess
from catalog_graphics_assets import dat_entries
from sm3_to_spirv import Emitter,parse_shader


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--shader-dat',type=Path,required=True)
    parser.add_argument('--shader-root',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();os.sched_setaffinity(0,{0,1});os.nice(15)
    resource.setrlimit(resource.RLIMIT_AS,(512*1024**2,512*1024**2))
    data=args.shader_dat.read_bytes()
    assert hashlib.sha256(data).hexdigest()=='69ff94fae3a74e40b932a41b8bfb6405187274047bfd9a7d14d8ce82ded99e6a'
    key='803f19d941eb744e5a1f904dd92c3d18eec0dbcb1878ae3e7b61b3c6b50f77a6';payload=None
    for entry in dat_entries(data):
        value=data[entry['offset']:entry['offset']+entry['size']]
        if hashlib.sha256(value).hexdigest()==key:payload=value;break
    assert payload is not None;ir=parse_shader(payload)
    reference=Emitter(ir,alpha_test=True,color_fp16=True,color_fp16_texture=True,color_fp16_sfu=True)
    masks=reference.color_half_masks;indices=sorted(masks)
    configurations={'fp32':{},'full-protected-chain':masks}
    for count in (1,2,3,4,6,8,10,12):
        selected=set(indices[-count:]);configurations['last-'+str(count)]={i:v for i,v in masks.items() if i in selected}
    configurations['texture-fp32']={i:v for i,v in masks.items() if ir['instructions'][i]['op'] not in (66,95)}
    args.output.mkdir(parents=True,exist_ok=True)
    manifest=json.loads((args.shader_root/'manifest.json').read_text())
    vs=str(args.shader_root/manifest['6a743ae20d6a50535548f78d5573e7ff1ab2cdebda1b9281feb4f2456d02b39b']['file'])
    pairs=[];rows=[]
    for label,selection in configurations.items():
        emitter=Emitter(ir,alpha_test=True,color_fp16=True,color_fp16_texture=True,color_fp16_sfu=True)
        emitter.color_half_masks=dict(selection)
        source=emitter.emit();glsl=args.output/(label+'.frag');spv=glsl.with_suffix('.spv');glsl.write_text(source)
        for command in (['glslangValidator','-V','--target-env','vulkan1.1','-Od','-S','frag',str(glsl),'-o',str(spv)],
                        ['spirv-opt','--target-env=vulkan1.1','-O',str(spv),'-o',str(spv)],
                        ['spirv-val','--target-env','vulkan1.1',str(spv)]):
            subprocess.run(command,check=True,capture_output=True)
        rows.append(dict(label=label,masks=selection,sha256=hashlib.sha256(spv.read_bytes()).hexdigest()))
        pairs.append(dict(label='filter05:'+label,vs=vs,ps=str(spv),samples=1,color_count=1,color_format=44,depth_test=False,depth_write=False,specializations=[]))
    (args.output/'report.json').write_text(json.dumps(dict(input_sha256=key,rows=rows),indent=2)+'\n')
    (args.output/'audit.json').write_text(json.dumps(dict(pairs=pairs),indent=2)+'\n')
    print('Prepared',len(rows),'protected mask configurations',flush=True)


if __name__=='__main__':main()
