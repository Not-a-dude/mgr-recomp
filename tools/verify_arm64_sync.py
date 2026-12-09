#!/usr/bin/env python3
"""Build and run Win32 event/semaphore checks natively and on AArch64/QEMU."""

import argparse
import os
import shutil
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory


ROOT = Path(__file__).resolve().parents[1]


def run(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, timeout=45).stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aarch64-sysroot", type=Path, default=Path("/usr/aarch64-linux-gnu"))
    parser.add_argument("--host-only", action="store_true")
    args = parser.parse_args()
    allowed = os.sched_getaffinity(0) & {0, 1}
    if not allowed:
        parser.error("CPU cores 0 and 1 are unavailable")
    os.sched_setaffinity(0, allowed)
    if os.getpriority(os.PRIO_PROCESS, 0) < 15:
        os.setpriority(os.PRIO_PROCESS, 0, 15)
    if shutil.which("ionice"):
        subprocess.run(["ionice", "-c", "3", "-p", str(os.getpid())], check=True)
    qemu = shutil.which("qemu-aarch64") or shutil.which("qemu-aarch64-static")
    if not args.host_only and (not qemu or not args.aarch64_sysroot.is_dir()):
        parser.error("AArch64 verification requires QEMU and a cross sysroot")
    targets = [("native", [], [])]
    if not args.host_only:
        targets.append(("aarch64", ["--target=aarch64-linux-gnu",
                        f"--sysroot={args.aarch64_sysroot.resolve()}",
                        "-static", "-fuse-ld=lld"], [qemu]))
    with TemporaryDirectory(prefix="mgr-sync-") as temporary:
        reference = None
        for target, flags, runner in targets:
            binary = Path(temporary) / f"sync-smoke-{target}"
            sources = [ROOT / "runtime/arm64" / name for name in
                       ("sync_smoke.cpp", "guest_memory.cpp", "win32_sync.cpp")]
            run("clang++", *flags, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                *sources, "-pthread", "-o", binary)
            output = run(*runner, binary)
            if reference is None:
                reference = output
            elif output != reference:
                raise SystemExit("Native and AArch64 synchronization results differ")
            print(f"{target}: {output.decode().strip()}", flush=True)


if __name__ == "__main__":
    main()
