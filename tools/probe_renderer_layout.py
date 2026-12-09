#!/usr/bin/env python3
"""Derive read-only diagnostic offsets from exact renderer sources, no ELF build.

Native GCC syntax-only assertions intentionally print their evaluated constants.
Only private source copies get an access-control friend; the live binary stays.
"""
import argparse,hashlib,json,os,re,shutil,subprocess
from pathlib import Path

BASE=Path.home()/'mgr-aot/query-counter-20261129'
OUT=Path.home()/'mgr-aot/water-shadow-20261129'

def main():
    global OUT
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-dir',type=Path,default=BASE/'src/runtime/vulkan')
    parser.add_argument('--output',type=Path,default=OUT)
    args=parser.parse_args();OUT=args.output;OUT.mkdir(parents=True,exist_ok=True)
    os.sched_setaffinity(0,{0,1});os.nice(15)
    assert int(next(x.split()[1]for x in Path('/proc/meminfo').read_text().splitlines()if x.startswith('MemAvailable:')))>512*1024
    src=OUT/'layout-src';src.mkdir(parents=True,exist_ok=True)
    original=args.source_dir
    for directory in (BASE/'src/runtime/vulkan',original):
        for p in directory.glob('*.h'):shutil.copyfile(p,src/p.name)
    header=src/'game_renderer.h';text=header.read_text();assert text.count('class NativeGameRenderer {')==1
    header.write_text(text.replace('class NativeGameRenderer {','class NativeGameRenderer {\n  friend struct RendererLayoutProbe;'))
    fields={}
    def add(name,expr):fields[name]=expr
    for name in ['frames','frame','inflight_frame','const_arena','base_pipeline_storage','state']:add('Impl.'+name,'__builtin_offsetof(I,'+name+')')
    add('Impl.textures','__builtin_offsetof(I,textures)')
    add('TextureMap.head','__builtin_offsetof(TextureMap,_M_h._M_before_begin._M_nxt)')
    add('TextureMap.count','__builtin_offsetof(TextureMap,_M_h._M_element_count)')
    add('TextureNode.next','__builtin_offsetof(TextureNode,_M_nxt)')
    add('TextureNode.value','__builtin_offsetof(TextureNode,_M_storage)')
    add('TextureValue.second','__builtin_offsetof(TextureValue,second)')
    for name in ['width','height','format','cpu','gpu']:add('Texture.'+name,'__builtin_offsetof(I::Texture,'+name+')')
    add('CpuLevel.sizeof','sizeof(I::CpuLevel)')
    for name in ['width','height','pitch','size','low','shadow']:add('CpuLevel.'+name,'__builtin_offsetof(I::CpuLevel,'+name+')')
    add('GpuImage.id','__builtin_offsetof(I::GpuImage,id)')
    add('FrameOp.size','sizeof(I::FrameOp)')
    for name in ['kind','ps','vs','draw','vc_offset','vc_size','pc_offset','pc_size','base_pipeline','shadow_zero_cascade','shadow_unit_bounds','uniform_samplers','targets','depth']:add('FrameOp.'+name,'__builtin_offsetof(I::FrameOp,'+name+')')
    for name in ['normal','normal_usage','alpha_usage','is_shadow_receiver']:add('Shader.'+name,'__builtin_offsetof(I::Shader,'+name+')')
    for name in ['debug_label','sampler_mask']:add('GameShader.'+name,'__builtin_offsetof(GameShader,'+name+')')
    for name in ['spans','total_bytes']:add('ConstantUsage.'+name,'__builtin_offsetof(ConstantUsage,'+name+')')
    for name in ['fragment_textures','correction','viewport','scissor','stencil_reference','count']:add('DrawState.'+name,'__builtin_offsetof(DrawState,'+name+')')
    add('TextureBinding.size','sizeof(TextureBinding)')
    add('BasePipelineSpec.size','sizeof(I::BasePipelineSpec)')
    for name in ['spec','alpha_test']:add('BasePipelineSpec.'+name,'__builtin_offsetof(I::BasePipelineSpec,'+name+')')
    for name in ['depth_test','depth_write','depth_compare','stencil_test','stencil_front','stencil_back','cull','front_face','blend','topology']:add('PipelineSpec.'+name,'__builtin_offsetof(PipelineSpec,'+name+')')
    add('UniformSampler.size','sizeof(I::FrameOp::UniformSampler)')
    for name in ['border_axes','border']:add('UniformSampler.'+name,'__builtin_offsetof(I::FrameOp::UniformSampler,'+name+')')
    receipt=json.loads((BASE/'asm/game_renderer-receipt.json').read_text())
    env=os.environ.copy();env.update(json.loads((Path.home()/'mgr-aot/build-frame-pacing/renderer-compile-receipt.json').read_text())['environment_overrides']);env['LC_ALL']='C'
    result={};source_hashes={}
    for unit,queries in [('game_renderer',fields),('game_unix',{'Host.renderer':'__builtin_offsetof(Host,renderer)'})]:
        source=original/(unit+'.cpp')
        if not source.exists():source=BASE/'src/runtime/vulkan'/(unit+'.cpp')
        original_text=source.read_text();source_hashes[unit]=hashlib.sha256(original_text.encode()).hexdigest()
        prefix='\nnamespace mgr::vulkan { struct RendererLayoutProbe { using I=NativeGameRenderer::Impl; using TextureMap=decltype(I::textures); using TextureValue=std::pair<const uint32_t,std::shared_ptr<I::Texture>>; using TextureNode=std::__detail::_Hash_node<TextureValue,false>;\n'if unit=='game_renderer'else '\n'
        suffix='};}\n'if unit=='game_renderer'else ''
        assertions='\n'.join('static_assert('+expr+' == 2147483647ULL, "LAYOUT_'+name+'");'for name,expr in queries.items())
        path=src/(unit+'.cpp');path.write_text(original_text+prefix+assertions+suffix)
        cmd=list(receipt['command']);i=cmd.index('-S');cmd=cmd[:i]+['-fsyntax-only',str(path)]
        cmd.insert(4,'-I'+str(src));cmd+=['-Wno-invalid-offsetof','-fno-access-control'];cmd=[x for x in cmd if x not in ['-O2','-g1','-Werror']]
        log=OUT/(unit+'-layout.log')
        with log.open('w')as f:r=subprocess.run(cmd,env=env,stdout=f,stderr=subprocess.STDOUT)
        text=log.read_text();name=None;found={}
        for line in text.splitlines():
            m=re.search(r'static assertion failed: LAYOUT_([A-Za-z0-9_.]+)',line)
            if m:name=m[1]
            m=re.search(r'comparison reduces to .*?\((\d+) ==',line)
            if m and name:found[name]=int(m[1]);name=None
        assert set(found)==set(queries),(unit,r.returncode,sorted(set(queries)-set(found)))
        result.update(found);print(unit,'layout constants',len(found),flush=True)
    (OUT/'layout.json').write_text(json.dumps(dict(offsets=result,source_sha256=source_hashes,method='Native GCC14 syntax-only constant evaluation; no live writes or binary emitted'),indent=2)+'\n')

if __name__=='__main__':main()
