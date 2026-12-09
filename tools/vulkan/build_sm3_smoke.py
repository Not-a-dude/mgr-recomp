#!/usr/bin/env python3
"""Compile invented SM3 fixtures for native Vulkan ABI tests; no game input."""
import argparse
import json
from pathlib import Path
import shutil
import struct
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from sm3_to_spirv import LAYOUT, compile_shader


def reg(typ,n=0,dest=False):
    return 0x80000000|((typ&7)<<28)|((typ&0x18)<<8)|n|((15 if dest else 0xe4)<<16)


def instruction(op,*args):
    return [op|(len(args)<<24),*args]


def shader(version,body):
    words=[version,*body,0xffff]
    return struct.pack('<'+str(len(words))+'I',*words)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path)
    parser.add_argument('--alpha-test-support',action='store_true')
    parser.add_argument('--query-counter',action='store_true')
    args=parser.parse_args()
    if args.output is None:
        args.output=Path(__file__).resolve().parents[2]/('analysis/graphics-sm3-alpha-smoke' if args.alpha_test_support else 'analysis/graphics-sm3-smoke')
    args.output.mkdir(parents=True,exist_ok=True)
    # Attribute0 = clip position; attribute1 = UV in xy. Output TEXCOORD0 uses
    # native varying location0. All words are invented test fixture instructions.
    vs=[]
    vs+=instruction(31,0x80000000,reg(1,0,True))
    vs+=instruction(31,0x80000005,reg(1,1,True))
    vs+=instruction(31,0x80000000,reg(6,0,True))
    vs+=instruction(31,0x80000005,reg(6,1,True))
    vs+=instruction(1,reg(6,0,True),reg(1,0))
    vs+=instruction(1,reg(6,1,True),reg(1,1))
    ps=[]
    ps+=instruction(31,0x80000005,reg(1,0,True))
    ps+=instruction(31,0x90000000,reg(10,0,True))
    ps+=instruction(66,reg(0,0,True),reg(1,0),reg(10,0))
    ps+=instruction(5,reg(8,0,True),reg(0,0),reg(2,0))
    inputs={'vert':shader(0xfffe0300,vs),'frag':shader(0xffff0300,ps)}
    report={'layout':LAYOUT,'synthetic':True,'alpha_test_support':args.alpha_test_support,'expected':'fragment rgba = sampled texel rgba * fragment c0 rgba; optional D3D9 alpha test before attachment conversion; no sRGB transfer',
            'vertex_attributes':[{'location':0,'format':'R32G32B32A32_SFLOAT','meaning':'clip position'},
                                 {'location':1,'format':'R32G32B32A32_SFLOAT','meaning':'UV in xy'}],
            'push_constants':{'position_fix':[0,0,1,0],'fragment_fix':[0,0,0,0]},'shaders':{}}
    for stage,data in inputs.items():
        (args.output/('smoke.'+('vso' if stage=='vert' else 'pso'))).write_bytes(data)
        info=compile_shader(data,args.output,alpha_test=args.alpha_test_support)
        output=args.output/('smoke.'+stage+'.spv')
        shutil.copyfile(info['spirv'],output)
        info['spirv']=str(output);report['shaders'][stage]=info
        if stage=='frag' and args.query_counter:
            counter=compile_shader(data,args.output,query_counter=True)
            shutil.copyfile(counter['spirv'],args.output/'smoke.query-counter.frag.spv')
            report['query_counter']=counter
    (args.output/'smoke.json').write_text(json.dumps(report,indent=2)+'\n')
    print(args.output/'smoke.json')


if __name__=='__main__':main()
