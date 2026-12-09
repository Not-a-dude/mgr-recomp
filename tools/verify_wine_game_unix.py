#!/usr/bin/env python3
"""Load the locally generated AArch64 game Unix library and execute real lifted leaves."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--library',type=Path,default=ROOT/'analysis/arm64-wine-game/mgr_wine_aot.so')
p.add_argument('--direct',action='store_true',help='run directly on an AArch64 host')
a=p.parse_args()
os.sched_setaffinity(0,sorted(os.sched_getaffinity(0))[:2]);os.nice(15)
with tempfile.TemporaryDirectory(prefix='mgr-unix-game-') as temp:
    binary=Path(temp)/'smoke'
    command=['clang++','--target=aarch64-linux-gnu','--sysroot=/usr/aarch64-linux-gnu','-fuse-ld=lld','-std=c++17','-O1',ROOT/'runtime/arm64/wine_game_unix_smoke.cpp','-ldl','-o',binary]
    subprocess.run(list(map(str,command)),check=True)
    command=[str(binary),str(a.library.resolve())]
    if not a.direct:command[:0]=['qemu-aarch64-static','-L','/usr/aarch64-linux-gnu']
    subprocess.run(command,check=True)
