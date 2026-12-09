#!/usr/bin/env python3
"""Bounded read-only perf sample with stable FEX code windows and bridge counters."""
import collections,hashlib,json,os,struct,time
from pathlib import Path
from types import SimpleNamespace
import native_game_cpu_sample as cpu

OUT=Path.home()/'mgr-aot/frame-cost-20261129'
EXPECTED_FEX='6c3b32d805a7257a06f409e30f04c08e14ced33f21467afa8508a9ae82fe9e14'

def exports(path):
    data=path.read_bytes();pe=struct.unpack_from('<I',data,60)[0];opt=pe+24
    assert data[pe:pe+4]==b'PE\0\0'and struct.unpack_from('<H',data,opt)[0]==0x20b
    table=opt+struct.unpack_from('<H',data,pe+20)[0]
    sections=[struct.unpack_from('<IIII',data,table+i*40+8)for i in range(struct.unpack_from('<H',data,pe+6)[0])]
    def off(rva):
        for size,start,rawsize,raw in sections:
            if start<=rva<start+min(size,rawsize):return raw+rva-start
        raise ValueError('Export outside raw section')
    er=struct.unpack_from('<I',data,opt+112)[0];e=off(er)
    count,functions,names,ordinals=struct.unpack_from('<IIII',data,e+24)
    assert count<256
    result={}
    for i in range(count):
        n=off(struct.unpack_from('<I',data,off(names)+4*i)[0]);name=data[n:data.index(0,n)].decode()
        ordinal=struct.unpack_from('<H',data,off(ordinals)+2*i)[0]
        result[name]=struct.unpack_from('<I',data,off(functions)+4*ordinal)[0]
    return result

def main():
    os.sched_setaffinity(0,{0,1});os.nice(15)
    pid,identity,prefix=cpu.discover_game();prior=json.loads((Path.home()/'mgr-aot/query-counter-20261129/current-cpu-ip-sample.json').read_text())
    assert prior['pid']==pid and prior['process_start_ticks']==identity['start_ticks']
    maps_text=Path(f'/proc/{pid}/maps').read_text();maps=cpu.maps(pid)
    fex=next(Path(m['path'])for m in maps if m['path'].endswith('/libwow64fex.dll'))
    with fex.open('rb')as f:digest=hashlib.file_digest(f,'sha256').hexdigest()
    assert digest==EXPECTED_FEX,'Installed FEX binary differs from verified decoder'
    weights=collections.Counter();bounds={}
    for row in prior['top_ips']:
        m=row['mapping']
        if not m or m['path']!='[anonymous]'or 'x'not in m['permissions']:continue
        ip=int(row['ip'],16);key=ip&~65535;weights[key]+=row['samples'];bounds[key]=(int(m['start'],16),int(m['end'],16))
    intervals=[]
    for key,_ in weights.most_common():
        lo,hi=bounds[key];candidate=(max(lo,key-16384),min(hi,key+81920));merged=[]
        for a,b in sorted(intervals+[candidate]):
            if merged and a<=merged[-1][1]:merged[-1]=(merged[-1][0],max(b,merged[-1][1]))
            else:merged.append((a,b))
        if sum(b-a for a,b in merged)<=2*1024**2:intervals=merged
    assert intervals
    bridge=next(Path(m['path'])for m in maps if m['path'].endswith('/mgr_wow64_game_aot.dll')and m['offset']==0)
    bridge_base=next(m['start']for m in maps if m['path']==str(bridge)and m['offset']==0)
    names=exports(bridge)
    with bridge.open('rb')as f:bridge_hash=hashlib.file_digest(f,'sha256').hexdigest()
    fd=os.open(f'/proc/{pid}/mem',os.O_RDONLY|os.O_CLOEXEC)
    def diagnostic():
        d=struct.unpack('<8I4Q',os.pread(fd,64,bridge_base+names['mgr_aot_bridge_diagnostics']))
        assert d[0]==1 and d[3]==0x400000
        h=struct.unpack('<4I5Q',os.pread(fd,56,bridge_base+names['mgr_aot_hot_dsp_diagnostics']))
        assert h[0]==1
        return dict(monotonic=time.monotonic(),bridge=dict(zip(['abi','stage','last_status','image_base','entry_rva','image_size','trap_count','reserved','image_address','native_calls','native_yields','native_fallbacks'],d)),hot_dsp=dict(zip(['abi','enabled','armed','last_status','entries','native_hits','fallback_calls','failures','trampoline'],h)))
    try:
        before=[]
        for a,b in intervals:
            data=os.pread(fd,b-a,a);assert len(data)==b-a
            assert os.pread(fd,b-a,a)==data
            before.append(data)
        first=diagnostic()
        args=SimpleNamespace(pages=1,frequency=199,seconds=10,top=4096,synthetic=False)
        profile,status=cpu.sample(pid,identity,prefix,args);assert status==0 and not profile['incomplete']
        second=diagnostic();windows=[];unstable=[]
        for (a,b),data in zip(intervals,before):
            after=os.pread(fd,b-a,a)
            equal=after==data and os.pread(fd,b-a,a)==after
            row=dict(address=hex(a),size=b-a,sha256=hashlib.sha256(data).hexdigest(),immediate_repeat_equal=equal,stable_across_cpu_sample=equal)
            if equal:
                (OUT/f'fex-window-{a:x}.bin').write_bytes(data);windows.append(row)
            else:unstable.append(row)
        final_maps=Path(f'/proc/{pid}/maps').read_text()
        # Rendering can map/unmap unrelated upload buffers. Require stable
        # executable mappings and byte-identical sampled code, rather than
        # rejecting those unrelated data allocations.
        executable_before=[m for m in maps if 'x'in m['permissions']]
        executable_after=[m for m in cpu.maps(pid)if 'x'in m['permissions']]
        assert executable_before==executable_after,'Executable mappings changed'
        capture=dict(pid=pid,start_ticks=identity['start_ticks'],fex_sha256=digest,windows=windows,unstable_windows=unstable,bounded_bytes=sum(b-a for a,b in intervals),all_maps_changed=final_maps!=maps_text,executable_maps_stable=True)
        (OUT/'fex-capture.json').write_text(json.dumps(capture,indent=2)+'\n')
        (OUT/'cpu-ip-stable-code.json').write_text(json.dumps(profile,indent=2)+'\n')
        (OUT/'process-maps.json').write_text(json.dumps(dict(pid=pid,start_ticks=identity['start_ticks'],maps=maps_text),indent=2)+'\n')
        (OUT/'aot-diagnostics.json').write_text(json.dumps(dict(pid=pid,start_ticks=identity['start_ticks'],dll_sha256=bridge_hash,snapshots=[first,second]),indent=2)+'\n')
        print(json.dumps(dict(samples=profile['samples'],windows=len(windows),unstable=len(unstable),bytes=capture['bounded_bytes'],aot_calls_delta=second['bridge']['native_calls']-first['bridge']['native_calls'],hot_dsp_enabled=first['hot_dsp']['enabled'])))
    finally:os.close(fd)

if __name__=='__main__':main()
