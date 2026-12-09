#!/usr/bin/env python3
"""Verify borrowed low-address guest memory natively and on AArch64/QEMU."""
import os
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory


def main():
    root = Path(__file__).resolve().parents[1]
    os.sched_setaffinity(0, {0, 1} & os.sched_getaffinity(0))
    if os.getpriority(os.PRIO_PROCESS, 0) < 15:
        os.setpriority(os.PRIO_PROCESS, 0, 15)
    if shutil.which("ionice"):
        subprocess.run(["ionice", "-c", "3", "-p", str(os.getpid())], check=True)
    qemu = shutil.which("qemu-aarch64") or shutil.which("qemu-aarch64-static")
    if not qemu:
        raise SystemExit("AArch64 verification requires QEMU")
    runtime = root / "runtime/arm64"
    with TemporaryDirectory(prefix="mgr-direct-memory-") as temporary:
        for name, flags, runner in (
            ("native", [], []),
            ("aarch64", ["--target=aarch64-linux-gnu", "--sysroot=/usr/aarch64-linux-gnu",
                         "-fuse-ld=lld", "-static"], [qemu]),
        ):
            binary = Path(temporary) / name
            subprocess.run(["clang++", *flags, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                            str(runtime / "guest_memory.cpp"), str(runtime / "direct_memory_smoke.cpp"),
                            "-o", str(binary)], check=True)
            print(f"{name}:", flush=True)
            subprocess.run([*runner, str(binary)], check=True)


if __name__ == "__main__":
    main()
