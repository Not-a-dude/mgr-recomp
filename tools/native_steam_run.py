#!/usr/bin/env python3
"""Steam %command% wrapper for the staged native Vulkan candidate.

No nested Proton, installed-file writes, profile copying or graphics fallback.
Deploy beside steam_run.py under ~/mgr-aot. --check is read-only.
"""
import argparse
import fcntl
import json
import os
from pathlib import Path
import signal
import shutil
import subprocess
import sys
import time
from steam_run import (Config, EXE_NAME, EXE_SHA256, HEADROOM, CPU_DLL,
                       command_with_candidate, existing_game_processes,
                       private_path, registry_with_backend, sha256)

RUNTIME_FLAGS = ('MGR_NATIVE_ASTC', 'MGR_NATIVE_TEXTURE_DUMP', 'MGR_AOT_HOT_DSP', 'MGR_NATIVE_RECORD_OVERLAP',
                 'MGR_NATIVE_QUERY_POOL_BATCH', 'MGR_NATIVE_CPU_PHASES',
                 'MGR_NATIVE_DEFER_READBACK', 'MGR_NATIVE_MAIN_BIG_CORES',
                 'MGR_NATIVE_SHADOW_CLIP_POLICY', 'MGR_NATIVE_POST_CHAIN',
                 'MGR_NATIVE_WATER_PARAMS', 'MGR_NATIVE_MODEL_RGB_HALF',
                 'MGR_NATIVE_SOFTPT_GATHER', 'MGR_NATIVE_UBO_RANGE')


