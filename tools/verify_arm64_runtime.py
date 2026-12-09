#!/usr/bin/env python3
"""Check runtime semantics on native and AArch64/QEMU targets."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[1]
os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])
os.nice(15)
with tempfile.TemporaryDirectory(prefix='mgr-runtime-') as directory:
    for target in ('x86_64-linux-gnu','aarch64-linux-gnu'):
        abi=Path(directory)/(target+'.ll')
        abi.write_text('target triple = "'+target+'"\n'+'''%Result = type { [10 x i8] }
declare void @__remill_undefined_f80(ptr sret(%Result) align 1)
define void @mgr_test_undefined_f80(ptr %storage) {
  call void @__remill_undefined_f80(ptr sret(%Result) align 1 %storage)
  ret void
}
''')
        command=['clang++','--target='+target,'-std=c++17','-O1','-DADDRESS_SIZE_BITS=32','-isystem',ROOT/'third_party/remill/include']
        if target.startswith('aarch64'): command+=['--sysroot=/usr/aarch64-linux-gnu','-static','-fuse-ld=lld']
        command += [ROOT/'runtime/arm64'/name for name in ('guest_memory.cpp','pe_image.cpp','win32_bootstrap.cpp','win32_files.cpp','win32_sync.cpp','runtime.cpp','runtime_smoke.cpp')]
        command.append(abi)
        binary=Path(directory)/target
        subprocess.run([*map(str,command),'-pthread','-lm','-o',str(binary)],check=True)
        run=[str(binary)]
        if target.startswith('aarch64'): run.insert(0,'qemu-aarch64-static')
        subprocess.run(run,check=True)
