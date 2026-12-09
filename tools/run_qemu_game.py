#!/usr/bin/env python3
"""Launch the local ARM64 AOT/Wine/DXVK candidate in its isolated development prefix."""
import argparse
import os
from pathlib import Path
import subprocess

ROOT=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--timeout',type=int,default=120)
p.add_argument('--fex-only',action='store_true',help='diagnostic control with the unmodified CPU backend')
a=p.parse_args()
root=ROOT/'analysis/arm64-game-run'
files=ROOT/'analysis/arm64-proton/runtime/proton-cachyos-11.0-20261005-slr-arm64/files'
graphics=ROOT/'analysis/arm64-graphics/sysroot'
probe=ROOT/'analysis/arm64-proton/probe'
env=os.environ.copy()
env.update({'HOME':str(ROOT/'analysis/arm64-proton/steam-isolated-home'),
 'WINEPREFIX':str(root/'prefix'),'WINELOADER':str(probe/'run-wine'),'WINESERVER':str(probe/'run-wineserver'),
 'MGR_ARM64_SYSROOT':str(graphics),'MGR_A64_LIBRARY_PATH':str(graphics/'usr/lib/aarch64-linux-gnu'),
 'QEMU_LD_PREFIX':str(graphics),'QEMU_CPU':'cortex-a76','WINELOADERNOEXEC':'1',
 'PROTON_NO_NTSYNC':'1','WINEFSYNC':'0','WINEESYNC':'0',
 'VK_DRIVER_FILES':str(graphics/'usr/share/vulkan/icd.d/lvp_icd.json'),
 'VK_ICD_FILENAMES':str(graphics/'usr/share/vulkan/icd.d/lvp_icd.json'),
 'VK_INSTANCE_LAYERS':'','LP_NUM_THREADS':'1','MESA_SHADER_CACHE_DIR':str(root/'mesa-cache'),
 'DXVK_LOG_PATH':str(root),'DXVK_LOG_LEVEL':'info',
 'SteamAppId':'235460','SteamGameId':'235460','WINEDEBUG':os.environ.get('MGR_WINEDEBUG','+loaddll'),'DXVK_HUD':'devinfo,fps','WINEDLLOVERRIDES':'d3d9=n;winemenubuilder.exe=d;mscoree,mshtml=;winedbg.exe=d'})
env.pop('LD_PRELOAD',None);env.pop('LD_LIBRARY_PATH',None)
# Child ARM64 execs through binfmt must receive the same ARM64 library path.
env['QEMU_SET_ENV']='LD_LIBRARY_PATH='+env['MGR_A64_LIBRARY_PATH']
os.sched_setaffinity(0,sorted(os.sched_getaffinity(0))[:2]);os.nice(15)
registry=root/'prefix/system.reg'
original_registry=registry.read_text()
if a.fex_only:
 registry.write_text(original_registry.replace('@="mgr_wow64_game_aot.dll"','@="libwow64fex.dll"'))
log=root/('game-fex-control.log' if a.fex_only else 'game.log')
try:
 with log.open('w') as output:
  try:result=subprocess.run([str(probe/'run-wine'),'./METAL GEAR RISING REVENGEANCE.exe'],cwd=root/'game',env=env,stdout=output,stderr=subprocess.STDOUT,timeout=a.timeout)
  except subprocess.TimeoutExpired:
   print(f'Game execution reached {a.timeout}s; log: {log}')
   raise SystemExit(124)
 print(f'Wine exited {result.returncode}; log: {log}')
 raise SystemExit(result.returncode)
finally:
 subprocess.run([str(probe/'run-wineserver'),'-k'],env=env,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=15)
 if a.fex_only:
  current=registry.read_text()
  registry.write_text(current.replace('@="libwow64fex.dll"','@="mgr_wow64_game_aot.dll"'))

