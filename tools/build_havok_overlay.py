#!/usr/bin/env python3
"""Extract verified Havok functions from a local copy of the MGR Steam build."""

import argparse
import hashlib
import re
import struct
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory

import pefile

from build_x86_overlay import align, link_game_files, patch_exe
from verify_catalog import EXE, EXPECTED_SHA256, ROOT


DLL = "mgr_havok.dll"
OVERLAY = ROOT / "overlay" / "havok"
MACHINE = "i686-windows-gnu"
KERNEL32 = Path("/usr/lib/wine/i386-windows/libkernel32.a")
# Half-open body ranges from the SHA-256-pinned function catalog.
FUNCTIONS = (
    (0x01006BF0, 0x01006C2B, "hkFn_01006BF0"),
    (0x0100EFA0, 0x0100EFB8, "hkFn_0100EFA0"),
    (0x0100F210, 0x0100F2D4, "hkBaseSystemInit"),
    (0x01010F50, 0x01010F5D, "hkFn_01010F50"),
    (0x010132D0, 0x0101330F, "hkMemorySetup"),
    (0x0101A310, 0x0101A350, "hkDefaultErrorCtor"),
    (0x01023FD0, 0x01023FF6, "hkFn_01023FD0"),
    (0x010242D0, 0x0102430A, "hkFn_010242D0"),
    (0x010281B0, 0x010282A4, "hkFn_010281B0"),
    (0x0105FA00, 0x0105FA95, "hkFn_0105FA00"),
    (0x010776E0, 0x0107777B, "hkFn_010776E0"),
    (0x01077780, 0x0107781A, "hkFn_01077780"),
    (0x01077AD0, 0x01077B73, "hkFn_01077AD0"),
    (0x01077D00, 0x01077D94, "hkFn_01077D00"),
    (0x01083900, 0x01083C10, "hkFn_01083900"),
    (0x010DAB30, 0x010DADB5, "hkFn_010DAB30"),
    (0x010E0A10, 0x010E0A16, "hkVersionString"),
    (0x010E56C0, 0x010E56DF, "hkVersionDiagnostic"),
    (0x011010B0, 0x01101381, "hkFn_011010B0"),
    (0x0113C420, 0x0113C8F5, "hkFn_0113C420"),
    (0x01150810, 0x01150B2F, "hkFn_01150810"),
    (0x01151960, 0x01151E4E, "hkFn_01151960"),
    (0x01178CD0, 0x01178E54, "hkFn_01178CD0"),
    (0x01178E60, 0x01178FFA, "hkFn_01178E60"),
    (0x01179180, 0x011792E9, "hkFn_01179180"),
    (0x01179440, 0x011795A7, "hkFn_01179440"),
    (0x01196C80, 0x01196E6F, "hkpWorldGetClosestPoints"),
    (0x01196E70, 0x01197075, "hkpWorldGetPenetrations"),
    (0x011B2C20, 0x011B2DE7, "hkFn_011B2C20"),
    (0x011B71B0, 0x011B72F7, "hkFn_011B71B0"),
)
INSTRUCTION = re.compile(r"\s*([\da-f]+):\s+((?:[\da-f]{2} )+)\s*(\S+)(?:\s+(.*))?$")
DIRECT_TARGET = re.compile(r"^(?:0x)?([\da-f]+)(?:\s|$)")


def relative_fixups(exe, start, body):
    end = start + len(body)
    output = subprocess.check_output([
        "objdump", "-d", "-Mintel", "--insn-width=16",
        f"--start-address={start:#x}", f"--stop-address={end:#x}", exe,
    ], text=True)
    instructions = {}
    for line in output.splitlines():
        match = INSTRUCTION.fullmatch(line)
        if match:
            address, raw, mnemonic, operands = match.groups()
            instructions[int(address, 16)] = (bytes.fromhex(raw), mnemonic, operands or "")

    cursor = start
    direct = []
    for address, (raw, mnemonic, operands) in instructions.items():
        offset = address - start
        if address != cursor or raw != body[offset:offset + len(raw)]:
            raise ValueError(f"Disassembly differs from selected bytes at {address:08X}")
        cursor += len(raw)
        if mnemonic in {".byte", "(bad)"}:
            raise ValueError(f"Invalid instruction at {address:08X}")
        if not mnemonic.startswith(("call", "j", "loop")):
            continue
        target_match = DIRECT_TARGET.match(operands)
        if not target_match:
            if mnemonic != "call":
                raise ValueError(f"Unsupported indirect branch at {address:08X}")
            continue
        target = int(target_match[1], 16)
        if address + len(raw) == target and mnemonic == "call":
            raise ValueError(f"Position-dependent call at {address:08X}")
        if target in instructions:
            continue
        if start <= target < end:
            raise ValueError(f"Branch targets the middle of an instruction at {target:08X}")
        if len(raw) != 5 or raw[0] not in {0xE8, 0xE9}:
            raise ValueError(f"Unsupported external branch at {address:08X}")
        if (cursor + struct.unpack_from("<i", raw, 1)[0]) & 0xffffffff != target:
            raise ValueError(f"Unexpected relative displacement at {address:08X}")
        direct.append((offset + 1, target))
    if cursor != end or not instructions or not mnemonic.startswith("ret"):
        raise ValueError(f"Incomplete function disassembly at {start:08X}")
    return direct


