#!/usr/bin/env python3
"""Home-only real-game native Vulkan runner. Exactly one MGR, no graphics fallback."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import time

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--probe',action='store_true')
    p.add_argument('--timeout',type=int,default=1200)
    p.add_argument('--stop',action='store_true')
    p.add_argument('--profile',action='store_true',help='Instrument native GPU spans; exclude these samples from FPS acceptance')
    p.add_argument('--renderdoc',action='store_true',help='Enable the private native capture layer; exclude this run from FPS acceptance')
    p.add_argument('--clear-mode',choices=['merge','legacy','ab'],default='merge',help='Choose equivalent clear scheduling; ab logs balanced per-frame comparisons')
    args=p.parse_args()
    home=Path.home();base=home/'mgr-aot';root=base/'native-vulkan';state=root/'run-state.json'
    if args.stop:
        if state.exists():
            data=json.loads(state.read_text());pgid=data.get('pgid')
            if pgid:
                try:os.killpg(pgid,signal.SIGTERM)
                except ProcessLookupError:pass
        return
    with (base/'run.lock').open('a') as lock:
        fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
        for item in Path('/proc').iterdir():
            if not item.name.isdigit():continue
            try:comm=(item/'comm').read_text().lower()
            except OSError:continue
            if 'metal gear' in comm:raise SystemExit('Existing MGR; refusing another process')
        if shutil.disk_usage(home).free<2*1024**3:raise SystemExit('Less than 2GiB storage headroom')
        game=root/'game';steam=home/'.local/share/Steam';prefix=base/'compatdata/pfx'
        proton=steam/'steamapps/common/Proton 11.0 (ARM64)'
        env=os.environ.copy()
        for item in Path('/proc').iterdir():
            if not item.name.isdigit():continue
            try:
                if (item/'comm').read_text().strip()!='steam':continue
                variables=dict(x.decode(errors='replace').split('=',1) for x in (item/'environ').read_bytes().split(b'\0') if b'=' in x)
                for key in ['DISPLAY','WAYLAND_DISPLAY','XAUTHORITY','XDG_RUNTIME_DIR','DBUS_SESSION_BUS_ADDRESS','PULSE_SERVER']:
                    if key in variables:env[key]=variables[key]
                break
            except OSError:continue
        logdir=root/'logs'/str(time.time_ns());logdir.mkdir(parents=True)
        env.update({'DISPLAY':env.get('STEAM_GAME_DISPLAY_0',':1'),
                    'STEAM_COMPAT_DATA_PATH':str(base/'compatdata'),
                    'STEAM_COMPAT_CLIENT_INSTALL_PATH':str(steam),
                    'WINEPREFIX':str(prefix),'SteamAppId':'235460','SteamGameId':'235460','STEAM_COMPAT_APP_ID':'235460',
                    'WINEDLLPATH':str(root/'lib/wine')+':'+str(base/'lib/wine'),
                    'WINEDLLOVERRIDES':'d3d9=n;d3dx9_43=n;dxgi,d3d11,d3d10,d3d10core,d3d12,wined3d=;gameoverlayrenderer,gameoverlayrenderer64=',
                    'PROTON_LOG':'1','PROTON_LOG_DIR':str(logdir),'WINEDEBUG':'+loaddll',
                    'MGR_TRACE_AOT':'','MGR_NATIVE_GRAPHICS_LIBRARY':str(root/'lib/wine/aarch64-unix/mgr_game_graphics.so'),
                    'MGR_NATIVE_SHADER_DIR':str(root/'shaders'),'MGR_NATIVE_FPS_LOG':str(logdir/'native-fps.jsonl'),
                    'MGR_NATIVE_WIDTH':'1600','MGR_NATIVE_HEIGHT':'720',
                    'MGR_NATIVE_PROFILE':'1' if args.profile else '0',
                    'MGR_NATIVE_CLEAR_MODE':args.clear_mode,
                    'VK_DRIVER_FILES':'/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json',
                    'WINEFSYNC':'0','WINEESYNC':'0','PROTON_NO_NTSYNC':'1','PROTON_NO_D3D11':'1',
                    'PROTON_NO_D3D10':'1','DISABLE_VK_LAYER_VALVE_steam_overlay_1':'1',
                    'PROTON_USE_XALIA':'0',
                    'VK_LOADER_LAYERS_DISABLE':'VK_LAYER_VALVE_steam_overlay_1,VK_LAYER_VALVE_steam_fossilize_1',
                    'STEAM_COMPAT_SHADER_PATH':str(root/'shadercache')})
        if args.clear_mode=='ab':
            env['MGR_NATIVE_FRAME_LOG']=str(logdir/'frame-times.jsonl')
        else:
            env.pop('MGR_NATIVE_FRAME_LOG',None)
        env.pop('LD_PRELOAD',None);env.pop('PROTON_USE_WINED3D',None)
        flags=env.get('TU_DEBUG','').replace(',',' ').split()
        flags=[flag for flag in flags if flag!='bos']
        if flags:env['TU_DEBUG']=','.join(flags)
        else:env.pop('TU_DEBUG',None)
        if args.renderdoc:
            capture_root=base/'tools/renderdoc-1.46'
            library=capture_root/'usr/lib64/renderdoc/librenderdoc.so'
            layer=capture_root/'layer/renderdoc_capture.json'
            if not library.is_file() or not layer.is_file():
                raise SystemExit('Prepare the private ARM64 RenderDoc1.46 library/layer first')
            captures=logdir/'renderdoc';captures.mkdir()
            env.update({'VK_LAYER_PATH':str(layer.parent),
                        'VK_INSTANCE_LAYERS':'VK_LAYER_RENDERDOC_Capture',
                        'ENABLE_VULKAN_RENDERDOC_CAPTURE':'1',
                        'MGR_RENDERDOC_LIBRARY':str(library),
                        'MGR_RENDERDOC_REQUEST':str(captures/'capture.request'),
                        'MGR_RENDERDOC_CAPTURE_PREFIX':str(captures/'frame')})
        executable=game/('mgr-d3d9-probe.exe' if args.probe else 'METAL GEAR RISING REVENGEANCE.exe')
        if not executable.exists():raise SystemExit('Stage native runtime first')
        with (logdir/'runner.log').open('w') as output:
            child=subprocess.Popen([str(proton/'proton'),'run',str(executable)],cwd=game,env=env,stdout=output,stderr=subprocess.STDOUT,start_new_session=True)
            data={'runner_pid':os.getpid(),'pgid':child.pid,'probe':args.probe,'profile':args.profile,'logs':str(logdir),'start':time.time(),'exe':str(executable)}
            data['clear_mode']=args.clear_mode
            data['renderdoc']=args.renderdoc
            if args.renderdoc:
                data['capture_request']=env['MGR_RENDERDOC_REQUEST']
                data['capture_prefix']=env['MGR_RENDERDOC_CAPTURE_PREFIX']
                data['fps_acceptance']=False
            if args.clear_mode=='ab':data['frame_timings']=env['MGR_NATIVE_FRAME_LOG']
            data['driver_debug']={k:env[k] for k in [
                'TU_DEBUG','IR3_SHADER_DEBUG','MESA_SHADER_CACHE_DISABLE',
                'MESA_GPU_TRACES','MESA_GPU_TRACEFILE','TU_GPU_TRACEPOINT',
                'TU_AUTOTUNE_ALGO','TU_AUTOTUNE_FLAGS'] if env.get(k)}
            state.write_text(json.dumps(data,indent=2)+'\n');print(json.dumps(data),flush=True)
            try:
                deadline=time.monotonic()+args.timeout
                graphics_log=logdir/'steam-235460.log';offset=0;pending=b''
                while child.poll() is None:
                    if time.monotonic()>=deadline:
                        raise subprocess.TimeoutExpired(child.args,args.timeout)
                    if graphics_log.exists():
                        with graphics_log.open('rb') as source:
                            source.seek(offset);chunk=source.read(256*1024);offset=source.tell()
                        lines=(pending+chunk).split(b'\n');pending=lines.pop()[-4096:]
                        fatal=next((line for line in lines if b'[MGR Vulkan FATAL]' in line),None)
                        if fatal:
                            data['graphics_failure']=fatal.decode(errors='replace')[-2048:]
                            state.write_text(json.dumps(data,indent=2)+'\n')
                            print(data['graphics_failure'],flush=True)
                            # A rejected real frame cannot count as progress. Stop
                            # only our owned group, preserving its diagnostic log.
                            raise subprocess.TimeoutExpired(child.args,'fatal native rendering error')
                    time.sleep(.25)
                status=child.returncode
            except subprocess.TimeoutExpired:
                os.killpg(child.pid,signal.SIGTERM)
                try:status=child.wait(timeout=15)
                except subprocess.TimeoutExpired:os.killpg(child.pid,signal.SIGKILL);status=child.wait()
            finally:
                # Only this candidate's already-private server; never Steam or
                # another prefix. Run after own command has exited.
                cleanup=env.copy();cleanup['WINEPREFIX']=str(prefix)
                subprocess.run([str(proton/'files/bin-arm64/wineserver'),'-k'],env=cleanup,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=15)
            data.update(exit_code=status,end=time.time());state.write_text(json.dumps(data,indent=2)+'\n')
            print(json.dumps(data),flush=True);return status
if __name__=='__main__':sys.exit(main())
