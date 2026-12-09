#!/usr/bin/env python3
"""Upload/run only synthetic native Vulkan tests under ~/mgr-aot/vulkan-tests.

No game process, game files, Wine, Steam or frame capture is used. Requires SSH;
preserves >=2 GiB home storage and writes no installed/system paths.
"""
import argparse
import hashlib
import io
import json
from pathlib import Path
import shlex
import subprocess
import tarfile

ROOT = Path(__file__).resolve().parents[2]
REMOTE = r'''
import hashlib,io,json,os,pathlib,shutil,subprocess,sys,tarfile
payload=sys.stdin.buffer.read(32*1024*1024+1)
if len(payload)>32*1024*1024:raise SystemExit('Synthetic test package too large')
home=pathlib.Path.home()
if shutil.disk_usage(home).free < 2*1024**3+len(payload)*3:raise SystemExit('Insufficient 2GiB headroom')
for item in pathlib.Path('/proc').iterdir():
 if not item.name.isdigit():continue
 try:comm=(item/'comm').read_text().lower()
 except (OSError,UnicodeError):continue
 if 'metal gear' in comm:raise SystemExit('MGR is active: synthetic GPU test deferred')
digest=hashlib.sha256(payload).hexdigest()
root=home/'mgr-aot/vulkan-tests'/digest[:16]
root.mkdir(parents=True,exist_ok=True)
if root.is_symlink():raise SystemExit('Unexpected test directory symlink')
with tarfile.open(fileobj=io.BytesIO(payload),mode='r:') as archive:
 for item in archive:
  relative=pathlib.PurePosixPath(item.name)
  if relative.is_absolute() or '..' in relative.parts or not item.isfile():raise SystemExit('Unsafe synthetic package entry')
  target=root/item.name
  if target.is_symlink():raise SystemExit('Unexpected output symlink')
  target.parent.mkdir(parents=True,exist_ok=True)
  if target.parent.is_symlink():raise SystemExit('Unexpected shader symlink')
  target.write_bytes(archive.extractfile(item).read())
  if target.name.startswith('mgr_vulkan_'):target.chmod(0o755)
environment=os.environ.copy()
environment['VK_DRIVER_FILES']='/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json'
environment['XDG_RUNTIME_DIR']='/run/user/1000'
binary=root/'mgr_vulkan_smoke'
run=subprocess.run([str(binary),'--device','Turnip','--all',str(root/'shaders')],
                   env=environment,capture_output=True,text=True,timeout=120)
frontend=None
alpha=None
if run.returncode==0 and (root/'mgr_vulkan_renderer_smoke').exists():
 result=subprocess.run([str(root/'mgr_vulkan_renderer_smoke'),str(root/'sm3'),'Turnip'],
                       env=environment,capture_output=True,text=True,timeout=120)
 frontend={'exit_code':result.returncode,'stdout':result.stdout,'stderr':result.stderr}
 if result.returncode==0 and (root/'sm3-alpha').exists():
  alpha_run=subprocess.run([str(root/'mgr_vulkan_renderer_smoke'),str(root/'sm3-alpha'),'Turnip','--alpha'],
                           env=environment,capture_output=True,text=True,timeout=120)
  alpha={'exit_code':alpha_run.returncode,'stdout':alpha_run.stdout,'stderr':alpha_run.stderr}
print(json.dumps({'package_sha256':digest,'binary_sha256':hashlib.sha256(binary.read_bytes()).hexdigest(),
 'directory':str(root),'exit_code':run.returncode,'stdout':run.stdout,'stderr':run.stderr,
 'frontend':frontend,
 'alpha':alpha,
 'free_bytes_after':shutil.disk_usage(home).free},indent=2))
sys.exit(run.returncode or (frontend['exit_code'] if frontend else 0) or (alpha['exit_code'] if alpha else 0))
'''

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host',default='<TARGET_USER>@<TARGET_HOST>')
    parser.add_argument('--build',type=Path,default=ROOT/'analysis/graphics-vulkan-aarch64')
    parser.add_argument('--output',type=Path,default=ROOT/'analysis/graphics-vulkan-aarch64/joyeuse-smoke.json')
    parser.add_argument('--frontend',action='store_true')
    parser.add_argument('--alpha',action='store_true',help='Also test all alpha compares (requires --frontend)')
    parser.add_argument('--sm3',type=Path,default=ROOT/'analysis/graphics-sm3-smoke')
    args=parser.parse_args()
    if args.alpha and not args.frontend:parser.error('--alpha requires --frontend')
    stream=io.BytesIO()
    paths=[(args.build/'mgr_vulkan_smoke','mgr_vulkan_smoke'),
           *((path,'shaders/'+path.name) for path in sorted((args.build/'shaders').glob('*.spv')))]
    if len(paths)!=5:parser.error('Build the AArch64 backend and all four synthetic shaders first')
    if args.frontend:
        paths += [(args.build/'mgr_vulkan_renderer_smoke','mgr_vulkan_renderer_smoke'),
                  (args.sm3/'smoke.vert.spv','sm3/smoke.vert.spv'),
                  (args.sm3/'smoke.frag.spv','sm3/smoke.frag.spv')]
    if args.alpha:
        alpha_directory=ROOT/'analysis/graphics-sm3-alpha-smoke'
        paths += [(alpha_directory/'smoke.vert.spv','sm3-alpha/smoke.vert.spv'),
                  (alpha_directory/'smoke.frag.spv','sm3-alpha/smoke.frag.spv')]
    with tarfile.open(fileobj=stream,mode='w:') as archive:
        for path,name in paths:
            if name.startswith('mgr_vulkan_'):
                stripped=args.build/(path.name+'.stripped')
                subprocess.run(['aarch64-linux-gnu-strip','--strip-debug','-o',str(stripped),str(path)],check=True)
                path=stripped
            payload=path.read_bytes();info=tarfile.TarInfo(name)
            info.size=len(payload);info.mode=0o755 if name.startswith('mgr_vulkan_') else 0o644
            archive.addfile(info,io.BytesIO(payload))
    package=stream.getvalue()
    result=subprocess.run(['ssh','-F','/dev/null','-o','BatchMode=yes','-o','ConnectTimeout=10',args.host,
                           'python3 -c '+shlex.quote(REMOTE)],input=package,capture_output=True,timeout=380)
    args.output.parent.mkdir(parents=True,exist_ok=True)
    args.output.write_bytes(result.stdout)
    print(result.stdout.decode(errors='replace'))
    if result.stderr:print(result.stderr.decode(errors='replace'))
    if result.returncode:raise SystemExit(result.returncode)
    report=json.loads(result.stdout)
    if report['package_sha256']!=hashlib.sha256(package).hexdigest():raise SystemExit('Package identity mismatch')

if __name__=='__main__':main()
