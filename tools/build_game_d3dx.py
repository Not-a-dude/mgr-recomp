#!/usr/bin/env python3
"""Build our PE32 D3DX/native facade only; never install or execute the game."""
import argparse
import os
from pathlib import Path
import subprocess

ROOT=Path(__file__).resolve().parents[1]
EXPORTS=[('D3DXMatrixRotationX',2),('D3DXMatrixMultiply',3),('D3DXVec3TransformNormal',3),
 ('D3DXMatrixRotationY',2),('D3DXCreateTextureFromFileInMemoryEx',15),('D3DXMatrixRotationZ',2),
 ('D3DXVec3Normalize',2),('D3DXMatrixRotationAxis',3),('D3DXMatrixTranspose',2),
 ('D3DXVec3TransformCoord',3),('D3DXMatrixTranslation',4),('D3DXMatrixScaling',4),
 ('D3DXQuaternionRotationAxis',3),('D3DXQuaternionSlerp',4),('D3DXVec4Transform',3),
 ('D3DXMatrixRotationQuaternion',2),('D3DXQuaternionRotationMatrix',2),('D3DXQuaternionInverse',2),
 ('D3DXQuaternionMultiply',3),('D3DXCreateCubeTextureFromFileInMemoryEx',14),
 ('D3DXGetShaderConstantTable',2),('D3DXCreateTexture',8),('D3DXMatrixInverse',3)]
CTAB_COUNTS=[3,1,1,1,1,2,4,2,3,3,3,2,5,4,5,4,5,4,5,4,5,4,5,5,4,5,5]

def main():
 p=argparse.ArgumentParser(description=__doc__)
 p.add_argument('--output',type=Path,default=ROOT/'analysis/graphics-game-d3dx')
 a=p.parse_args();out=a.output.resolve();out.mkdir(parents=True,exist_ok=True)
 os.sched_setaffinity(0,sorted(os.sched_getaffinity(0))[:2]);os.nice(15)
 stubs=[];gate=[]
 def stub(name,kind,method,count,export=False):
  args=','.join('uint32_t a'+str(i) for i in range(count)) or 'void'
  values=','.join('a'+str(i) for i in range(count))
  stubs.append(f'{"" if export else "static "}uint32_t WINAPI {name}({args}) {{ uint32_t args[]={{ {values} }};return invoke({kind},{method},{count},args); }}\n')
  gate.append(f'{{(uint32_t)(uintptr_t)&{name},{kind},{method},{count}}}')
 for i,(name,count) in enumerate(EXPORTS):stub(name,15,i,count,True)
 for i,count in enumerate(CTAB_COUNTS):stub('ctab_'+str(i),14,i,count)
 stubs.append('static const uint32_t constant_vtable[]={'+','.join('(uint32_t)(uintptr_t)&ctab_'+str(i) for i in range(len(CTAB_COUNTS)))+'};\n')
 stubs.append('static const MgrGraphicsGate gates[]={'+','.join(gate)+'};\n')
 (out/'pe_d3dx9_stubs.h').write_text(''.join(stubs))
 (out/'d3dx9.def').write_text('LIBRARY d3dx9_43\nEXPORTS\n'+''.join(f'{name}=_{name}@{n*4}\n' for name,n in EXPORTS))
 (out/'d3d9.def').write_text('LIBRARY d3d9.dll\nEXPORTS\nmgr_graphics_call\nmgr_graphics_init\n')
 def run(*cmd):subprocess.run([str(x) for x in cmd],cwd=ROOT,check=True)
 run('llvm-dlltool','-m','i386','-d',out/'d3d9.def','-l',out/'d3d9.lib')
 run('clang','--target=i686-windows-gnu','-O2','-ffreestanding','-fno-builtin','-fno-stack-protector','-Wall','-Wextra','-Werror','-I',ROOT/'runtime/vulkan','-I',out,'-c',ROOT/'runtime/vulkan/pe_d3dx9.c','-o',out/'pe_d3dx9.obj')
 run('lld-link','/dll','/machine:x86','/safeseh:no','/entry:DllMain@12','/nodefaultlib',f'/def:{out / "d3dx9.def"}',f'/out:{out / "d3dx9_43.dll"}',out/'pe_d3dx9.obj',out/'d3d9.lib')
 print(out/'d3dx9_43.dll')
if __name__=='__main__':main()
