#!/usr/bin/env python3
"""Compare native 32-bit execution with host code lifted from the Steam PE."""

import argparse
import shutil
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory

from lift_seed import LIFTER, lift_range
from verify_catalog import EXE, ROOT, verified_seed_ranges


SEED = [0x0136CE50, 0x0136CE70, 0x0136CE80]
SOURCE = ROOT / "tools" / "lifted_seed_smoke.cpp"


def run(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE).stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--i386-runner", help="optional runner for the original x86 code")
    parser.add_argument("--aarch64-sysroot", type=Path,
                        help="also cross-build and run using qemu-aarch64")
    args = parser.parse_args()
    if not LIFTER.is_file():
        parser.exit(1, f"Build Remill first: {LIFTER}\n")
    qemu = None
    if args.aarch64_sysroot:
        qemu = shutil.which("qemu-aarch64") or shutil.which("qemu-aarch64-static")
        if not qemu or not args.aarch64_sysroot.is_dir():
            parser.error("AArch64 verification requires QEMU and a Linux sysroot")

    ranges = verified_seed_ranges(EXE.read_bytes())
    if [entry for _, _, entry, _, _ in ranges] != SEED:
        raise SystemExit("The smoke harness expects the three original MemoryMgr seeds")

    with TemporaryDirectory(prefix="mgr-lifted-seed-") as temp:
        build = Path(temp)
        assembly = ['.section .text', '.code32']
        bitcode = []
        for start, _, entry, _, body in ranges:
            symbol = f"native_{entry:x}"
            assembly.extend([f".globl {symbol}", f".type {symbol}, @function",
                             f"{symbol}:", ".byte " + ", ".join(map(str, body)),
                             f".size {symbol}, .-{symbol}"])
            bc = build / f"{entry:x}.bc"
            lift_range(start, entry, body, bc)
            bitcode.append(bc)

        native_source = build / "native.S"
        assembly.append('.section .note.GNU-stack,"",@progbits')
        native_source.write_text("\n".join(assembly) + "\n")
        oracle = build / "native-i386"
        common_flags = ["-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror"]
        run("clang++", "-m32", "-no-pie", "-Wl,--section-start=.mgr_globals=0x225a000",
            *common_flags, SOURCE, native_source, "-o", oracle)
        oracle_runner = [args.i386_runner] if args.i386_runner else []
        reference = run(*oracle_runner, oracle)
        mode = args.i386_runner or "native"
        print(f"Original i386 code from the Steam EXE ({mode}):", flush=True)
        print(reference.decode(), end="", flush=True)

        targets = [("x86_64-linux-gnu", [], [])]
        if qemu:
            targets.append(("aarch64-linux-gnu",
                            [f"--sysroot={args.aarch64_sysroot.resolve()}",
                             "-fuse-ld=lld", "-static"], [qemu]))
        for triple, link_flags, runner in targets:
            objects = []
            for bc in bitcode:
                obj = build / f"{bc.stem}-{triple}.o"
                run("llc", f"-mtriple={triple}", "-filetype=obj", bc, "-o", obj)
                objects.append(obj)
            lifted = build / triple
            run("clang++", f"--target={triple}", *common_flags, *link_flags,
                "-DADDRESS_SIZE_BITS=32", "-isystem", ROOT / "third_party/remill/include",
                SOURCE, *objects, "-o", lifted)
            actual = run(*runner, lifted)
            if actual != reference:
                raise SystemExit(f"{triple} output differs:\n{actual.decode()}")
            print(f"{triple}: all cases match original i386")


if __name__ == "__main__":
    main()
