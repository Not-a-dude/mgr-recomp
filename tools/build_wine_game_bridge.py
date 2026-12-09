#!/usr/bin/env python3
"""Build the experimental ARM64 Wine/FEX game AOT CPU wrapper, without launch/install."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

import pefile

ROOT=Path(__file__).resolve().parents[1]


def sha256(path):
    with path.open('rb') as source:
        return hashlib.file_digest(source,'sha256').hexdigest()


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--files',type=Path,default=ROOT/'analysis/arm64-proton/runtime/proton-cachyos-11.0-20261005-slr-arm64/files')
    parser.add_argument('--library',type=Path,default=ROOT/'analysis/arm64-wine-game/mgr_wine_aot.so')
    parser.add_argument('--backend',type=Path,help='Explicit captured active FEX DLL for the export ABI')
    parser.add_argument('--output',type=Path,default=ROOT/'analysis/arm64-wine-game/bridge')
    args=parser.parse_args()
    game=ROOT/'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe'
    if sha256(game)!='7174741f46ab4c222304b0f1b9291a2281d53368016347e65d2ea404ff07ad34':
        parser.error('Unsupported user-supplied game input')
    cpus={0,1}&os.sched_getaffinity(0)
    if not cpus: parser.error('CPU 0/1 unavailable')
    os.sched_setaffinity(0,cpus)
    if os.getpriority(os.PRIO_PROCESS,0)<15: os.setpriority(os.PRIO_PROCESS,0,15)
    if shutil.which('ionice'):subprocess.run(['ionice','-c','3','-p',str(os.getpid())],check=True)
    out=args.output.resolve();out.mkdir(parents=True,exist_ok=True)
    backend=args.backend.resolve() if args.backend else args.files.resolve()/'lib/wine/aarch64-windows/libwow64fex.dll'
    pe=pefile.PE(str(backend))
    names=[symbol.name.decode() for symbol in pe.DIRECTORY_ENTRY_EXPORT.symbols]
    (out/'bridge.def').write_text('LIBRARY mgr_wow64_game_aot\nEXPORTS\n'+'\n'.join(names)+'\n')
    header='';assembly=''
    # Forward thread initialization/simulation unchanged. Eager INT3 seeds at
    # worker entry points previously stalled the intro-to-title transition.
    for name in names:
        if name=='BTCpuProcessInit':continue
        header+=f'extern void *ptr_{name};\n'
        assembly+=(f'.text\n.p2align 2\n.globl {name}\n{name}:\n'
                   f' adrp x16, ptr_{name}\n ldr x16, [x16, :lo12:ptr_{name}]\n br x16\n'
                   f'.data\n.p2align 3\n.globl ptr_{name}\nptr_{name}:\n .quad 0\n')
    header+='static Status bind_backend(Handle module) {\n Status status;\n'
    for name in names:
        if name=='BTCpuProcessInit':continue
        header+=(f' {{ char text[]="{name}"; Ansi name={{sizeof(text)-1,sizeof(text),text}}; '
                 f'if((status=LdrGetProcedureAddress(module,&name,0,&ptr_{name}))<0) '
                 f'{{ log_event("[MGR AOT] FEX export {name} missing ",(uint32_t)status); return status; }} }}\n')
    header+='return 0;\n}\n'
    (out/'forward_bind.h').write_text(header);(out/'forward.s').write_text(assembly)
    imports=('LdrLoadDll','LdrGetProcedureAddress','RtlGetCurrentPeb','RtlAddVectoredExceptionHandler',
             'RtlWow64GetThreadContext','RtlWow64SetThreadContext','NtProtectVirtualMemory',
             'NtFlushInstructionCache','NtQueryVirtualMemory','NtWriteFile','RtlAcquireSRWLockExclusive',
             'RtlReleaseSRWLockExclusive','NtTerminateProcess','NtAllocateVirtualMemory',
             'RtlQueryEnvironmentVariable_U')
    (out/'ntdll.def').write_text('LIBRARY ntdll.dll\nEXPORTS\n'+'\n'.join(imports)+'\n')
    def run(*command):subprocess.run([str(x) for x in command],check=True)
    run('llvm-dlltool','-m','arm64','-d',out/'ntdll.def','-l',out/'ntdll.lib')
    run('clang','--target=aarch64-windows-msvc','-c',out/'forward.s','-o',out/'forward.obj')
    source=ROOT/'runtime/arm64/wine_game_bridge.c'
    run('clang','--target=aarch64-windows-msvc','-O1','-ffreestanding','-funwind-tables',
        '-fno-stack-protector','-Wall','-Wextra','-Werror','-I',out,'-I',ROOT/'runtime/arm64',
        '-c',source,'-o',out/'bridge.obj')
    run('lld-link','/dll','/entry:DllMain','/nodefaultlib',f'/def:{out / "bridge.def"}',
        f'/out:{out / "mgr_wow64_game_aot.dll"}',out/'bridge.obj',out/'forward.obj',out/'ntdll.lib')
    paths=[source,ROOT/'runtime/arm64/hot_dsp_gate.h',ROOT/'runtime/arm64/wine_unix_probe.h',
           Path(__file__).resolve(),game,backend,args.library.resolve(),out/'mgr_wow64_game_aot.dll']
    (out/'provenance.json').write_text(json.dumps({str(p):sha256(p) for p in paths},indent=2)+'\n')
    print(out/'mgr_wow64_game_aot.dll')
    print('Install only into an isolated generated game runtime: native system32 CPU wrapper,')
    print('x86 backend registry value mgr_wow64_game_aot.dll, Unix library aarch64-unix/mgr_wine_game.so.')
    print('Build only: no installation, prefix edits or game launch performed.')


if __name__=='__main__':main()
