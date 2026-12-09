#!/usr/bin/env python3
"""Verify actual file IO in temporary fixtures, natively and under AArch64 QEMU."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host-only", action="store_true")
    parser.add_argument("--aarch64-sysroot", type=Path,
                        default=Path("/usr/aarch64-linux-gnu"))
    args = parser.parse_args()
    cpus = {0, 1} & os.sched_getaffinity(0)
    if not cpus:
        parser.error("CPU cores 0 and 1 are unavailable")
    os.sched_setaffinity(0, cpus)
    if os.getpriority(os.PRIO_PROCESS, 0) < 15:
        os.setpriority(os.PRIO_PROCESS, 0, 15)
    if shutil.which("ionice"):
        subprocess.run(["ionice", "-c", "3", "-p", str(os.getpid())], check=True)
    qemu = shutil.which("qemu-aarch64-static") or shutil.which("qemu-aarch64")
    if not args.host_only and (not qemu or not args.aarch64_sysroot.is_dir()):
        parser.error("AArch64 verification requires QEMU and a cross sysroot")
    targets = [("native", [], [])]
    if not args.host_only:
        targets.append(("aarch64", ["--target=aarch64-linux-gnu",
                        f"--sysroot={args.aarch64_sysroot.resolve()}",
                        "-fuse-ld=lld", "-static"], [qemu]))
    with tempfile.TemporaryDirectory(prefix="mgr-files-test-") as temporary:
        for name, flags, runner in targets:
            binary = Path(temporary) / name
            subprocess.run(["clang++", *flags, "-std=c++17", "-O1", "-Wall",
                            "-Wextra", "-Werror", "-I", str(ROOT / "runtime/arm64"),
                            *[str(ROOT / "runtime/arm64" / source) for source in
                              ("files_smoke.cpp", "win32_files.cpp", "guest_memory.cpp")],
                            "-o", str(binary)], check=True)
            subprocess.run([*runner, str(binary)], check=True)
            print(f"{name} file API verification passed", flush=True)


if __name__ == "__main__":
    main()
