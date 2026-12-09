#!/usr/bin/env python3
"""Low-rate read-only CPU/DRM accounting for one existing private game.

No signals, ptrace, game restarts, policy changes or GPU timestamp requests.
Align endpoints to fresh FPS records; keep unrelated process arguments private.
"""
import collections,hashlib,json,os
from pathlib import Path
import time

ROOT=Path.home()/'mgr-aot/native-vulkan'
OUT=Path.home()/'mgr-aot/frame-cost-20261129'
HZ=os.sysconf('SC_CLK_TCK')

def stat(path):
    text=path.read_text();end=text.rfind(')');v=text[end+2:].split()
    return dict(comm=text[text.find('(')+1:end],state=v[0],start_ticks=int(v[19]),
                user_ticks=int(v[11]),system_ticks=int(v[12]),last_cpu=int(v[36]))

def task(path):
    r=stat(path/'stat');s=(path/'schedstat').read_text().split()
    r.update(runtime_ns=int(s[0]),runqueue_ns=int(s[1]),timeslices=int(s[2]))
    for line in(path/'status').read_text().splitlines():
        k,_,v=line.partition(':')
        if k in ['voluntary_ctxt_switches','nonvoluntary_ctxt_switches']:r[k]=int(v)
        elif k=='Cpus_allowed_list':r[k]=v.strip()
    return r

def tasks(pid):
    rows={}
    for p in(Path('/proc')/str(pid)/'task').iterdir():
        try:rows[p.name]=task(p)
        except FileNotFoundError:pass
    return rows

def gpu_fds(pid):
    result={}
    try:
        for p in(Path('/proc')/str(pid)/'fdinfo').iterdir():
            try:
                lines=dict(x.split(':',1)for x in p.read_text().splitlines()if x.startswith('drm-')and ':'in x)
                if 'drm-client-id'in lines:
                    cid=lines['drm-client-id'].strip();result.setdefault(cid,str(p))
            except OSError:pass
    except OSError:pass
    return result

def gpu_read(paths):
    rows={}
    for cid,name in paths.items():
        try:
            values=dict(x.split(':',1)for x in Path(name).read_text().splitlines()if x.startswith('drm-')and ':'in x)
            if values.get('drm-client-id','').strip()!=cid:continue
            rows[cid]={k:v.strip()for k,v in values.items()}
        except OSError:pass
    return rows

def processes(game):
    selected={str(game):'game'}
    for p in Path('/proc').iterdir():
        if not p.name.isdigit():continue
        try:
            name=(p/'comm').read_text().strip()
            if name in ['wineserver','pipewire','Xwayland','steamcompmgr','FEXServer']or name.startswith('gamescope'):
                selected[p.name]=name
            elif 'gamescope'in Path(os.readlink(p/'exe')).name:selected[p.name]=name
        except OSError:pass
    return selected

def cpu_system():
    return {v[0]:list(map(int,v[1:]))for line in Path('/proc/stat').read_text().splitlines()
            if (v:=line.split())and v[0].startswith('cpu')}

def snapshot(selected,fdpaths):
    result=dict(monotonic_ns=time.monotonic_ns(),processes={},gpu={},system_cpu=cpu_system())
    for pid,label in selected.items():
        try:
            r=stat(Path('/proc')/pid/'stat');r['label']=label;result['processes'][pid]=r
            result['gpu'][pid]=gpu_read(fdpaths[pid])
        except OSError:pass
    for name in ['cur_freq','load']:
        p=Path('/sys/class/devfreq/5000000.gpu')/name
        if p.exists():
            try:result['gpu_'+name]=p.read_text().strip()
            except OSError:pass
    return result

