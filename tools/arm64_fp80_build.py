#!/usr/bin/env python3
"""Build the extended80 IR legalizer and a Berkeley SoftFloat helper archive."""

import argparse
import hashlib
import os
import shlex
import shutil
import subprocess
import urllib.request
import zipfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
URL = "https://www.jhauser.us/arithmetic/SoftFloat-3e.zip"
SHA256 = "21130ce885d35c1fe73fc1e1bf2244178167e05c6747cad5f450cc991714c746"


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--softfloat-source", type=Path)
    parser.add_argument("--download", action="store_true",
                        help="download and verify the pinned upstream SoftFloat 3e source")
    parser.add_argument("--pic", action="store_true", help="build helpers for a shared Wine Unix library")
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--target", default="aarch64-linux-gnu",
                        help="helper archive target triple, or native for the x86 oracle")
    args = parser.parse_args()
    cpus = sorted(os.sched_getaffinity(0))
    if len(cpus) > 2:
        os.sched_setaffinity(0, cpus[:2])
    os.nice(15)
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    source = args.softfloat_source
    if source is None:
        if not args.download:
            parser.error("Supply --softfloat-source or --download")
        archive = output / "SoftFloat-3e.zip"
        if not archive.exists():
            with urllib.request.urlopen(URL, timeout=30) as response:
                archive.write_bytes(response.read())
        if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA256:
            parser.exit(1, "SoftFloat source archive checksum mismatch\n")
        with zipfile.ZipFile(archive) as package:
            package.extractall(output / "sources")
        source = output / "sources/SoftFloat-3e"
    source = source.resolve(strict=True)
    if not (source / "source/extF80_add.c").is_file():
        parser.exit(1, "Source directory lacks SoftFloat extended80 support\n")
    shutil.copyfile(source / "COPYING.txt", output / "SOFTFLOAT-LICENSE.txt")
    (output / "SOFTFLOAT-PROVENANCE.txt").write_text(
        f"Berkeley SoftFloat Release 3e\n{URL}\nSHA-256 {SHA256}\n"
        "8086 specialization, full extended80, thread-local control state.\n")

    flags = shlex.split(subprocess.check_output(["llvm-config", "--cxxflags"], text=True))
    libs = shlex.split(subprocess.check_output(
        ["llvm-config", "--ldflags", "--system-libs", "--link-shared", "--libs", "all"], text=True))
    legalizer = output / "arm64-fp80-legalize"
    run("clang++", *flags, "-std=c++17", "-O1", ROOT / "tools/arm64_fp80_legalize.cpp",
        *libs, "-o", legalizer)

    work = output / "softfloat-build"
    work.mkdir(exist_ok=True)
    shutil.copyfile(source / "build/Linux-x86_64-GCC/platform.h", work / "platform.h")
    target = [] if args.target == "native" else [f"--target={args.target}"]
    common = [*target, "-O2", "-DSOFTFLOAT_FAST_INT64", "-DSOFTFLOAT_ROUND_ODD",
              "-DINLINE_LEVEL=5", "-DSOFTFLOAT_FAST_DIV32TO16", "-DSOFTFLOAT_FAST_DIV64TO32",
              "-DTHREAD_LOCAL=_Thread_local", "-I" + str(work),
              "-I" + str(source / "source/8086"), "-I" + str(source / "source/include")]
    if args.pic:
        common.append("-fPIC")
    command = shlex.join(["clang", "-c", *common]) + " -o $@"
    run("make", "-s", "-j1", "-f", source / "build/Linux-x86_64-GCC/Makefile",
        "SOURCE_DIR=" + str(source / "source"), "SPECIALIZE_TYPE=8086",
        "COMPILE_C=" + command, "MAKELIB=llvm-ar crs $@", cwd=work)
    helper = output / "softfloat_ext80.o"
    run("clang", "-c", *common, ROOT / "runtime/arm64/softfloat_ext80.c", "-o", helper)
    math = output / "softfloat_ext80_math.o"
    run("clang", "-c", *common, ROOT / "runtime/arm64/softfloat_ext80_math.c", "-o", math)
    library = output / "libmgr-softfloat80.a"
    shutil.copyfile(work / "softfloat.a", library)
    run("llvm-ar", "rcs", library, helper, math)
    print(f"Legalizer {legalizer}\nHelper library {library}")


if __name__ == "__main__":
    main()
