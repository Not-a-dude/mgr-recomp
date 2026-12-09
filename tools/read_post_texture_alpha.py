#!/usr/bin/env python3
"""Read two pinned live CPU texture shadows; no signals, calls or process writes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import time
import traceback

GRAPHICS='7891b443497cf3b1d64dbfef396d09be92bd7d31f483ac610b3f5b6ac159c4a3'
SOURCE='5da3cb56be7f84ebf8f715ff3a3ff3ad8d358d208adf11a5e16fc20e45cb51c6'
HOST_INSTANCE_RVA=0x1e0690
TARGETS={1073774647,1073758284}


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--layout',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();os.sched_setaffinity(0,{0,1});os.nice(15)
    root=Path.home()/'mgr-aot/native-vulkan';so=root/'lib/wine/aarch64-unix/mgr_game_graphics.so'
    with so.open('rb') as stream:assert hashlib.file_digest(stream,'sha256').hexdigest()==GRAPHICS
    layout=json.loads(args.layout.read_text());assert layout['source_sha256']['game_renderer']==SOURCE
    off=layout['offsets'];pids=[]
    for p in Path('/proc').glob('[0-9]*'):
        try:
            if (p/'comm').read_text().strip()=='METAL GEAR RISI':pids.append(p)
        except OSError:pass
    assert len(pids)==1;proc=pids[0];identity=(proc/'stat').read_text().rsplit(')',1)[1].split()[19]
    assert b'mgr-aot' in (proc/'cmdline').read_bytes()
    maps=[]
    for line in (proc/'maps').read_text().splitlines():
        v=line.split(None,5);a,b=(int(x,16) for x in v[0].split('-'))
        maps.append((a,b,v[1],int(v[2],16),v[5] if len(v)>5 else ''))
    base=next(a for a,b,permissions,offset,path in maps if offset==0 and path==str(so))
    fd=os.open(proc/'mem',os.O_RDONLY|os.O_CLOEXEC)
    def read(address,size):
        assert 0<=size<=2*1024**2 and any(a<=address and address+size<=b and 'r' in permissions for a,b,permissions,_,_ in maps)
        data=os.pread(fd,size,address);assert len(data)==size;return data
    def u64(address):return struct.unpack('<Q',read(address,8))[0]
    def u32(address):return struct.unpack('<I',read(address,4))[0]
    try:
        host=u64(base+HOST_INSTANCE_RVA);renderer=u64(host+off['Host.renderer']);impl=u64(renderer)
        table=impl+off['Impl.textures'];head=table+off['TextureMap.head'];count_address=table+off['TextureMap.count']
        deadline=time.monotonic()+8;last=''
        while time.monotonic()<deadline:
            try:
                first=u64(head);count=u64(count_address);assert 0<count<20000
                node=first;seen=set();rows=[];checks=[]
                while node:
                    assert node not in seen and len(seen)<=count;seen.add(node)
                    next_node=u64(node+off['TextureNode.next'])
                    texture=u64(node+off['TextureNode.value']+off['TextureValue.second'])
                    gpu=u64(texture+off['Texture.gpu'])
                    if gpu and u32(gpu+off['GpuImage.id']) in TARGETS:
                        image=u32(gpu+off['GpuImage.id']);fmt=u32(texture+off['Texture.format'])
                        cpu=read(texture+off['Texture.cpu'],24);begin,end,capacity=struct.unpack('<QQQ',cpu)
                        stride=off['CpuLevel.sizeof'];assert begin<=end<=capacity and (end-begin)%stride==0 and (end-begin)//stride<=90
                        levels=[]
                        for address in range(begin,end,stride):
                            raw=read(address,stride);checks.append((address,raw))
                            def field(name):return struct.unpack_from('<I',raw,off['CpuLevel.'+name])[0]
                            width,height,size,low=(field(x) for x in ('width','height','size','low'))
                            assert 0<size<=1024**2
                            if low:data=read(low,size);checks.append((low,data))
                            else:
                                pointer,finish,limit=struct.unpack_from('<QQQ',raw,off['CpuLevel.shadow']);assert pointer<=finish<=limit
                                if finish==pointer:
                                    levels.append(dict(width=width,height=height,size=size,cpu_upload_absent=True,opaque_proved=False));continue
                                assert finish-pointer>=size
                                data=read(pointer,size);checks.append((pointer,data))
                            stats=dict(width=width,height=height,size=size,sha256=hashlib.sha256(data).hexdigest())
                            if fmt in (21,22):
                                alpha=data[3::4];stats.update(alpha_min=min(alpha),alpha_max=max(alpha),nonopaque=sum(x!=255 for x in alpha),opaque_proved=fmt==22 or all(x==255 for x in alpha))
                            elif fmt==0x31545844:
                                transparent=0
                                for color0,color1,indices in struct.iter_unpack('<HHI',data):
                                    if color0<=color1:transparent+=sum((indices>>(2*k))&3==3 for k in range(16))
                                stats.update(transparent_indices=transparent,opaque_proved=transparent==0)
                            else:stats['opaque_proved']=False
                            levels.append(stats)
                        rows.append(dict(image=image,format=fmt,width=u32(texture+off['Texture.width']),height=u32(texture+off['Texture.height']),levels=levels,opaque_proved=all(x['opaque_proved'] for x in levels)))
                        checks.append((texture+off['Texture.cpu'],cpu))
                    node=next_node
                assert len(seen)==count and {x['image'] for x in rows}==TARGETS
                assert first==u64(head) and count==u64(count_address)
                assert all(read(address,len(raw))==raw for address,raw in checks)
                assert (proc/'stat').read_text().rsplit(')',1)[1].split()[19]==identity
                result=dict(pid=int(proc.name),start_ticks=identity,graphics_sha256=GRAPHICS,layout_source_sha256=SOURCE,
                    method='Read-only stable CPU shadow bytes; no GPU image readback or process writes',textures=rows)
                args.output.write_text(json.dumps(result,indent=2)+'\n');print(json.dumps(result));return
            except (AssertionError,OSError,ValueError):last=traceback.format_exc(limit=2)
        raise RuntimeError('No stable pinned texture snapshot: '+last)
    finally:os.close(fd)


if __name__=='__main__':main()
