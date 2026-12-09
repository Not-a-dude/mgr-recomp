#!/usr/bin/env python3
"""Build an x86 overlay that runs three original functions via Remill IR."""

import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory

from build_x86_overlay import DLL, link_game_files, patch_exe
from lift_seed import LIFTER, lift_range
from verify_catalog import EXE, ROOT, verified_seed_ranges


TARGET = "i386-unknown-windows-msvc-coff"
OVERLAY = ROOT / "overlay" / "lifted-seed"
EXPORTS = {
    0x0136CE50: "mgr_GetBlockSize",
    0x0136CE70: "mgr_GetNumPools",
    0x0136CE80: "mgr_GetMaxPools",
}


def run(*args):
    subprocess.run(args, check=True)


def main():
    if not LIFTER.is_file():
        raise SystemExit(f"Build Remill first: {LIFTER}")
    image = EXE.read_bytes()
    ranges = verified_seed_ranges(image)
    if {entry for _, _, entry, _, _ in ranges} != EXPORTS.keys():
        raise SystemExit("Unexpected seed entries")
    entries = {}
    with TemporaryDirectory(prefix="mgr-lifted-overlay-") as temp:
        build = Path(temp)
        objects = []
        for start, _, entry, _, body in ranges:
            entries[entry] = (EXPORTS[entry], body)
            bitcode = build / f"{entry:x}.bc"
            obj = bitcode.with_suffix(".obj")
            lift_range(start, entry, body, bitcode)
            run("llc", f"-mtriple={TARGET}", "-filetype=obj", bitcode, "-o", obj)
            objects.append(obj)
        bridge = build / "runtime.obj"
        run("clang++", "--target=i686-windows-gnu", "-std=c++17", "-O2",
            "-Wall", "-Wextra", "-Werror", "-nostdinc++", "-fno-exceptions",
            "-fno-rtti", "-DADDRESS_SIZE_BITS=32", "-isystem",
            ROOT / "third_party/remill/include", "-c", ROOT / "tools/lifted_seed_win.cpp",
            "-o", bridge)
        adapters = build / "adapters.obj"
        run("clang", "--target=i686-windows-gnu", "-c",
            ROOT / "tools/lifted_seed_win.s", "-o", adapters)
        dll = build / DLL
        run("lld-link", "/dll", "/noentry", "/machine:x86", "/safeseh:no",
            "/nodefaultlib", "/out:" + str(dll),
            *(f"/export:{name}" for name in EXPORTS.values()), adapters, bridge, *objects)
        patched = patch_exe(image, entries)
        link_game_files(OVERLAY)
        (OVERLAY / DLL).write_bytes(dll.read_bytes())
        (OVERLAY / EXE.name).write_bytes(patched)
    print(f"Built {OVERLAY} with {len(entries)} lifted functions")


if __name__ == "__main__":
    main()
