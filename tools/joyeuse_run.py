#!/usr/bin/env python3
"""Run the home-contained AArch64 CPU candidate using installed ARM64 Proton.

Does not edit the installed game, Proton, Steam settings, or the original prefix.
"""
import argparse
import fcntl
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--timeout',type=int,default=900)
p.add_argument('--prepare-only',action='store_true')
p.add_argument('--debug',action='store_true')
a=p.parse_args()
home=Path.home();root=home/'mgr-aot';root.mkdir(exist_ok=True)
lock=(root/'run.lock').open('w');fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
if shutil.disk_usage(home).free < 2*1024**3:sys.exit('Less than 2 GiB storage free; launch refused')
for process in Path('/proc').iterdir():
 if not process.name.isdigit() or int(process.name)==os.getpid():continue
 try:
  comm=(process/'comm').read_text().strip().lower()
  command=(process/'cmdline').read_bytes().replace(b'\0',b' ').decode(errors='replace')
 except (FileNotFoundError,PermissionError,ProcessLookupError):continue
 if 'metal gear' in comm or (comm not in ('ssh','sshd','bash','sh','python3','python') and 'METAL GEAR RISING REVENGEANCE.exe' in command):
  sys.exit(f'Existing game process {process.name}; refusing a second copy')
steam=home/'.local/share/Steam';game=steam/'steamapps/common/METAL GEAR RISING REVENGEANCE'
proton=steam/'steamapps/common/Proton 11.0 (ARM64)'
prefix=root/'compatdata/pfx'
if not prefix.exists():sys.exit('Prepare a private copy of the installed game prefix first')
if not (root/'lib/wine/aarch64-unix/mgr_wine_game.so').exists():sys.exit('CPU library absent')
shutil.copy2(root/'bin/mgr_wow64_game_aot.dll',prefix/'drive_c/windows/system32/mgr_wow64_game_aot.dll')
registry=prefix/'system.reg';data=registry.read_text()
key=r'[Software\\Microsoft\\Wow64\\x86]'
start=data.index(key);end=data.find('\n[',start+1);end=len(data) if end<0 else end
block=re.sub(r'@="[^"]*"','@="mgr_wow64_game_aot.dll"',data[start:end])
registry.write_text(data[:start]+block+data[end:])
localgame=root/'game';localgame.mkdir(exist_ok=True)
name='METAL GEAR RISING REVENGEANCE.exe'
if not (localgame/name).exists():shutil.copy2(game/name,localgame/name)
for item in ('GameData','steam_api.dll','steam_appid.txt'):
 target=localgame/item
 if not target.exists():target.symlink_to(game/item)
if a.prepare_only:
 print('Home-only CPU candidate prepared; free GiB',round(shutil.disk_usage(home).free/1024**3,2));sys.exit(0)
env=os.environ.copy()
for process in Path('/proc').iterdir():
 if not process.name.isdigit():continue
 try:
  if (process/'comm').read_text().strip()!='steam':continue
  entries=(process/'environ').read_bytes().split(b'\0')
  inherited=dict(item.decode(errors='replace').split('=',1) for item in entries if b'=' in item)
  for key in ('DISPLAY','WAYLAND_DISPLAY','XAUTHORITY','XDG_RUNTIME_DIR','DBUS_SESSION_BUS_ADDRESS','PULSE_SERVER'):
   if key in inherited:env[key]=inherited[key]
  break
 except (FileNotFoundError,PermissionError,ProcessLookupError):continue
# Gamescope exposes the game Xwayland server separately from the Steam UI.
env['DISPLAY']=env.get('STEAM_GAME_DISPLAY_0',':1')
env.update({'STEAM_COMPAT_DATA_PATH':str(root/'compatdata'),'STEAM_COMPAT_CLIENT_INSTALL_PATH':str(steam),
 'SteamAppId':'235460','SteamGameId':'235460','STEAM_COMPAT_APP_ID':'235460',
 'WINEDLLPATH':str(root/'lib/wine'),'PROTON_LOG':'1','PROTON_LOG_DIR':str(root/'logs'),
 'DXVK_LOG_PATH':str(root/'logs'),'WINEDEBUG':'+loaddll' if a.debug else '-all',
 'MGR_TRACE_AOT':'1' if a.debug else '', 'WINEFSYNC':'0','WINEESYNC':'0','PROTON_NO_NTSYNC':'1'})
# Inherited Steam overlay preload can be x86; Proton handles its own overlay.
env.pop('LD_PRELOAD',None)
log=root/'logs'/'game.log';log.parent.mkdir(exist_ok=True)
print('Starting one CPU-port candidate; log',log,flush=True)
try:
 with log.open('w') as output:
  try:result=subprocess.run([str(proton/'proton'),'run',str(localgame/name)],cwd=localgame,env=env,stdout=output,stderr=subprocess.STDOUT,timeout=a.timeout)
  except subprocess.TimeoutExpired:raise SystemExit('Execution timeout; stopping only this private prefix')
 print('Game runner exit',result.returncode,'free GiB',round(shutil.disk_usage(home).free/1024**3,2),flush=True)
 sys.exit(result.returncode)
finally:
 cleanup=env.copy();cleanup['WINEPREFIX']=str(prefix)
 subprocess.run([str(proton/'files/bin-arm64/wineserver'),'-k'],env=cleanup,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=15)
