#!/usr/bin/env python3
"""Compile only executed, already RGB-half-selected material predicate chains."""
import hashlib,json,os,resource
from pathlib import Path
from catalog_graphics_assets import dat_entries
from sm3_to_spirv import compile_shader

ROOT=Path(__file__).resolve().parents[1]
BASE=ROOT/'analysis/query-counter-20261129'
OUT=BASE/'predicates-expanded'

def main():
    # AArch64/64K-page userspace reserves more virtual address space. Its
    # invocation additionally uses a256MiB systemd memory cgroup.
    address_limit=(512 if os.uname().machine=='aarch64' else 192)*1024**2
    resource.setrlimit(resource.RLIMIT_AS,(address_limit,address_limit))
    os.sched_setaffinity(0,{0,1});os.nice(15)
    OUT.mkdir(exist_ok=True)
    def memory_guard():
        available=next(int(line.split()[1])*1024 for line in Path('/proc/meminfo').read_text().splitlines()if line.startswith('MemAvailable:'))
        minimum=(512 if os.uname().machine=='aarch64' else 256)*1024**2
        if available<minimum:raise SystemExit('Shader build stopped: insufficient spare memory; saved entries can be resumed')
    memory_guard()
    inventory=json.loads((BASE/'predicates/material-inventory.json').read_text())
    selected={r['sha256']:r for r in inventory}
    manifest=json.loads((BASE/'stage-dual-fixed/shaders/manifest.json').read_text())
    profiles=json.loads((BASE/'dual-fixed-comparison.json').read_text())['windows']
    profile=next(w['profile'] for w in profiles if w['mode']==2)
    vertices={}
    for line in profile:
        if 'OP MAP' not in line or ' VS=' not in line or ' PS=' not in line:continue
        ps=line.split(' PS=')[-1].split(':')[-1]
        if ps in selected:vertices.setdefault(ps,line.split(' VS=')[1].split(' PS=')[0].split(':')[-1])
    data=(ROOT/'METAL GEAR RISING REVENGEANCE/GameData/shader.dat').read_bytes()
    previous=json.loads((OUT/'report.json').read_text())['entries'] if (OUT/'report.json').exists() else []
    rows=[];pairs=[]
    for entry in dat_entries(data):
        payload=data[entry['offset']:entry['offset']+entry['size']]
        digest=hashlib.sha256(payload).hexdigest()
        if digest not in selected or any(r['sha256']==digest for r in rows):continue
        original=manifest[digest]
        memory_guard()
        assert original.get('rgb_half_file') and not original['writes_depth']
        prior=next((r for r in previous if r['sha256']==digest),None)
        row=compile_shader(payload,OUT/'shaders',prior=prior,color_fp16=True,alpha_test=True,
                           color_fp16_texture=True,color_fp16_sfu=True,fold_color_predicates=True)
        assert row['color_predicate_folds']==selected[digest]['folds']>0
        row['name']='shader.dat:'+entry['name'];rows.append(row)
        # Match the actual executed vertex shader, not its filename resemblance.
        vs=manifest[vertices[digest]]
        pairs.append(dict(label=row['name']+':rgb-v2',
            vs='$HOME/mgr-aot/native-vulkan/shaders/'+vs['file'],
            ps='$HOME/mgr-aot/native-vulkan/shaders/'+original['rgb_half_file'],
            samples=1,color_count=1,color_format=44,depth_test=True,depth_write=True,
            specializations=[dict(id=400,value=1)]))
        for enabled in (False,True):
            specs=[dict(id=400,value=1),dict(id=401,value=1),dict(id=402,value=int(enabled))]
            pairs.append(dict(label=row['name']+':fold-'+str(int(enabled)),
                vs='$HOME/mgr-aot/native-vulkan/shaders/'+vs['file'],
                ps='$HOME/mgr-aot/query-counter-20261129/tests/predicates-expanded/'+Path(row['spirv']).name,
                samples=1,color_count=1,color_format=44,depth_test=True,depth_write=True,specializations=specs))
        (OUT/'report.json').write_text(json.dumps(dict(entries=rows,errors=0),indent=2)+'\n')
        print(row['name'],row['color_predicate_folds'],flush=True)
    assert len(rows)==len(selected)
    (OUT/'audit.json').write_text(json.dumps(dict(pairs=pairs),indent=2)+'\n')
    print(json.dumps(dict(shaders=len(rows),folds=sum(r['color_predicate_folds']for r in rows),
        self_peak_kib=resource.getrusage(resource.RUSAGE_SELF).ru_maxrss,
        child_peak_kib=resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss)),flush=True)

if __name__=='__main__':main()
