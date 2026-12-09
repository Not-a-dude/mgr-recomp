#!/usr/bin/env python3
"""Verify real-thread accessors against synthetic TEB32, native and AArch64."""
import argparse
import csv
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
from lift_arm64_batches import ROOT,PINNED,digest

def audit_iat(exe):
    if digest(exe)!=PINNED: raise ValueError('Expected pinned user-supplied game PE')
    data=exe.read_bytes();nt=struct.unpack_from('<I',data,60)[0];opt=nt+24
    section=opt+struct.unpack_from('<H',data,nt+20)[0];count=struct.unpack_from('<H',data,nt+6)[0]
    def offset(rva):
        for i in range(count):
            _,va,size,raw=struct.unpack_from('<IIII',data,section+40*i+8)
            if va<=rva<va+size:return raw+rva-va
        raise ValueError('Unmapped RVA')
    directory=struct.unpack_from('<I',data,opt+104)[0];found={}
    for entry in range(1024):
        lookup,_,_,name,iat=struct.unpack_from('<IIIII',data,offset(directory+entry*20))
        if not name:break
        for index in range(65536):
            value=struct.unpack_from('<I',data,offset(lookup+index*4))[0]
            if not value:break
            if value>>31:continue
            start=offset(value)+2;name=data[start:data.index(0,start)].decode()
            found[name]=0x400000+iat+index*4
    assert {name:found[name] for name in ('GetLastError','SetLastError','TlsGetValue')}=={
        'GetLastError':0x15fd1e8,'SetLastError':0x15fd10c,'TlsGetValue':0x15fd030}

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--host-only',action='store_true')
    p.add_argument('--exe',type=Path,default=ROOT/'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe')
    a=p.parse_args();os.sched_setaffinity(0,{0,1}&os.sched_getaffinity(0))
    if os.getpriority(os.PRIO_PROCESS,0)<15:os.setpriority(os.PRIO_PROCESS,0,15)
    if shutil.which('ionice'):subprocess.run(['ionice','-c','3','-p',str(os.getpid())],check=True)
    audit_iat(a.exe);print('Pinned original game IAT addresses verified',flush=True)
    qemu=shutil.which('qemu-aarch64-static') or shutil.which('qemu-aarch64')
    if not a.host_only and not qemu:p.error('QEMU required')
    with tempfile.TemporaryDirectory(prefix='mgr-thread-fastpath-') as temporary:
        targets=[('native',[],[])]
        if not a.host_only:targets.append(('aarch64',['--target=aarch64-linux-gnu','--sysroot=/usr/aarch64-linux-gnu','-fuse-ld=lld','-static'],[qemu]))
        for name,flags,runner in targets:
            binary=Path(temporary)/name
            subprocess.run(['clang++',*flags,'-std=c++17','-O1','-Wall','-Wextra','-Werror','-DADDRESS_SIZE_BITS=32','-isystem',str(ROOT/'third_party/remill/include'),*[str(ROOT/'runtime/arm64'/file) for file in ('wine_thread_fastpath.cpp','wine_thread_fastpath_smoke.cpp','guest_memory.cpp')],'-o',str(binary)],check=True)
            subprocess.run([*runner,str(binary)],check=True)
            print(f'{name} thread fastpath passed',flush=True)

if __name__=='__main__':main()
