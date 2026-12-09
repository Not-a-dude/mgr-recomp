#!/usr/bin/env python3
"""Stage local user-generated native runtime only under Joyeuse ~/mgr-aot."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import shlex
import subprocess
import tarfile

ROOT=Path(__file__).resolve().parents[1]
REMOTE=r'''
import hashlib,json,pathlib,shutil,sys,tarfile
home=pathlib.Path.home();root=home/'mgr-aot/native-vulkan'
if shutil.disk_usage(home).free < 3*1024**3:raise SystemExit('Insufficient headroom for native runtime')
for item in pathlib.Path('/proc').iterdir():
 if not item.name.isdigit():continue
 try:c=(item/'comm').read_text().lower()
 except OSError:continue
 if 'metal gear' in c:raise SystemExit('Stop existing MGR before deploying')
root.mkdir(parents=True,exist_ok=True)
with tarfile.open(fileobj=sys.stdin.buffer,mode='r|') as archive:
 for member in archive:
  name=pathlib.PurePosixPath(member.name)
  if name.is_absolute() or '..' in name.parts or not member.isfile():raise SystemExit('Unsafe deployment path')
  target=root/member.name;target.parent.mkdir(parents=True,exist_ok=True)
  if target.is_symlink():raise SystemExit('Unexpected staged file symlink')
  temporary=target.with_name(target.name+'.pending')
  with temporary.open('wb') as output:shutil.copyfileobj(archive.extractfile(member),output)
  temporary.chmod(member.mode);temporary.replace(target)
source=home/'.local/share/Steam/steamapps/common/METAL GEAR RISING REVENGEANCE'
game=root/'game';game.mkdir(exist_ok=True);exe=source/'METAL GEAR RISING REVENGEANCE.exe'
if hashlib.sha256(exe.read_bytes()).hexdigest()!='7174741f46ab4c222304b0f1b9291a2281d53368016347e65d2ea404ff07ad34':raise SystemExit('Unsupported installed EXE')
destination=game/exe.name
if not destination.exists():shutil.copy2(exe,destination)
for name in ['GameData','steam_api.dll','steam_appid.txt']:
 path=game/name
 if not path.exists() and not path.is_symlink() and (source/name).exists():path.symlink_to(source/name)
bridge=root/'bin/mgr_wow64_game_aot.dll'
if bridge.exists():
 destination=home/'mgr-aot/compatdata/pfx/drive_c/windows/system32/mgr_wow64_game_aot.dll'
 backup=destination.with_name(destination.name+'.before-native-vulkan')
 if destination.exists() and not backup.exists():shutil.copy2(destination,backup)
 shutil.copy2(bridge,destination)
# Seed the isolated graphics profile once from the user's current installation.
# Omitting this makes the game pick its default internal 1280x720 canvas even
# when the facade's backbuffer has the explicitly requested larger dimensions.
settings=pathlib.Path('drive_c/users/steamuser/Documents/MGR/SaveData/GraphicOption')
original=home/'.local/share/Steam/steamapps/compatdata/235460/pfx'/settings
private=home/'mgr-aot/compatdata/pfx'/settings
if not private.resolve().is_relative_to((home/'mgr-aot').resolve()):raise SystemExit('Private graphics profile escapes experiment root')
if original.is_file() and not private.exists():
 private.parent.mkdir(parents=True,exist_ok=True);shutil.copy2(original,private)
print(json.dumps({'root':str(root),'free_bytes':shutil.disk_usage(home).free},indent=2))
'''
def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--aot',action='store_true')
    p.add_argument('--cpu-library',type=Path)
    p.add_argument('--cpu-bridge',type=Path)
    p.add_argument('--stage',type=Path,default=ROOT/'analysis/graphics-game-runtime',
                   help='Exact locally prepared graphics stage to deploy')
    a=p.parse_args()
    if bool(a.cpu_library) != bool(a.cpu_bridge):
        p.error('--cpu-library and --cpu-bridge must be supplied together')
    if a.aot and a.cpu_library:
        p.error('Select --aot or an explicit CPU candidate pair')
    stage=a.stage.resolve()
    receipt=json.loads((stage/'stage-receipt.json').read_text())
    if hashlib.sha256((stage/'shaders/manifest.json').read_bytes()).hexdigest()!=receipt['shader_manifest_sha256']:
        raise SystemExit('Shader manifest differs from staging receipt; run prepare_game_graphics.py')
    for name,digest in receipt['bridge_files'].items():
        if hashlib.sha256((stage/name).read_bytes()).hexdigest()!=digest:
            raise SystemExit('Staged runtime differs from receipt; run prepare_game_graphics.py')
    print(json.dumps({'deploy_shader_features':{key:receipt[key] for key in
          ['canonical_shaders','uniform_texture_variants','ubo_def_variants','uniform_fp32_preserve_variants']}},indent=2),flush=True)
    paths=[(stage/'d3d9.dll','game/d3d9.dll'),(stage/'d3dx9_43.dll','game/d3dx9_43.dll'),
           (ROOT/'analysis/graphics-game-d3d9/mgr-d3d9-probe.exe','game/mgr-d3d9-probe.exe'),
           (ROOT/'tools/native_game_run.py','run.py'),
           (stage/'stage-receipt.json','deployment-receipt.json')]
    stripped=stage/'mgr_game_graphics.stripped.so'
    subprocess.run(['aarch64-linux-gnu-strip','--strip-debug','-o',str(stripped),str(stage/'mgr_game_graphics.so')],check=True)
    paths.append((stripped,'lib/wine/aarch64-unix/mgr_game_graphics.so'))
    if a.aot:
        paths.append((ROOT/'analysis/arm64-wine-native-vulkan/mgr_wine_aot.so','lib/wine/aarch64-unix/mgr_wine_game.so'))
        paths.append((ROOT/'analysis/arm64-wine-native-vulkan/bridge/mgr_wow64_game_aot.dll','bin/mgr_wow64_game_aot.dll'))
    elif a.cpu_library:
        cpu_library, cpu_bridge = a.cpu_library.resolve(), a.cpu_bridge.resolve()
        if not cpu_library.is_file() or not cpu_bridge.is_file():
            p.error('Explicit CPU candidate files must exist')
        def digest_file(path):
            with path.open('rb') as source:
                return hashlib.file_digest(source,'sha256').hexdigest()
        print(json.dumps({'cpu_candidate': {
            'library_sha256':digest_file(cpu_library),
            'bridge_sha256':digest_file(cpu_bridge)}},indent=2),flush=True)
        paths.append((cpu_library,'lib/wine/aarch64-unix/mgr_wine_game.so'))
        paths.append((cpu_bridge,'bin/mgr_wow64_game_aot.dll'))
    paths.extend((path,'shaders/'+path.name) for path in sorted((stage/'shaders').iterdir()) if path.is_file())
    command=['ssh','-F','/dev/null','-o','BatchMode=yes','-o','ConnectTimeout=10','<TARGET_USER>@<TARGET_HOST>','python3 -c '+shlex.quote(REMOTE)]
    process=subprocess.Popen(command,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    try:
        with tarfile.open(fileobj=process.stdin,mode='w|') as archive:
            for path,name in paths:
                info=tarfile.TarInfo(name);info.size=path.stat().st_size;info.mode=0o755 if name.endswith(('.py','.exe')) else 0o644
                with path.open('rb') as source:archive.addfile(info,source)
        process.stdin.close();process.stdin=None
        output,error=process.communicate(timeout=120)
        print(output.decode());print(error.decode());raise SystemExit(process.returncode)
    except BaseException:process.kill();raise
if __name__=='__main__':main()
