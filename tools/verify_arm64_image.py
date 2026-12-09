#!/usr/bin/env python3
"""Compare native and AArch64 PE loading and verify Remill guest-state layout."""

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory

from verify_catalog import EXE, EXPECTED_SHA256, ROOT


RUNTIME = ROOT / "runtime/arm64"
LAYOUT_FIELDS = (
    "sizeof(State)", "alignof(State)",
    "__builtin_offsetof(State, vec)", "__builtin_offsetof(State, aflag)",
    "__builtin_offsetof(State, rflag)", "__builtin_offsetof(State, addr)",
    "__builtin_offsetof(State, addr.ss_base)", "__builtin_offsetof(State, addr.ds_base)",
    "__builtin_offsetof(State, gpr.rax)", "__builtin_offsetof(State, gpr.rcx)",
    "__builtin_offsetof(State, gpr.rsp)", "__builtin_offsetof(State, gpr.rbp)",
    "__builtin_offsetof(State, gpr.rip)", "__builtin_offsetof(State, st)",
    "__builtin_offsetof(State, mmx)", "__builtin_offsetof(State, x87)",
    "__builtin_offsetof(State, seg_caches)", "__builtin_offsetof(State, k_reg)",
)


def run(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE).stdout


def fixture():
    data = bytearray(1536)
    struct.pack_into("<H", data, 0, 0x5A4D)
    struct.pack_into("<I", data, 0x3C, 0x80)
    struct.pack_into("<IHHIIIHH", data, 0x80, 0x4550, 0x14C, 2, 0, 0, 0, 224, 0x102)
    optional = 0x98
    struct.pack_into("<H", data, optional, 0x10B)
    for offset, value in ((16, 0x1000), (28, 0x400000), (32, 4096), (36, 512),
                          (56, 0x3000), (60, 512), (72, 0x100000), (76, 4096), (92, 16)):
        struct.pack_into("<I", data, optional + offset, value)
    for index, rva, size in ((1, 0x2000, 40), (5, 0x2100, 32),
                              (9, 0x20C0, 24), (13, 0x2120, 64)):
        struct.pack_into("<II", data, optional + 96 + index * 8, rva, size)
    section = optional + 224
    for index, name, size, rva, raw_offset, flags in (
        (0, b".text", 0x200, 0x1000, 512, 0x60000020),
        (1, b".data", 0x400, 0x2000, 1024, 0xC0000040),
    ):
        offset = section + index * 40
        data[offset:offset + 8] = name.ljust(8, b"\0")
        struct.pack_into("<IIII", data, offset + 8, size, rva, 512, raw_offset)
        struct.pack_into("<I", data, offset + 36, flags)
    data[512:518] = b"\xA1" + struct.pack("<I", 0x402250) + b"\xC3"

    def write(rva, value):
        offset = 1024 + rva - 0x2000
        data[offset:offset + len(value)] = value

    write(0x2000, struct.pack("<IIIII", 0x2080, 0, 0, 0x2050, 0x20A0))
    write(0x2050, b"sample.dll\0")
    write(0x2060, b"\0\0NamedCall\0")
    write(0x2080, struct.pack("<III", 0x2060, 0x8000000B, 0))
    write(0x20A0, struct.pack("<III", 0x2060, 0x8000000B, 0))
    write(0x20C0, struct.pack("<IIIIII", 0x4020F0, 0x4020F4, 0x4020F4,
                             0x4020F8, 8, 3 << 20))
    write(0x20F0, struct.pack("<I", 0x01020304))
    write(0x20F8, struct.pack("<II", 0x401000, 0))
    write(0x2100, struct.pack("<IIHH", 0x1000, 12, 0x3001, 0))
    write(0x210C, struct.pack("<II6H", 0x2000, 20, 0x30C0, 0x30C4,
                             0x30C8, 0x30CC, 0x30F8, 0))
    write(0x2120, struct.pack("<8I", 1, 0x2160, 0, 0x21A0, 0x2180, 0, 0, 0))
    write(0x2160, b"late.dll\0")
    write(0x2180, struct.pack("<II", 0x2190, 0))
    write(0x2190, b"\0\0LateCall\0")
    write(0x21A0, struct.pack("<II", 0x2190, 0))
    return data


def fixture_cases(build):
    original = fixture()
    cases = [("valid", original, "valid", "0"),
             ("valid-rebased", original, "valid", "0x500000")]
    malformed = original.copy()
    struct.pack_into("<I", malformed, 0x98 + 224 + 8, 0xFFFFFFFF)
    cases.append(("section-overflow", malformed, "invalid", "0"))
    malformed = original.copy()
    struct.pack_into("<II", malformed, 0x98 + 104, 0x2000, 4)
    cases.append(("short-import-directory", malformed, "invalid", "0"))
    malformed = original.copy()
    struct.pack_into("<II", malformed, 0x98 + 96 + 9 * 8, 0x20C0, 4)
    cases.append(("short-tls-directory", malformed, "invalid", "0"))
    malformed = original.copy()
    struct.pack_into("<II", malformed, 0x98 + 96 + 5 * 8, 0, 0)
    cases.append(("missing-relocations", malformed, "invalid", "0x500000"))
    malformed = original.copy()
    struct.pack_into("<H", malformed, 1024 + 0x108, 0x5001)
    cases.append(("unsupported-relocation", malformed, "invalid", "0x500000"))
    cases.append(("truncated-header", original[:65], "invalid", "0"))
    result = []
    for name, data, valid, base in cases:
        path = build / f"{name}.exe"
        path.write_bytes(data)
        result.append((name, path, hashlib.sha256(data).hexdigest(), valid, base))
    result.append(("wrong-sha256", result[0][1], "0" * 64, "invalid", "0"))
    return result


