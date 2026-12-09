#!/usr/bin/env python3
"""Build a typed PE32 COM facade for our native Vulkan transport; never launch.

Method signatures/stack-word counts come from the installed Wine SDK header.
There are no copied game bytes and no fallback renderer dependencies.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

ROOT=Path(__file__).resolve().parents[1]
INTERFACES=[('IDirect3D9',1),('IDirect3DDevice9',2),('IDirect3DTexture9',3),
 ('IDirect3DCubeTexture9',4),('IDirect3DSurface9',5),('IDirect3DVertexBuffer9',6),
 ('IDirect3DIndexBuffer9',7),('IDirect3DVertexShader9',8),('IDirect3DPixelShader9',9),
 ('IDirect3DVertexDeclaration9',10),('IDirect3DQuery9',11),('IDirect3DStateBlock9',12),
 ('IDirect3DSwapChain9',13)]

def methods(text,interface):
    body=re.search(r'DECLARE_INTERFACE_IID_\('+interface+r',.*?\n\{(.*?)\n\};',text,re.S)
    if not body:raise ValueError('Missing interface '+interface)
    pattern=r'STDMETHOD(?:_\(\s*(.*?)\s*,\s*(\w+)\s*\)|\(\s*(\w+)\s*\))\s*\(\s*THIS(.*?)\)\s*PURE'
    result=[]
    for ret,typed,name,tail in re.findall(pattern,body[1],re.S):
        ret=ret or 'HRESULT';name=typed or name
        tail=' '.join(tail.strip().removeprefix('_').split())
        arguments=[]
        for index,arg in enumerate(tail.split(',') if tail else []):
            arg=arg.strip()
            if arg.endswith('*'):
                candidate='arg'+str(index)
                arguments.append((arg+' '+candidate,candidate))
                continue
            match=re.search(r'(\w+)\s*(?:\[[^]]*\])?$',arg)
            if not match:raise ValueError('Unsupported argument '+arg)
            candidate=match[1]
            if arg==candidate:
                candidate='arg'+str(index)
                arg+=' '+candidate
            arguments.append((arg,candidate))
        result.append((ret,name,arguments))
    if not result:raise ValueError('No methods '+interface)
    return result

def generate(text):
    source=[];tables=[];gates=[];manifest=[]
    for interface,kind in INTERFACES:
        definitions=methods(text,interface)
        if interface=='IDirect3D9' and len(definitions)!=17:raise ValueError('D3D9 count')
        if interface=='IDirect3DDevice9' and len(definitions)!=119:raise ValueError('Device9 count')
        names=[]
        for slot,(ret,name,arguments) in enumerate(definitions):
            symbol=f'pe_{kind}_{name}'
            names.append(symbol)
            parameters=[f'{interface} *This',*[arg for arg,_ in arguments]]
            words=['(uint32_t)(uintptr_t)This']
            for arg,var in arguments:
                typ=arg[:arg.rfind(var)].strip()
                words.append(f'word_float({var})' if typ in ('float','FLOAT') else f'(uint32_t)(uintptr_t){var}')
            argc=len(words)
            if argc>32:raise ValueError('Packet args exceed limit')
            body=[f'static {ret} WINAPI {symbol}('+','.join(parameters)+') {']
            special=False
            if interface=='IDirect3D9' and name=='CreateDevice':
                body.append(f'int32_t prelude=prepare_window({arguments[4][1]},{arguments[2][1]});if(prelude<0)return prelude;');special=True
            if interface=='IDirect3DDevice9' and name=='Reset':
                body.append(f'int32_t prelude=prepare_window({arguments[0][1]},device_window);if(prelude<0)return prelude;');special=True
            if interface in ('IDirect3DDevice9','IDirect3DSwapChain9') and name=='Present':
                body.append(f'int32_t prelude=maintain_window_size({arguments[2][1]});if(prelude<0)return prelude;');special=True
            if interface=='IDirect3D9' and name=='GetAdapterMonitor':
                body.append(f'(void)This;(void){arguments[0][1]};return MonitorFromWindow(device_window,MONITOR_DEFAULTTOPRIMARY);')
                special=True
            else:
                body.append(f'MgrGraphicsCall call={{MGR_GRAPHICS_ABI,{kind},{slot},{argc},{{'+','.join(words)+'},0,0};')
                if ret=='void':body.append('(void)mgr_graphics_call(&call);')
                elif ret in ('float','FLOAT'):body.append('return float_word((uint32_t)mgr_graphics_call(&call));');special=True
                else:body.append(f'return ({ret})(uintptr_t)(uint32_t)mgr_graphics_call(&call);')
            body.append('}')
            source.append('\n'.join(body))
            if not special:gates.append(f'{{(uint32_t)(uintptr_t)&{symbol},{kind},{slot},{argc}}}')
            manifest.append({'kind':kind,'interface':interface,'slot':slot,'method':name,'argc':argc,
                             'return':ret,'aot_gate':not special})
        source.append(f'static const void *pe_vtable_{kind}[]={{'+','.join('(const void *)&'+n for n in names)+'};')
        tables.append((kind,f'pe_vtable_{kind}'))
    source.append('static const MgrGraphicsGate gates[]={'+','.join(gates)+'};')
    source.append('static int32_t register_tables(void) {\nMgrGraphicsCall call={MGR_GRAPHICS_ABI,0,6,2,{0},0,0};\nint32_t result;')
    for kind,table in tables:
        source.append(f'call.args[0]={kind};call.args[1]=(uint32_t)(uintptr_t){table};if((result=raw_call(&call))<0)return result;')
    source.append('call.method=1;call.args[0]=(uint32_t)(uintptr_t)gates;call.args[1]=sizeof(gates)/sizeof(gates[0]);return raw_call(&call);\n}')
    return '\n'.join(source)+'\n',manifest

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,default=ROOT/'analysis/graphics-game-d3d9')
    parser.add_argument('--header',type=Path,default=Path('/usr/include/wine/windows/d3d9.h'))
    args=parser.parse_args()
    available=sorted(os.sched_getaffinity(0));os.sched_setaffinity(0,available[:1]);os.nice(15)
    out=args.output.resolve();out.mkdir(parents=True,exist_ok=True)
    generated,manifest=generate(args.header.read_text())
    (out/'pe_d3d9_methods.h').write_text(generated)
    def run(*command):subprocess.run([str(c) for c in command],check=True,cwd=ROOT)
    imports={
      'ntdll':['NtQueryVirtualMemory@24','__wine_unix_call@16'],
      'kernel32':['Sleep@4','InterlockedCompareExchange@12','InterlockedExchange@8','GetEnvironmentVariableA@12','GetModuleHandleA@4'],
      'user32':['GetPropA@8','GetClientRect@8','MonitorFromWindow@8','SetWindowPos@28','GetWindowLongA@8','AdjustWindowRectEx@16']}
    for dll,names in imports.items():
        definition=out/(dll+'.def');definition.write_text('LIBRARY '+dll+'.dll\nEXPORTS\n'+'\n'.join(names)+'\n')
        run('llvm-dlltool','-m','i386','-k','-d',definition,'-l',out/(dll+'.lib'))
    source=ROOT/'runtime/vulkan/pe_d3d9.c'
    run('clang','--target=i686-windows-gnu','-std=c11','-O2','-ffreestanding','-fno-builtin',
        '-fno-stack-protector','-Wall','-Wextra','-Werror','-Wno-ignored-attributes',
        '-I','/usr/include/wine/windows','-I','/usr/include/wine/msvcrt',
        '-I',ROOT/'runtime/vulkan','-I',out,'-c',source,'-o',out/'pe_d3d9.obj')
    exports={'Direct3DCreate9':'Direct3DCreate9@4','Direct3DCreate9Ex':'Direct3DCreate9Ex@8',
      'mgr_graphics_init':'mgr_graphics_init','mgr_graphics_call':'mgr_graphics_call',
      'D3DPERF_BeginEvent':'D3DPERF_BeginEvent@8','D3DPERF_EndEvent':'D3DPERF_EndEvent@0',
      'D3DPERF_GetStatus':'D3DPERF_GetStatus@0','D3DPERF_QueryRepeatFrame':'D3DPERF_QueryRepeatFrame@0',
      'D3DPERF_SetMarker':'D3DPERF_SetMarker@8','D3DPERF_SetOptions':'D3DPERF_SetOptions@4',
      'D3DPERF_SetRegion':'D3DPERF_SetRegion@8'}
    definition=out/'d3d9.def';definition.write_text('LIBRARY d3d9.dll\nEXPORTS\n'+''.join(f'{a}={"_" if "@" in b else ""}{b}\n' for a,b in exports.items()))
    run('lld-link','/dll','/machine:x86','/safeseh:no','/nodefaultlib','/entry:DllMain@12',
        f'/def:{definition}',f'/out:{out / "d3d9.dll"}',f'/implib:{out / "d3d9.lib"}',out/'pe_d3d9.obj',
        *[out/(dll+'.lib') for dll in imports])
    # LLD's alias-based import library forgets stdcall suffixes. Generate a
    # consumer import library with decorated symbols and undecorated DLL names.
    import_definition=out/'d3d9-import.def'
    import_definition.write_text('LIBRARY d3d9.dll\nEXPORTS\n'+'\n'.join(exports.values())+'\n')
    run('llvm-dlltool','-m','i386','-k','-d',import_definition,'-l',out/'d3d9.lib')
    probe=ROOT/'runtime/vulkan/pe_d3d9_probe.c'
    probe_def=out/'probe_kernel32.def'
    probe_def.write_text('LIBRARY kernel32.dll\nEXPORTS\nExitProcess@4\nWriteFile@20\nGetStdHandle@4\n')
    run('llvm-dlltool','-m','i386','-k','-d',probe_def,'-l',out/'probe_kernel32.lib')
    run('clang','--target=i686-windows-gnu','-std=c11','-O1','-ffreestanding','-fno-builtin',
        '-fno-stack-protector','-Wall','-Wextra','-Werror','-Wno-ignored-attributes',
        '-I','/usr/include/wine/windows','-I','/usr/include/wine/msvcrt',
        '-c',probe,'-o',out/'probe.obj')
    run('lld-link','/machine:x86','/safeseh:no','/nodefaultlib','/subsystem:console',
        '/entry:mainCRTStartup@0',f'/out:{out / "mgr-d3d9-probe.exe"}',
        out/'probe.obj',out/'d3d9.lib',out/'probe_kernel32.lib')
    (out/'methods.json').write_text(json.dumps(manifest,indent=2)+'\n')
    provenance={str(p):hashlib.sha256(p.read_bytes()).hexdigest() for p in
                (source,probe,ROOT/'runtime/vulkan/game_abi.h',Path(__file__),args.header,
                 out/'pe_d3d9_methods.h',out/'d3d9.dll',out/'mgr-d3d9-probe.exe')}
    (out/'provenance.json').write_text(json.dumps(provenance,indent=2)+'\n')
    print(json.dumps({'dll':str(out/'d3d9.dll'),'methods':len(manifest),'aot_gates':sum(m['aot_gate'] for m in manifest)},indent=2))

if __name__=='__main__':main()
