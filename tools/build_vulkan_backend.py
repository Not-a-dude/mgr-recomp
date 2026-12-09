#!/usr/bin/env python3
"""Build native Vulkan backend and synthetic shaders; never launches the game.

--cross builds AArch64 Linux with the installed cross GCC. The binary loads the
target's existing Vulkan loader dynamically; no driver files are bundled.
"""
import argparse
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cross', action='store_true')
    parser.add_argument('--without-frontend', action='store_true')
    parser.add_argument('--game', action='store_true',help='Build native Wine game graphics Unix library')
    parser.add_argument('--low-memory', action='store_true',help='Keep O2; use minimal GCC debug info and more frequent compiler garbage collection')
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    affinity = sorted(os.sched_getaffinity(0))[:2]
    os.sched_setaffinity(0, affinity)
    os.nice(max(0, 15-os.getpriority(os.PRIO_PROCESS,0)))
    output = (args.output or ROOT/'analysis'/('graphics-vulkan-aarch64' if args.cross else 'graphics-vulkan-host')).resolve()
    output.mkdir(parents=True, exist_ok=True)
    def run(*command):
        subprocess.run([str(x) for x in command], check=True, cwd=ROOT)
    # A dedicated include root avoids adding host libc headers to cross builds.
    includes = output/'include'
    includes.mkdir(exist_ok=True)
    for name in ('vulkan','vk_video','X11','nlohmann'):
        target=includes/name
        if not target.exists(): target.symlink_to(Path('/usr/include')/name, target_is_directory=True)
    configure=['cmake','-G','Ninja','-S',ROOT/'runtime/vulkan','-B',output,
               '-DCMAKE_BUILD_TYPE=RelWithDebInfo',f'-DMGR_VULKAN_HEADERS={includes}',
               '-DMGR_BUILD_FRONTEND='+('OFF' if args.without_frontend else 'ON'),
               '-DMGR_BUILD_GAME_BRIDGE='+('ON' if args.game else 'OFF')]
    configure += ['-DMGR_LOW_MEMORY_BUILD='+('ON' if args.low_memory else 'OFF')]
    if args.cross:
        configure += ['-DCMAKE_SYSTEM_NAME=Linux','-DCMAKE_SYSTEM_PROCESSOR=aarch64',
                      '-DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++',
                      '-DCMAKE_EXE_LINKER_FLAGS=-static-libstdc++ -static-libgcc']
    run(*configure)
    run('cmake','--build',output,'--parallel','1')
    shaders=output/'shaders';shaders.mkdir(exist_ok=True)
    for name in ('fullscreen.vert','fill.frag','input.frag','input16.frag'):
        path=shaders/(name+'.spv')
        run('glslangValidator','-V','--target-env','vulkan1.3',ROOT/'tools/vulkan'/name,'-o',path)
        run('spirv-val','--target-env','vulkan1.3',path)
    print(output/'mgr_vulkan_smoke')
    print('Build only; run synthetic verification separately. No game execution.')

if __name__=='__main__':main()
