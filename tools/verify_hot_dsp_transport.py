#!/usr/bin/env python3
"""Exercise actual ARM64 VEH and FEX pre/post executable notification lifecycle."""
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import pefile

ROOT = Path(__file__).resolve().parents[1]
os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])
exe = ROOT / 'METAL GEAR RISING REVENGEANCE/METAL GEAR RISING REVENGEANCE.exe'
with exe.open('rb') as source:
    assert hashlib.file_digest(source, 'sha256').hexdigest() == '7174741f46ab4c222304b0f1b9291a2281d53368016347e65d2ea404ff07ad34'
prologue = pefile.PE(str(exe), fast_load=True).get_data(0x0141ad60 - 0x400000, 21)
with tempfile.TemporaryDirectory(prefix='mgr-hot-dsp-') as name:
    work = Path(name)
    (work / 'forward_bind.h').write_text('extern void *ptr_BTCpuFlushInstructionCache2;\nextern void *ptr_BTCpuNotifyMemoryProtect;\nstatic Status bind_backend(Handle module) { (void)module; return 0; }\n')
    (work / 'hot_dsp_fixture_prologue.h').write_text('static const unsigned char fixture_prologue[]={' + ','.join(map(str, prologue)) + '};\n')
    binary = work / 'smoke'
    subprocess.run(['clang', '--target=aarch64-linux-gnu', '--sysroot=/usr/aarch64-linux-gnu', '-fuse-ld=lld', '-static', '-std=c11', '-O1', '-fdeclspec', '-Wno-ignored-attributes', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-I', str(work), '-I', str(ROOT/'runtime/arm64'), str(ROOT/'runtime/arm64/hot_dsp_transport_smoke.c'), '-o', str(binary)], check=True)
    subprocess.run(['qemu-aarch64-static', str(binary)], check=True)
