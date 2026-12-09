#!/usr/bin/env python3
"""Read immutable queued draw snapshots from the exact current native renderer.

No ptrace, signals, calls into the process, state writes or restart. Offsets
come from native GCC evaluating the matching source types, not guessed layouts.
"""
import argparse,hashlib,json,math,os,struct,time,traceback
from pathlib import Path

ROOT=Path.home()/'mgr-aot/native-vulkan'
OUT=Path.home()/'mgr-aot/water-shadow-20261129'
GRAPHICS='b8f187166ba4e660fefa8421f45b0ee56639f39c2b8c7ee23617beb4b2fa7967'
HOST_INSTANCE_RVA=0x1d0690

def main():
    global OUT,GRAPHICS,HOST_INSTANCE_RVA
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('label')
    parser.add_argument('--producers',action='store_true',help='Include one representative per caster/depth shader pair and shadow-map generation')
    parser.add_argument('--post',action='store_true',help='Include the executed noise and filter05 postprocess draws')
    parser.add_argument('--graphics-sha',default=GRAPHICS)
    parser.add_argument('--source-sha',default='69348561e7ad28265ac2e05dc1e6fe5da458d22b52a20e51daa2a6ec3297e114')
    parser.add_argument('--host-rva',type=lambda x:int(x,0),default=HOST_INSTANCE_RVA)
    parser.add_argument('--layout',type=Path,default=OUT/'layout.json')
    parser.add_argument('--output',type=Path,default=OUT)
    args=parser.parse_args()
    OUT=args.output;OUT.mkdir(parents=True,exist_ok=True);GRAPHICS=args.graphics_sha;HOST_INSTANCE_RVA=args.host_rva
    assert args.label.replace('-','').isalnum()
    os.sched_setaffinity(0,{0,1});os.nice(15)
    layout=json.loads(args.layout.read_text());off=layout['offsets']
    assert layout['source_sha256']['game_renderer']==args.source_sha
    so=ROOT/'lib/wine/aarch64-unix/mgr_game_graphics.so'
    with so.open('rb')as f:assert hashlib.file_digest(f,'sha256').hexdigest()==GRAPHICS
    pids=[]
    for p in Path('/proc').iterdir():
        if not p.name.isdigit():continue
        try:
            if(p/'comm').read_text().strip()=='METAL GEAR RISI':pids.append(int(p.name))
        except OSError:pass
    assert len(pids)==1;p=Path('/proc')/str(pids[0]);assert b'mgr-aot'in(p/'cmdline').read_bytes()
    identity=(p/'stat').read_text().rsplit(')',1)[1].split()[19]
    maps=[]
    for line in(p/'maps').read_text().splitlines():
        v=line.split(None,5);a,b=[int(x,16)for x in v[0].split('-')]
        maps.append((a,b,v[1],int(v[2],16),v[5]if len(v)>5 else ''))
    base=next(a for a,b,perm,offset,path in maps if offset==0 and path==str(so))
    fd=os.open(p/'mem',os.O_RDONLY|os.O_CLOEXEC)
    def read(a,n):
        assert n<=8*1024**2 and any(lo<=a and a+n<=hi and 'r'in perm for lo,hi,perm,_,_ in maps),(hex(a),n)
        b=os.pread(fd,n,a)
        if len(b)!=n:raise ValueError('Short live read')
        return b
    def u64(a):return struct.unpack('<Q',read(a,8))[0]
    def vector(a,stride=1,max_count=100000):
        raw=read(a,24);start,end,capacity=struct.unpack('<QQQ',raw)
        assert start<=end<=capacity and (end-start)%stride==0 and (end-start)//stride<=max_count
        return raw,start,(end-start)//stride
    def string(a):
        raw=read(a,32);address,length=struct.unpack_from('<QQ',raw);assert length<=512
        return read(address,length).decode()
    def usage(a):
        raw,start,count=vector(a+off['ConstantUsage.spans'],4,1152)
        spans=[struct.unpack_from('<HH',read(start,4*count),4*i)for i in range(count)]
        size=struct.unpack('<I',read(a+off['ConstantUsage.total_bytes'],4))[0]
        assert sum(n for _,n in spans)==size and size<=4608 and all(o+n<=4608 for o,n in spans)
        return dict(spans=spans,size=size)
    def constants(arena,offset,size,description):
        assert size==description['size']and offset+size<=len(arena)
        data=arena[offset:offset+size];registers={};cursor=0
        for at,n in description['spans']:
            assert at%4==0 and n%4==0
            for j in range(0,n,4):
                index=(at+j)//16;lane=((at+j)%16)//4
                if index<256:
                    registers.setdefault(str(index),[None]*4)[lane]=struct.unpack_from('<I',data,cursor+j)[0]
            cursor+=n
        return dict(register_bits=registers,packed_sha256=hashlib.sha256(data).hexdigest(),size=size)
    shader_cache={};pipeline_cache={}
    def shader(ptr):
        if ptr not in shader_cache:
            name=string(ptr+off['Shader.normal']+off['GameShader.debug_label'])
            assert name.startswith(('shader.dat:','shadereff.dat:','shader'))
            shader_cache[ptr]=dict(label=name)
        return shader_cache[ptr]
    try:
        host=u64(base+HOST_INSTANCE_RVA);renderer=u64(host+off['Host.renderer']);impl=u64(renderer)
        deadline=time.monotonic()+8;attempts=0;last_error='';last_counts=None
        while time.monotonic()<deadline:
            attempts+=1
            try:
                frame_no=u64(impl+off['Impl.frames'])
                fh,fp,count=vector(impl+off['Impl.frame'],off['FrameOp.size'],4096)
                if count<500:time.sleep(.003);continue
                ah,ap,alen=vector(impl+off['Impl.const_arena'],1,8*1024**2)
                ph,pp,pcount=vector(impl+off['Impl.base_pipeline_storage'],off['BasePipelineSpec.size'],100000)
                raw=read(fp,count*off['FrameOp.size']);arena=read(ap,alen)
                # Validate the captured bytes immediately. Parsing producer
                # constants can outlast a frame; the owned copies remain valid.
                if fh!=read(impl+off['Impl.frame'],24)or ah!=read(impl+off['Impl.const_arena'],24)or frame_no!=u64(impl+off['Impl.frames']):continue
                if raw!=read(fp,len(raw))or arena!=read(ap,alen):continue
                if fh!=read(impl+off['Impl.frame'],24)or ah!=read(impl+off['Impl.const_arena'],24)or frame_no!=u64(impl+off['Impl.frames']):continue
                selected=[];producer_seen=set();receiver_count=0
                for index in range(count):
                    at=index*off['FrameOp.size']
                    if struct.unpack_from('<I',raw,at+off['FrameOp.kind'])[0]!=0:continue
                    ps=struct.unpack_from('<Q',raw,at+off['FrameOp.ps'])[0]
                    if not ps:continue
                    info=shader(ps);label=info['label']
                    receiver='modelshadernewshadowreceiver' in label
                    producer=args.producers and any(x in label for x in ['modelshadershadowcaster','modelshaderzmap'])
                    post=args.post and any(x in label for x in ('filtershadergathernoise','filter05.pso'))
                    if not receiver and not producer and not post and 'modelshaderwtr' not in label:continue
                    vs=struct.unpack_from('<Q',raw,at+off['FrameOp.vs'])[0];vertex=shader(vs)
                    if producer:
                        key=(receiver_count,label,vertex['label'])
                        if key in producer_seen:continue
                        producer_seen.add(key)
                    if receiver:receiver_count+=1
                    if 'normal_usage'not in vertex:vertex['normal_usage']=usage(vs+off['Shader.normal_usage'])
                    for k in ['normal_usage','alpha_usage']:
                        if k not in info:info[k]=usage(ps+off['Shader.'+k])
                    pi=struct.unpack_from('<I',raw,at+off['FrameOp.base_pipeline'])[0];assert pi<pcount
                    if pi not in pipeline_cache:
                        q=read(pp+pi*off['BasePipelineSpec.size'],off['BasePipelineSpec.size']);state={}
                        for k in ['depth_test','depth_write','stencil_test']:state[k]=bool(q[off['PipelineSpec.'+k]])
                        for k in ['depth_compare','cull','front_face','topology']:state[k]=struct.unpack_from('<I',q,off['PipelineSpec.'+k])[0]
                        for face in ['stencil_front','stencil_back']:state[face]=dict(zip(['fail','pass','depth_fail','compare','compare_mask','write_mask','reference'],struct.unpack_from('<7I',q,off['PipelineSpec.'+face])))
                        blend_ptr,blend_end,_=struct.unpack_from('<QQQ',q,off['PipelineSpec.blend']);assert 0<=blend_end-blend_ptr<=128
                        state['blend']=[list(struct.unpack_from('<8I',read(blend_ptr,blend_end-blend_ptr),j))for j in range(0,blend_end-blend_ptr,32)]
                        state['alpha_test']=bool(q[off['BasePipelineSpec.alpha_test']]);pipeline_cache[pi]=state
                    state=pipeline_cache[pi]
                    vo,vs_size,po,ps_size=struct.unpack_from('<4I',raw,at+off['FrameOp.vc_offset'])
                    draw=at+off['FrameOp.draw'];tex=[]
                    for slot in range(16):
                        image,sampler=struct.unpack_from('<II',raw,draw+off['DrawState.fragment_textures']+slot*off['TextureBinding.size'])
                        if image:tex.append(dict(slot=slot,image=image,sampler=sampler))
                    selected.append(dict(op=index,ps=label,vs=vertex['label'],pipeline_index=pi,pipeline=state,
                        draw_count=struct.unpack_from('<I',raw,draw+off['DrawState.count'])[0],
                        viewport=list(struct.unpack_from('<6f',raw,draw+off['DrawState.viewport'])),
                        scissor=list(struct.unpack_from('<2i2I',raw,draw+off['DrawState.scissor'])),
                        correction=list(struct.unpack_from('<8f',raw,draw+off['DrawState.correction'])),
                        stencil_reference=struct.unpack_from('<I',raw,draw+off['DrawState.stencil_reference'])[0],
                        shadow_zero=bool(raw[at+off['FrameOp.shadow_zero_cascade']]),shadow_unit=bool(raw[at+off['FrameOp.shadow_unit_bounds']]),textures=tex,
                        rt_surface_pointers=list(struct.unpack_from('<Q',raw,at+off['FrameOp.targets']+j*16)[0]for j in range(4)),
                        depth_surface_pointer=struct.unpack_from('<Q',raw,at+off['FrameOp.depth'])[0],
                        vertex_constants=constants(arena,vo,vs_size,vertex['normal_usage']),
                        fragment_constants=constants(arena,po,ps_size,info['alpha_usage']if state['alpha_test']else info['normal_usage'])))
                shadows=[x for x in selected if 'newshadowreceiver'in x['ps']]
                water=[x for x in selected if 'modelshaderwtr'in x['ps']]
                last_counts=dict(ops=count,shadows=len(shadows),water=len(water))
                if not water:time.sleep(.003);continue
                if ph!=read(impl+off['Impl.base_pipeline_storage'],24):continue
                assert(p/'stat').read_text().rsplit(')',1)[1].split()[19]==identity
                result=dict(label=args.label,pid=pids[0],start_ticks=identity,frame=frame_no,op_count=count,attempts=attempts,graphics_sha256=GRAPHICS,layout_source=layout,frame_sha256=hashlib.sha256(raw).hexdigest(),arena_sha256=hashlib.sha256(arena).hexdigest(),queued_bytes_stable=True,draws=selected)
                target=OUT/(args.label+'-state.json');target.write_text(json.dumps(result,indent=2)+'\n')
                print(json.dumps(dict(frame=frame_no,ops=count,selected=len(selected),shadows=len(shadows),water=len(water),attempts=attempts,path=str(target))));return
            except (OSError,ValueError,AssertionError,UnicodeDecodeError)as error:
                last_error=traceback.format_exc(limit=2)[-1200:]
                shader_cache.clear();pipeline_cache.clear();time.sleep(.003)
        raise RuntimeError('No stable complete shadow/water snapshot in8seconds; '+str(last_counts)+'; '+last_error)
    finally:os.close(fd)

if __name__=='__main__':main()
