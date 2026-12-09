#!/usr/bin/env python3
"""Invented SM3 point-sprite fixtures; compile with the actual offline emitter."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import sys

ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'tools'))
from sm3_to_spirv import compile_shader


def reg(typ,index=0,dest=False,mask=15,swizzle=0xe4):
    return 0x80000000|((typ&7)<<28)|((typ&0x18)<<8)|index|((mask if dest else swizzle)<<16)


def ins(op,*operands):return [(len(operands)<<24)|op,*operands]
def decl(typ,index,semantic,semantic_index=0):
    return ins(31,0x80000000|semantic|(semantic_index<<16),reg(typ,index,True))
def shader(version,*instructions):
    words=[version]
    for instruction in instructions:words.extend(instruction)
    return struct.pack('<'+'I'*(len(words)+1),*words,0xffff)
def bits(*values):return struct.unpack('<'+'I'*len(values),struct.pack('<'+'f'*len(values),*values))


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output',type=Path,default=ROOT/'analysis/graphics-point-sprite-smoke')
    p.add_argument('--stream-only',action='store_true',help='add only the live second-stream VS to an existing verified fixture')
    args=p.parse_args();out=args.output.resolve();out.mkdir(parents=True,exist_ok=True)
    allowed=os.sched_getaffinity(0).intersection({0,1})
    if allowed:os.sched_setaffinity(0,allowed)
    if os.getpriority(os.PRIO_PROCESS,0)<15:os.setpriority(os.PRIO_PROCESS,0,15)
    vertex_instructions=[
        decl(1,0,0),decl(1,1,5,2),decl(6,0,0),decl(6,1,5,0),
        decl(6,2,4),decl(6,3,10,0),
        ins(81,reg(2,0,True),*bits(8,0,0,0)),
        ins(81,reg(2,1,True),*bits(.5,.75,1,.5)),
        ins(81,reg(2,2,True),*bits(0,0,0,0)),
        ins(1,reg(6,0,True),reg(1,0)),
        ins(2,reg(6,0,True,mask=7),reg(1,0),reg(1,1)),
        ins(2,reg(6,2,True,mask=1),reg(2,0,swizzle=0),reg(1,1,swizzle=0xff)),
        ins(1,reg(6,1,True),reg(2,2)),ins(1,reg(6,3,True),reg(2,1))]
    vs=shader(0xfffe0300,*vertex_instructions)
    stream_instructions=list(vertex_instructions)
    stream_instructions.insert(2,decl(1,2,5,0))
    stream_instructions[-1]=ins(5,reg(6,3,True),reg(2,1),reg(1,2))
    stream_vs=shader(0xfffe0300,*stream_instructions)
    ps=shader(0xffff0300,decl(1,0,5,0),decl(1,1,10,0),
        ins(31,0x90000000,reg(10,0,True)),
        ins(66,reg(0,0,True),reg(1,0),reg(10,0)),
        ins(5,reg(8,0,True),reg(0,0),reg(1,1)))
    records={};compile_inputs=[]
    if args.stream_only:
        previous=json.loads((out/'receipt.json').read_text())
        for name,digest in previous['files'].items():
            if hashlib.sha256((out/name).read_bytes()).hexdigest()!=digest:
                raise ValueError('Existing point fixture identity changed: '+name)
        if (out/'point.vso').read_bytes()!=vs or (out/'point.pso').read_bytes()!=ps:
            raise ValueError('Existing invented SM3 no longer matches generator')
        records=previous['records']
    else:
        (out/'point.vso').write_bytes(vs);(out/'point.pso').write_bytes(ps)
        compile_inputs=[('point.vert.spv',vs,{}),
                               ('point.frag.spv',ps,{'alpha_test':True}),
                               ('point.sprite.frag.spv',ps,{'alpha_test':True,'point_sprite':True})]
    (out/'point.stream.vso').write_bytes(stream_vs)
    compile_inputs.append(('point.stream.vert.spv',stream_vs,{}))
    for name,payload,options in compile_inputs:
        record=compile_shader(payload,out,**options);shutil.copyfile(record['spirv'],out/name)
        records[name]=record
    receipt={'scope':'Invented SM3 only; no game files or target execution',
             'vertex_inputs':[{'usage':0,'index':0,'location':0},{'usage':5,'index':2,'location':1}],
             'stream_vertex_inputs':[{'usage':0,'index':0,'location':0},{'usage':5,'index':2,'location':1},
                                     {'usage':5,'index':0,'location':2}],
             'stream_color':'Original COLOR0 tint multiplied by live TEXCOORD0 input at location2',
             'generator_sha256':hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
             'color0_location':10,'sprite_coordinates':'upper-left gl_PointCoord.xy, Z0 W1',
             'point_size':'8 + missing TEXCOORD2.w; missing input must be all-zero',
             'vertex_position':'POSITION0.xyz + missing TEXCOORD2.xyz; POSITION0.w retained',
             'records':records,'files':{p.name:hashlib.sha256(p.read_bytes()).hexdigest()
                for p in [out/'point.vso',out/'point.pso',out/'point.vert.spv',out/'point.frag.spv',out/'point.sprite.frag.spv',
                          out/'point.stream.vso',out/'point.stream.vert.spv']}}
    (out/'receipt.json').write_text(json.dumps(receipt,indent=2)+'\n')
    print(out/'receipt.json')


if __name__=='__main__':main()
