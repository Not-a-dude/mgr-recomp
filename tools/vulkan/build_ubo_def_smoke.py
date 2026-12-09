#!/usr/bin/env python3
"""Invented DEF-hit/miss fixtures for renderer ABI1 equivalence tests; no game."""
import json
from pathlib import Path
import subprocess
import shutil
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from sm3_to_spirv import Emitter, LAYOUT, compile_shader, parse_shader, float_defs
from build_sm3_smoke import reg, instruction, shader


def main():
    out=Path(__file__).resolve().parents[2]/'analysis/graphics-ubo-def-smoke'
    out.mkdir(parents=True,exist_ok=True)
    body=[]
    for typ,n,semantic in [(1,0,0),(1,1,5),(6,0,0),(6,1,5)]:
        body+=instruction(31,0x80000000|semantic,reg(typ,n,True))
    body+=instruction(81,reg(2,8,True),0x3e800000,0x3f000000,0x3f400000,0x3f800000)
    body+=instruction(46,reg(3,0,True),reg(1,1))
    body+=instruction(1,reg(6,0,True),reg(1,0))
    body+=instruction(1,reg(6,1,True),reg(2,40)|0x2000,reg(3))
    data=shader(0xfffe0300,body);ir=parse_shader(data)
    (out/'smoke.vso').write_bytes(data)
    shaders={}
    for name,overlay in [('ordinary',False),('overlay',True)]:
        source=out/(name+'.vert');spv=out/(name+'.vert.spv')
        source.write_text(Emitter(ir,ubo_def_overlay=overlay).emit())
        subprocess.run(['glslangValidator','-V','--target-env','vulkan1.1','-Od',str(source),'-o',str(spv)],check=True,capture_output=True)
        subprocess.run(['spirv-opt','-O',str(spv),'-o',str(spv)],check=True,capture_output=True)
        subprocess.run(['spirv-val','--target-env','vulkan1.1',str(spv)],check=True,capture_output=True)
        shaders[name]=str(spv)
    ps=shader(0xffff0300,instruction(31,0x80000005,reg(1,0,True))+instruction(1,reg(8,0,True),reg(1)))
    (out/'smoke.pso').write_bytes(ps)
    info=compile_shader(ps,out);shutil.copyfile(info['spirv'],out/'fragment.spv');shaders['fragment']=str(out/'fragment.spv')
    report={'synthetic':True,'layout':LAYOUT,'shaders':shaders,'ubo_override_abi':1,'float_defs':float_defs(ir),
      'vertex_attributes':[{'location':0,'format':'R32G32B32A32_SFLOAT','meaning':'clip position'},
                           {'location':1,'format':'R32G32B32A32_SFLOAT','meaning':'relative signed offset in x (all vertices same)'}],
      'push_constants':{'position_fix':[0,0,1,0],'fragment_fix':[0,0,0,0]},
      'cases':[{'relative_offset':-32,'ubo_c8':[1,0,0,1],'expected':[0.25,0.5,0.75,1]},
               {'relative_offset':0,'ubo_c40':[0,1,0,1],'expected':[0,1,0,1]},
               {'relative_offset':2,'ubo_c42':[0,0,1,1],'expected':[0,0,1,1]}],
      'contract':'Ordinary uses application UBO unchanged; overlay uses independent per-draw copy with DEF bytes at register*16. Compare output pixels; verify API constants unchanged before/after and shader switches. The synthetic VS satisfies the same DEF plus relative-constant semantic selection rule as the production corpus.'}
    (out/'smoke.json').write_text(json.dumps(report,indent=2)+'\n')
    print(out/'smoke.json')
if __name__=='__main__':main()