def build_plan(home, command, environment, expected_hash=EXE_SHA256):
    base = Path(home)/'mgr-aot'
    root = base/'native-vulkan'
    installed = Path(environment.get('STEAM_COMPAT_INSTALL_PATH',
        str(Path(home)/'.local/share/Steam/steamapps/common/METAL GEAR RISING REVENGEANCE')))
    config = Config(Path(home), base, installed, expected_hash)
    prefix = private_path(config, base/'compatdata/pfx')
    candidate = private_path(config, root/'game'/EXE_NAME)
    if candidate.is_symlink() or sha256(candidate) != expected_hash:
        raise ValueError('Staged native EXE differs from pinned build; regenerate privately')
    if sha256(installed/EXE_NAME) != expected_hash:
        raise ValueError('Unsupported installed EXE after Steam update; regenerate before launching')
    required = ['lib/wine/aarch64-unix/mgr_wine_game.so',
                'lib/wine/aarch64-unix/mgr_game_graphics.so',
                'bin/'+CPU_DLL, 'game/d3d9.dll', 'game/d3dx9_43.dll',
                'shaders/manifest.json', 'deployment-receipt.json']
    for name in required:
        p = private_path(config, root/name)
        if not p.is_file() or not p.stat().st_size:
            raise ValueError('Missing native runtime: '+name)
    receipt = json.loads((root/'deployment-receipt.json').read_text())
    if sha256(root/'shaders/manifest.json') != receipt['shader_manifest_sha256']:
        raise ValueError('Staged shader manifest differs from deployment receipt')
    for name in ['d3d9.dll', 'd3dx9_43.dll']:
        if sha256(root/'game'/name) != receipt['bridge_files'][name]:
            raise ValueError('Staged facade differs from deployment receipt: '+name)
    reg = (prefix/'system.reg').read_text()
    if registry_with_backend(reg) != reg:
        raise ValueError('Private prefix no longer selects our CPU wrapper; redeploy privately')
    target = private_path(config, prefix/'drive_c/windows/system32'/CPU_DLL)
    if sha256(target) != sha256(root/'bin'/CPU_DLL):
        raise ValueError('Private CPU wrapper differs from native runtime; redeploy privately')
    for name in ['GameData', 'steam_api.dll']:
        if (root/'game'/name).resolve() != (installed/name).resolve():
            raise ValueError('Private game input must refer to user installation: '+name)
    for key in ['SteamAppId', 'SteamGameId', 'STEAM_COMPAT_APP_ID']:
        if environment.get(key) not in (None, '', '235460'):
            raise ValueError('Steam environment identifies another app')
    env = dict(environment)
    env.update(STEAM_COMPAT_DATA_PATH=str(base/'compatdata'), WINEPREFIX=str(prefix),
        WINEDLLPATH=str(root/'lib/wine')+':'+str(base/'lib/wine'),
        WINEDLLOVERRIDES='d3d9=n;d3dx9_43=n;dxgi,d3d11,d3d10,d3d10core,d3d12,wined3d=;gameoverlayrenderer,gameoverlayrenderer64=',
        MGR_NATIVE_GRAPHICS_LIBRARY=str(root/'lib/wine/aarch64-unix/mgr_game_graphics.so'),
        MGR_NATIVE_SHADER_DIR=str(root/'shaders'), MGR_NATIVE_WIDTH='1600', MGR_NATIVE_HEIGHT='720',
        MGR_NATIVE_PROFILE='0', MGR_NATIVE_CLEAR_MODE='legacy', MGR_TRACE_AOT='',
        MGR_NATIVE_PROFILE_REQUEST=str(root/'profile.request'),
        MGR_NATIVE_CPU_PHASES='1',
        VK_DRIVER_FILES='/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json',
        WINEFSYNC='1', WINEESYNC='1', PROTON_NO_NTSYNC='0', PROTON_NO_D3D11='1',
        PROTON_NO_D3D10='1', PROTON_USE_XALIA='0', WINEDEBUG='-all',
        DISABLE_VK_LAYER_VALVE_steam_overlay_1='1',
        STEAM_COMPAT_SHADER_PATH=str(root/'shadercache'))
    # Acceptance route: no inherited capture, shader disassembly or GPU tracing.
    for key in list(env):
        if key.startswith(('MGR_RENDERDOC_', 'RENDERDOC_')) or key in ('LD_PRELOAD','PROTON_USE_WINED3D',
            'MESA_GPU_TRACES','MESA_GPU_TRACEFILE','TU_GPU_TRACEPOINT','IR3_SHADER_DEBUG',
            'MGR_NATIVE_FRAME_LOG','VK_INSTANCE_LAYERS','ENABLE_VULKAN_RENDERDOC_CAPTURE'):
            env.pop(key, None)
    env.pop('TU_DEBUG', None)
    env['TU_AUTOTUNE_ALGO'] = 'prefer_gmem'
    env.pop('TU_AUTOTUNE_FLAGS', None)
    env['VK_LOADER_LAYERS_DISABLE'] = 'VK_LAYER_VALVE_steam_overlay_1,VK_LAYER_VALVE_steam_fossilize_1'
    # These private controls make one-process A/B launches reproducible through
    # an already-running Steam client, which does not inherit a new SSH env.
    flags = private_path(config, root/'runtime-flags.json')
    if flags.is_file():
        values = json.loads(flags.read_text())
        if not isinstance(values, dict) or any(key not in RUNTIME_FLAGS or
                value not in (('0', '1', '2') if key == 'MGR_NATIVE_SHADOW_CLIP_POLICY' else ('0', '1'))
                for key, value in values.items()):
            raise ValueError('Invalid private native runtime flags')
        env.update(values)
    if env.get('MGR_NATIVE_ASTC') == '1':
        env['MGR_NATIVE_ASTC_CACHE'] = str(root/'textures-astc')
    else:
        env.pop('MGR_NATIVE_ASTC_CACHE', None)
    if env.get('MGR_NATIVE_TEXTURE_DUMP') == '1':
        env['MGR_NATIVE_TEXTURE_DUMP'] = str(root/'texture-sources')
    else:
        env.pop('MGR_NATIVE_TEXTURE_DUMP', None)
    return config, root, command_with_candidate(command, installed/EXE_NAME, candidate), env


