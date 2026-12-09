#!/usr/bin/env python3
"""Lift the exported Wwise MemoryMgr slice into an AArch64 object archive."""

import csv
import hashlib
import shutil
import subprocess
from collections import defaultdict
from pathlib import Path

import pefile

from verify_catalog import EXE, EXPECTED_SHA256, ROOT


SDK = ROOT / "analysis/sdk/ak-memorymgr"
LIFTER = ROOT / "third_party/remill/build/remill/bin/lift/remill-lift-23"


def read_tsv(name):
    with (SDK / name).open(newline="") as source:
        return list(csv.DictReader(source, delimiter="\t"))


def run(*args):
    result = subprocess.run(args, text=True, capture_output=True)
    if result.returncode:
        raise SystemExit(f"Command failed: {' '.join(map(str, args))}\n{result.stderr}")
    return result.stdout


def main():
    image = EXE.read_bytes()
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise SystemExit("EXE SHA-256 differs from the analyzed binary")
    for command in ("clang", "llvm-as", "opt", "llc", "llvm-ar", "llvm-nm"):
        if shutil.which(command) is None:
            raise SystemExit(f"Missing LLVM tool: {command}")
    if not LIFTER.is_file():
        raise SystemExit(f"Missing Remill lifter: {LIFTER}")

    pe = pefile.PE(data=image, fast_load=True)
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"]])
    base = pe.OPTIONAL_HEADER.ImageBase
    exports = {
        entry.address + base: entry.name.decode("ascii")
        for entry in pe.DIRECTORY_ENTRY_EXPORT.symbols
        if entry.name and b"MemoryMgr@AK" in entry.name
    }
    functions = {
        int(row["entry"], 16): row["name"]
        for row in read_tsv("functions.tsv")
    }
    if functions != exports or len(functions) != 21:
        raise SystemExit("Ghidra catalog does not match the 21 PE MemoryMgr exports")

    ranges = defaultdict(list)
    all_ranges = []
    for row in read_tsv("function_ranges.tsv"):
        entry, start, end = (int(row[key], 16) for key in
                             ("entry", "start", "end_exclusive"))
        if entry not in functions or end <= start:
            raise SystemExit(f"Invalid function range: {row}")
        section = pe.get_section_by_rva(start - base)
        if section is None or not section.Characteristics & 0x20000000:
            raise SystemExit(f"Range is not executable: {row}")
        if end - base > section.VirtualAddress + section.SizeOfRawData:
            raise SystemExit(f"Range leaves raw section bytes: {row}")
        ranges[entry].append((start, end))
        all_ranges.append((start, end, entry))
    if set(ranges) != set(functions):
        raise SystemExit("Some exports have no Ghidra body range")
    for left, right in zip(sorted(all_ranges), sorted(all_ranges)[1:]):
        if left[1] > right[0]:
            raise SystemExit(f"Overlapping function bodies: {left}, {right}")

    ir_dir = SDK / "ir"
    obj_dir = SDK / "obj"
    ir_dir.mkdir(exist_ok=True)
    obj_dir.mkdir(exist_ok=True)
    objects = []
    for entry in sorted(functions):
        parts = sorted(ranges[entry])
        if parts[0][0] != entry:
            raise SystemExit(f"Function starts outside its first body range: {entry:08X}")
        section = pe.get_section_by_rva(entry - base)
        section_offset = section.PointerToRawData - section.VirtualAddress
        for previous, following in zip(parts, parts[1:]):
            gap = image[section_offset + previous[1] - base:
                        section_offset + following[0] - base]
            if not gap or gap not in (b"\xCC" * len(gap),
                                      bytes.fromhex("8d9b00000000")):
                raise SystemExit(f"Non-padding gap in function {entry:08X}")
        end = parts[-1][1]
        body = image[section_offset + entry - base:section_offset + end - base]
        stem = f"{entry:08X}"
        ll = ir_dir / f"{stem}.ll"
        bc = ir_dir / f"{stem}.bc"
        obj = obj_dir / f"{stem}.o"
        run(str(LIFTER), "--arch", "x86", "--os", "windows",
            "--address", str(entry), "--entry_address", str(entry),
            "--bytes", body.hex(), "--ir_out", str(ll), "--bc_out", str(bc))
        run("llvm-as", str(ll), "-o", "/dev/null")
        run("opt", "-passes=verify", "-disable-output", str(bc))
        run("llc", "-mtriple=aarch64-unknown-linux-gnu", "-filetype=obj",
            str(bc), "-o", str(obj))
        objects.append(obj)
        print(f"{stem} {len(body)} bytes, {len(parts)} Ghidra range(s)")

    dispatch_source = SDK / "memorymgr_dispatch.c"
    dispatch_object = obj_dir / "memorymgr_dispatch.o"
    declarations = "\n".join(
        f"extern void *sub_{entry:x}(void *, unsigned int, void *);"
        for entry in sorted(functions))
    cases = "\n".join(
        f"    case 0x{entry:08X}u: return sub_{entry:x};"
        for entry in sorted(functions))
    dispatch_source.write_text(
        "/* Generated from the verified PE export catalog. */\n"
        "typedef void *(*MgrGuestFunction)(void *, unsigned int, void *);\n"
        f"{declarations}\n"
        "MgrGuestFunction mgr_wwise_lookup(unsigned int guest_pc) {\n"
        "  switch (guest_pc) {\n"
        f"{cases}\n"
        "    default: return (MgrGuestFunction)0;\n"
        "  }\n"
        "}\n")
    run("clang", "--target=aarch64-linux-gnu", "-O2", "-fPIC",
        "-ffreestanding", "-c", str(dispatch_source), "-o",
        str(dispatch_object))
    objects.append(dispatch_object)

    archive = SDK / "libak-memorymgr-seed.a"
    run("llvm-ar", "rcs", str(archive), *map(str, objects))
    def symbols(*flags):
        return {line for line in run("llvm-nm", *flags, "--just-symbol-name",
                                     str(archive)).splitlines()
                if line and not line.endswith(":")}

    defined = symbols("--defined-only")
    expected = {f"sub_{entry:x}" for entry in functions} | {"mgr_wwise_lookup"}
    if defined != expected:
        raise SystemExit(f"Unexpected archive definitions: {defined ^ expected}")
    unresolved = sorted(symbols("--undefined-only") - defined)
    (SDK / "unresolved.txt").write_text("\n".join(unresolved) + "\n")
    print(f"Built {archive} from {len(functions)} lifted exports and a dispatcher; "
          f"{len(unresolved)} unresolved symbols")


if __name__ == "__main__":
    main()