def check_layout(build):
    source = build / "state_layout.cpp"
    source.write_text(
        '#include "remill/Arch/X86/Runtime/State.h"\n'
        'extern "C" const unsigned int mgr_layout[] = {\n' +
        ",\n".join(LAYOUT_FIELDS) + "\n};\n")
    layouts = {}
    for target in ("i386-unknown-windows-msvc", "i686-windows-gnu",
                   "x86_64-linux-gnu", "aarch64-linux-gnu"):
        obj = build / f"layout-{target}.o"
        raw = obj.with_suffix(".bin")
        run("clang++", f"--target={target}", "-std=c++17", "-nostdinc++",
            "-Wall", "-Wextra", "-Werror", "-Wno-invalid-offsetof",
            "-fno-exceptions", "-fno-rtti", "-DADDRESS_SIZE_BITS=32", "-isystem",
            ROOT / "third_party/remill/include", "-c", source, "-o", obj)
        run("llvm-objcopy", f"--dump-section=.rdata={raw}" if "windows" in target
            else f"--dump-section=.rodata={raw}", obj)
        data = raw.read_bytes()
        if len(data) != len(LAYOUT_FIELDS) * 4:
            raise SystemExit(f"Unexpected State layout object data for {target}")
        layouts[target] = struct.unpack("<" + "I" * len(LAYOUT_FIELDS), data)
    reference = layouts["i386-unknown-windows-msvc"]
    for target, actual in layouts.items():
        if actual != reference:
            differences = [f"{field}: i386={left}, {target}={right}"
                           for field, left, right in zip(LAYOUT_FIELDS, reference, actual)
                           if left != right]
            raise SystemExit("State layout differs\n" + "\n".join(differences))
    print("Remill State layout matches i386 Windows, Linux x86-64 and AArch64")
    print(json.dumps(dict(zip(LAYOUT_FIELDS, reference)), indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game_exe", nargs="?", type=Path, default=EXE,
                        help="user-supplied pinned game executable")
    parser.add_argument("--aarch64-sysroot", type=Path, default=Path("/usr/aarch64-linux-gnu"))
    parser.add_argument("--host-only", action="store_true",
                        help="skip AArch64 execution while retaining cross-target layout checks")
    args = parser.parse_args()
    available = os.sched_getaffinity(0)
    reserved = {0, 1} & available
    if not reserved:
        parser.error("CPU cores 0 and 1 are unavailable")
    os.sched_setaffinity(0, reserved)
    if os.getpriority(os.PRIO_PROCESS, 0) < 15:
        os.setpriority(os.PRIO_PROCESS, 0, 15)
    if shutil.which("ionice"):
        subprocess.run(["ionice", "-c", "3", "-p", str(os.getpid())], check=True)
    game = args.game_exe.resolve()
    if hashlib.sha256(game.read_bytes()).hexdigest() != EXPECTED_SHA256:
        parser.error("The supplied EXE differs from the pinned Steam build")
    qemu = shutil.which("qemu-aarch64") or shutil.which("qemu-aarch64-static")
    if not args.host_only and (not qemu or not args.aarch64_sysroot.is_dir()):
        parser.error("AArch64 verification requires QEMU and a cross sysroot")

    with TemporaryDirectory(prefix="mgr-arm64-image-") as temp:
        build = Path(temp)
        check_layout(build)
        cases = fixture_cases(build)
        targets = [("native", [], [])]
        if not args.host_only:
            targets.append(("aarch64", ["--target=aarch64-linux-gnu",
                            f"--sysroot={args.aarch64_sysroot.resolve()}",
                            "-fuse-ld=lld", "-static"], [qemu]))
        reference = None
        for target, flags, runner in targets:
            binary = build / f"image-smoke-{target}"
            run("clang++", *flags, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                RUNTIME / "image_smoke.cpp", RUNTIME / "guest_memory.cpp",
                RUNTIME / "pe_image.cpp", "-o", binary)
            actual = [run(*runner, binary, game)]
            for name, path, digest, valid, base in cases:
                actual.append(run(*runner, binary, "--fixture", path, digest, valid, base))
                print(f"{target} {name} passed", flush=True)
            if reference is None:
                reference = actual
            elif actual != reference:
                raise SystemExit("Native and AArch64 image-loader results differ")
            print(actual[0].decode(), end="", flush=True)
        if not args.host_only:
            print("Native and AArch64 PE loading results match")


if __name__ == "__main__":
    main()