def extraction(exe, image, pe):
    base = pe.OPTIONAL_HEADER.ImageBase
    pe.parse_data_directories(
        directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    relocations = {base + item.rva: item.type
                   for block in pe.DIRECTORY_ENTRY_BASERELOC
                   for item in block.entries if item.type}
    assembly = ['.section .hkcode,"xr"', '.balign 16', '.globl _havok_code', '_havok_code:']
    absolute, relative, entries, offsets = [], [], {}, {}
    size = 0
    for start, end, name in FUNCTIONS:
        rva = start - base
        section = pe.get_section_by_rva(rva)
        if (section is None or not section.Characteristics & 0x20000000 or
                end - base > section.VirtualAddress + section.SizeOfRawData):
            raise ValueError(f"Invalid executable range {start:08X}..{end:08X}")
        offset = pe.get_offset_from_rva(rva)
        body = image[offset:offset + end - start]
        size = align(size, 16)
        offsets[start] = size
        assembly.extend([".balign 16, 0xcc", f".globl _{name}", f"_{name}:"])
        for index in range(0, len(body), 16):
            assembly.append(".byte " + ", ".join(f"0x{byte:02x}" for byte in body[index:index + 16]))
        for address in range(start, end):
            if address not in relocations:
                continue
            if relocations[address] != 3 or address + 4 > end:
                raise ValueError(f"Unsupported PE relocation at {address:08X}")
            target, = struct.unpack_from("<I", body, address - start)
            if not base <= target < base + pe.OPTIONAL_HEADER.SizeOfImage:
                raise ValueError(f"PE relocation target outside the input image at {target:08X}")
            absolute.append((size + address - start, target - base))
        relative.extend((size + index, target)
                        for index, target in relative_fixups(exe, start, body))
        size += len(body)
        entries[start] = (name, body[:5])
    header = [f"static const uint32_t code_size = {size};"]
    internal = [(offset, offsets[target]) for offset, target in relative if target in offsets]
    external = [(offset, target - base) for offset, target in relative if target not in offsets]
    for name, fixups in (("absolute_fixups", absolute), ("relative_fixups", external),
                         ("internal_fixups", internal)):
        header.append(f"static const struct Fixup {name}[] = {{")
        header.extend(f"  {{{offset}, {target:#x}}}," for offset, target in fixups)
        header.append("};")
    return entries, "\n".join(assembly) + "\n", "\n".join(header) + "\n"


def build(game, kernel32):
    if OVERLAY.exists() or OVERLAY.is_symlink():
        raise ValueError(f"Output already exists: {OVERLAY}")
    exe = game / EXE.name
    image = exe.read_bytes()
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise ValueError("Unsupported input EXE SHA-256")
    for name in ("GameData", "steam_api.dll", "steam_appid.txt"):
        if not (game / name).exists():
            raise ValueError(f"Missing input {game / name}")
    pe = pefile.PE(data=image, fast_load=True)
    entries, assembly, header = extraction(exe, image, pe)
    patched = patch_exe(image, entries, dll=DLL, fail_fast=True, preserve_fp=True)
    OVERLAY.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".havok-", dir=OVERLAY.parent) as work:
        staging = Path(work)
        source = staging / "code.s"
        source.write_text(assembly)
        (staging / "havok_fixups.h").write_text(header)
        code = staging / "code.obj"
        runtime = staging / "runtime.obj"
        subprocess.run(["clang", f"--target={MACHINE}", "-c", source, "-o", code], check=True)
        subprocess.run(["clang", f"--target={MACHINE}", "-O2", "-ffreestanding",
                        "-Wall", "-Wextra", "-Werror", "-I", staging, "-c",
                        ROOT / "tools/havok_dll.c", "-o", runtime], check=True)
        output = staging / "output"
        link_game_files(output, game)
        dll = output / DLL
        subprocess.run(["lld-link", "/dll", "/machine:x86", "/safeseh:no",
                        "/nodefaultlib", "/entry:DllMain", "/noimplib", f"/out:{dll}",
                        *(f"/export:{name}" for name, _ in entries.values()),
                        code, runtime, kernel32], check=True)
        result = pefile.PE(str(dll))
        section = next(s for s in result.sections if s.Name.rstrip(b"\0") == b".hkcode")
        exports = {item.name.decode(): item.address for item in result.DIRECTORY_ENTRY_EXPORT.symbols}
        if (not section.Characteristics & 0x20000000 or
                exports.keys() != {name for name, _ in entries.values()} or
                any(result.get_section_by_rva(rva) is not section for rva in exports.values())):
            raise ValueError("Extracted exports are missing from the DLL code section")
        (output / exe.name).write_bytes(patched)
        (output / "source-exe").symlink_to(exe)
        output.rename(OVERLAY)
    print(f"Built {OVERLAY} with {len(entries)} Havok functions in {DLL}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game_dir", type=Path, help="directory containing the user's game files")
    parser.add_argument("--kernel32", type=Path, default=KERNEL32,
                        help="path to the x86 kernel32 import library")
    args = parser.parse_args()
    try:
        build(args.game_dir.resolve(strict=True), args.kernel32)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