def renderdoc_environment(config, logdir):
    capture_root = private_path(config, config.root/'tools/renderdoc-1.46')
    library = private_path(config, capture_root/'usr/lib64/renderdoc/librenderdoc.so')
    layer = private_path(config, capture_root/'layer/renderdoc_capture.json')
    if not library.is_file() or not layer.is_file():
        raise ValueError('Prepare the private ARM64 RenderDoc 1.46 library/layer first')
    description = json.loads(layer.read_text())['layer']
    if description['name'] != 'VK_LAYER_RENDERDOC_Capture' or Path(description['library_path']).resolve() != library.resolve():
        raise ValueError('Private RenderDoc layer does not refer to its private library')
    captures = private_path(config, logdir/'renderdoc')
    # Add our manifest without hiding Steam Runtime's platform/WSI layers.
    return dict(VK_ADD_LAYER_PATH=str(layer.parent),
                VK_INSTANCE_LAYERS='VK_LAYER_RENDERDOC_Capture',
                ENABLE_VULKAN_RENDERDOC_CAPTURE='1',
                MGR_RENDERDOC_LIBRARY=str(library),
                RENDERDOC_DEBUG_LOG_FILE=str(captures/'capture.log'),
                MGR_RENDERDOC_REQUEST=str(captures/'capture.request'),
                MGR_RENDERDOC_CAPTURE_PREFIX=str(captures/'frame'))


def execute(config, root, command, env, renderdoc=False):
    with (config.root/'run.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if existing_game_processes():
            raise ValueError('MGR already active; refusing another instance')
        if shutil.disk_usage(config.home).free < HEADROOM:
            raise ValueError('Less than 2GiB storage headroom')
        logdir = root/'logs'/('steam-'+str(time.time_ns()))
        capture_env = renderdoc_environment(config, logdir) if renderdoc else {}
        logdir.mkdir()
        if renderdoc:
            (logdir/'renderdoc').mkdir()
            env.update(capture_env)
        env.update(PROTON_LOG='1', PROTON_LOG_DIR=str(logdir),
                   MGR_NATIVE_FPS_LOG=str(logdir/'native-fps.jsonl'))
        child = subprocess.Popen(command, cwd=root/'game', env=env, start_new_session=True)
        state = dict(pgid=child.pid, logs=str(logdir), command=command,
                     renderer='native Vulkan', resolution=[1600,720], start=time.time(),
                     renderdoc=renderdoc, fps_acceptance=not renderdoc,
                     capture_request=capture_env.get('MGR_RENDERDOC_REQUEST'),
                     capture_prefix=capture_env.get('MGR_RENDERDOC_CAPTURE_PREFIX'),
                     runtime_flags={key: env.get(key) for key in RUNTIME_FLAGS})
        statefile = root/'steam-run-state.json'
        statefile.write_text(json.dumps(state, indent=2)+'\n')
        previous = {}
        def forward(sig, frame):
            del frame
            try: os.killpg(child.pid, sig)
            except ProcessLookupError: pass
        try:
            for sig in [signal.SIGINT, signal.SIGTERM, signal.SIGHUP]:
                previous[sig] = signal.signal(sig, forward)
            return child.wait()
        finally:
            for sig, handler in previous.items(): signal.signal(sig, handler)
            state.update(exit_code=child.poll(), end=time.time())
            statefile.write_text(json.dumps(state, indent=2)+'\n')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--check', action='store_true')
    p.add_argument('--renderdoc', action='store_true', help='Explicit capture run; excluded from FPS acceptance')
    p.add_argument('command', nargs=argparse.REMAINDER)
    args = p.parse_args()
    command = args.command[1:] if args.command[:1] == ['--'] else args.command
    try:
        config, root, command, env = build_plan(Path.home(), command, os.environ)
        if args.check:
            capture_env = renderdoc_environment(config, root/'logs/check-only') if args.renderdoc else {}
            print(json.dumps(dict(command=command, prefix=env['WINEPREFIX'],
                renderer=env['MGR_NATIVE_GRAPHICS_LIBRARY'], width=1600, height=720,
                renderdoc=args.renderdoc, fps_acceptance=not args.renderdoc,
                capture_environment=capture_env,
                installed_files_modified=False, nested_proton=False), indent=2))
            return 0
        return execute(config, root, command, env, renderdoc=args.renderdoc)
    except (OSError, ValueError, KeyError) as e:
        print('MGR native Steam wrapper: '+str(e), file=sys.stderr)
        return 1

if __name__ == '__main__':
    sys.exit(main())
