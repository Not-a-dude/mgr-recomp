#!/usr/bin/env python3
"""Check portable WOW64 ABI against Wine headers and execute native/AArch64 tests."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[1]

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host-only',action='store_true')
    parser.add_argument('--wine-include',type=Path,default=Path('/usr/include/wine/windows'))
    args=parser.parse_args()
    cpus={0,1}&os.sched_getaffinity(0)
    if not cpus: parser.error('CPU cores 0 and 1 unavailable')
    os.sched_setaffinity(0,cpus)
    if os.getpriority(os.PRIO_PROCESS,0)<15: os.setpriority(os.PRIO_PROCESS,0,15)
    if shutil.which('ionice'): subprocess.run(['ionice','-c','3','-p',str(os.getpid())],check=True)
    qemu=shutil.which('qemu-aarch64-static') or shutil.which('qemu-aarch64')
    if not args.host_only and not qemu: parser.error('AArch64 verification requires QEMU')
    with tempfile.TemporaryDirectory(prefix='mgr-wow64-') as directory:
        build=Path(directory)
        if not (args.wine_include/'winnt.h').is_file(): parser.error('Wine winnt.h required for ABI comparison')
        abi=build/'wine-layout.cpp'
        fields=('ContextFlags','Dr0','Dr1','Dr2','Dr3','Dr6','Dr7','FloatSave','SegGs','SegFs','SegEs','SegDs','Edi','Esi','Ebx','Edx','Ecx','Eax','Ebp','Eip','SegCs','EFlags','Esp','SegSs','ExtendedRegisters')
        abi.write_text('#include <windef.h>\n#include <winnt.h>\n#include "wow64_context.h"\nusing namespace mgr::arm64;\n'
          'static_assert(sizeof(WOW64_CONTEXT)==sizeof(Wow64Context));\n'
          'static_assert(sizeof(WOW64_FLOATING_SAVE_AREA)==sizeof(Wow64FloatingSaveArea));\n'+
          '\n'.join(f'static_assert(offsetof(WOW64_CONTEXT,{f})==offsetof(Wow64Context,{f}));' for f in fields)+'\n'+
          '\n'.join(f'static_assert(offsetof(WOW64_FLOATING_SAVE_AREA,{f})==offsetof(Wow64FloatingSaveArea,{f}));' for f in ('ControlWord','StatusWord','TagWord','ErrorOffset','ErrorSelector','DataOffset','DataSelector','RegisterArea','Cr0NpxState')))
        subprocess.run(['clang++','-std=c++17','-I',str(args.wine_include),'-I',str(ROOT/'runtime/arm64'),'-c',str(abi),'-o',str(build/'wine-layout.o')],check=True)
        print('All WOW64_CONTEXT field offsets match installed Wine headers',flush=True)
        targets=[('native',[],[])]
        if not args.host_only: targets.append(('aarch64',['--target=aarch64-linux-gnu','--sysroot=/usr/aarch64-linux-gnu','-fuse-ld=lld','-static'],[qemu]))
        for name,flags,runner in targets:
            binary=build/name
            subprocess.run(['clang++',*flags,'-std=c++17','-O1','-Wall','-Wextra','-Werror','-DADDRESS_SIZE_BITS=32','-isystem',str(ROOT/'third_party/remill/include'),str(ROOT/'runtime/arm64/wow64_context.cpp'),str(ROOT/'runtime/arm64/wow64_context_smoke.cpp'),'-o',str(binary)],check=True)
            subprocess.run([*runner,str(binary)],check=True)
            print(f'{name} WOW64 context verification passed',flush=True)

if __name__=='__main__': main()