def main():
    os.sched_setaffinity(0,{0,1});os.nice(15)
    games=[]
    for p in Path('/proc').iterdir():
        if p.name.isdigit():
            try:
                if(p/'comm').read_text().strip()=='METAL GEAR RISI':games.append(int(p.name))
            except OSError:pass
    assert len(games)==1,games
    pid=games[0];proc=Path('/proc')/str(pid);identity=stat(proc/'stat')['start_ticks']
    assert b'mgr-aot' in(proc/'cmdline').read_bytes()
    state=json.loads((ROOT/'steam-run-state.json').read_text());logs=Path(state['logs'])
    OUT.mkdir(exist_ok=True);selected=processes(pid);fdpaths={p:gpu_fds(p)for p in selected}
    before_tasks=tasks(pid)
    cpu_begin=time.process_time_ns()
    with(logs/'steam-235460.log').open()as log,(logs/'native-fps.jsonl').open()as fps:
        log.seek(0,2);fps.seek(0,2)
        def next_fps(deadline):
            while time.monotonic()<deadline:
                points=[]
                for line in fps:
                    try:points.append(json.loads(line))
                    except json.JSONDecodeError:pass
                if points:return points
                time.sleep(.025)
            raise RuntimeError('No fresh FPS record')
        points=next_fps(time.monotonic()+4)
        first_point=points[-1];initial=snapshot(selected,fdpaths);before_tasks=tasks(pid)
        start=time.monotonic();deadline=start+60;timeline=[];log_lines=[];samples=[]
        while time.monotonic()<deadline:
            assert stat(proc/'stat')['start_ticks']==identity,'Game changed'
            timeline.append(snapshot(selected,fdpaths))
            for line in fps:
                try:samples.append(json.loads(line))
                except json.JSONDecodeError:pass
            log_lines.extend(line.rstrip()for line in log)
            time.sleep(min(1,max(0,deadline-time.monotonic())))
        samples.extend(next_fps(time.monotonic()+4));final=snapshot(selected,fdpaths);after_tasks=tasks(pid)
        log_lines.extend(line.rstrip()for line in log)
    assert stat(proc/'stat')['start_ticks']==identity
    frames=samples[-1]['frame']-first_point['frame'];seconds=(final['monotonic_ns']-initial['monotonic_ns'])/1e9
    assert frames>500 and all(x.get('source_width')==1600 and x.get('source_height')==720 for x in samples)
    per_thread=[]
    for tid,a in before_tasks.items():
        b=after_tasks.get(tid)
        if not b or a['start_ticks']!=b['start_ticks']:continue
        ns=b['runtime_ns']-a['runtime_ns'];delay=b['runqueue_ns']-a['runqueue_ns']
        per_thread.append(dict(tid=int(tid),comm=a['comm'],cpu_ms=ns/1e6,cpu_ms_per_frame=ns/1e6/frames,
            runqueue_ms=delay/1e6,runqueue_ms_per_frame=delay/1e6/frames,
            cpu_percent_one_core=ns/1e9/seconds*100,affinity=a.get('Cpus_allowed_list'),
            voluntary_switches=b.get('voluntary_ctxt_switches',0)-a.get('voluntary_ctxt_switches',0),
            involuntary_switches=b.get('nonvoluntary_ctxt_switches',0)-a.get('nonvoluntary_ctxt_switches',0)))
    per_process=[]
    for p,a in initial['processes'].items():
        b=final['processes'].get(p)
        if not b or a['start_ticks']!=b['start_ticks']:continue
        ticks=b['user_ticks']+b['system_ticks']-a['user_ticks']-a['system_ticks']
        engines=[]
        for cid,g in initial['gpu'].get(p,{}).items():
            g2=final['gpu'].get(p,{}).get(cid,{})
            for k,v in g.items():
                if k.startswith('drm-engine-')and k in g2 and v.endswith(' ns'):
                    delta=int(g2[k].split()[0])-int(v.split()[0]);engines.append(dict(client=cid,engine=k,ms_per_frame=delta/1e6/frames,busy_percent=delta/1e9/seconds*100))
        per_process.append(dict(pid=int(p),label=a['label'],comm=a['comm'],cpu_ms_per_frame=ticks/HZ*1000/frames,cpu_percent_one_core=ticks/HZ/seconds*100,gpu_engines=engines))
    result=dict(pid=pid,start_ticks=identity,run=logs.name,frames=frames,seconds=seconds,
        average_fps=frames/seconds,initial_fps=first_point,fps_samples=samples,
        initial=initial,final=final,timeline=timeline,initial_tasks=before_tasks,final_tasks=after_tasks,
        thread_costs=sorted(per_thread,key=lambda x:-x['cpu_ms']),process_costs=per_process,
        sampler_cpu_ms=(time.process_time_ns()-cpu_begin)/1e6,log_lines=log_lines,
        source_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        limitations=['CPU costs are sums of active execution, not serial frame slices; threads overlap.',
                    'Runqueue delay sums can overlap across threads.',
                    'DRM client engine durations depend on MSM accounting and may include preemption.',
                    'FPS-aligned endpoint polling tolerance25ms plus snapshot duration.',
                    'Only stable process/thread identities contribute deltas.'])
    (OUT/'clean-accounting.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps({k:result[k]for k in ['pid','frames','seconds','average_fps','sampler_cpu_ms']}))

if __name__=='__main__':main()
