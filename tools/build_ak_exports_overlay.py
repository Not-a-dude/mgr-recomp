#!/usr/bin/env python3
"""Move the executable AK/Wwise export bodies into a 32-bit Windows DLL."""

import csv
import hashlib
import os
import struct
import subprocess
from collections import defaultdict
from pathlib import Path

import pefile

from build_x86_overlay import patch_exe
from verify_catalog import EXE, EXPECTED_SHA256, ROOT


SDK = ROOT / "analysis/sdk/ak-exports"
OUTPUT = ROOT / "overlay/ak-exports"
IMAGE_BASE = 0x400000


def rows(name):
    with (SDK / name).open(newline="") as source:
        return list(csv.DictReader(source, delimiter="\t"))


def image_bytes(pe, image, start, end):
    section = pe.get_section_by_rva(start - IMAGE_BASE)
    if (section is None or not section.Characteristics & 0x20000000 or
            end - IMAGE_BASE > section.VirtualAddress + section.SizeOfRawData):
        raise ValueError(f"Code range outside raw executable bytes: {start:08X}..{end:08X}")
    offset = section.PointerToRawData + start - IMAGE_BASE - section.VirtualAddress
    return image[offset:offset + end - start]


def catalog(pe, image):
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"],
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    exports = {IMAGE_BASE + item.address: item.name.decode("ascii")
               for item in pe.DIRECTORY_ENTRY_EXPORT.symbols
               if item.name and (section := pe.get_section_by_rva(item.address))
               and section.Characteristics & 0x20000000}
    functions = sorted((int(row["entry"], 16), row["name"])
                       for row in rows("functions.tsv"))
    if dict(functions) != exports or len(functions) != 206:
        raise ValueError("AK export catalog differs from the pinned PE exports")
    ranges = defaultdict(list)
    for row in rows("function_ranges.tsv"):
        ranges[int(row["entry"], 16)].append(
            (int(row["start"], 16), int(row["end_exclusive"], 16)))
    parts = []
    for entry, _ in functions:
        body_ranges = sorted(ranges[entry])
        if not body_ranges or not any(start <= entry < end for start, end in body_ranges):
            raise ValueError(f"Missing entry body: {entry:08X}")
        start = body_ranges[0][0]
        end = body_ranges[-1][1]
        parts.append((entry, start, end, image_bytes(pe, image, start, end)))
    return parts, ranges


def fixups(pe, image, parts, ranges):
    absolute = []
    relative = []
    relocations = sorted(IMAGE_BASE + item.rva
                         for block in pe.DIRECTORY_ENTRY_BASERELOC
                         for item in block.entries if item.type == 3)
    relocation_index = 0
    for index, (entry, start, end, body) in enumerate(parts):
        while (relocation_index < len(relocations) and
               relocations[relocation_index] < start):
            relocation_index += 1
        scan = relocation_index
        while scan < len(relocations) and relocations[scan] < end:
            va = relocations[scan]
            if not any(a <= va < b for a, b in ranges[entry]):
                scan += 1
                continue
            offset = va - start
            if offset + 4 > len(body):
                raise ValueError(f"Truncated absolute relocation at {va:08X}")
            absolute.append((index, offset))
            scan += 1
    by_entry = {entry: (index, start, end, body)
                for index, (entry, start, end, body) in enumerate(parts)}
    for row in rows("direct_flows.tsv"):
        entry = int(row["entry"], 16)
        if entry not in by_entry:
            continue
        source = int(row["source"], 16)
        target = int(row["target"], 16)
        index, start, end, body = by_entry[entry]
        raw = bytes.fromhex(row["bytes"])
        if body[source - start:source - start + len(raw)] != raw:
            raise ValueError(f"Ghidra flow bytes differ at {source:08X}")
        if any(a <= target < b for a, b in ranges[entry]):
            continue
        if len(raw) != 5 or raw[0] != 0xe8 or (source + 5 +
                struct.unpack_from("<i", raw, 1)[0]) & 0xffffffff != target:
            raise ValueError(f"Unsupported external flow at {source:08X}")
        relative.append((index, source - start + 1, target - IMAGE_BASE))
    return absolute, relative


def emit_c(parts, ranges, absolute, relative):
    lines = [
        "/* Generated from the SHA-256-pinned game PE and Ghidra flow catalog. */",
        "typedef unsigned char u8;",
        "typedef unsigned short u16;",
        "typedef unsigned int u32;",
        "__declspec(dllimport) void * __stdcall GetModuleHandleA(const char *);",
        "__declspec(dllimport) void * __stdcall VirtualAlloc(void *, u32, u32, u32);",
        "__declspec(dllimport) int __stdcall VirtualProtect(void *, u32, u32, u32 *);",
        "__declspec(dllimport) void * __stdcall GetCurrentProcess(void);",
        "__declspec(dllimport) int __stdcall FlushInstructionCache(void *, void *, u32);",
        f"u8 *mgr_entries[{len(parts)}];",
        "struct Part { u32 offset; u32 entry_offset; };",
        "struct Segment { const u8 *bytes; u32 size; u32 offset; };",
        "struct Abs { u16 part; u32 offset; };",
        "struct Rel { u16 part; u32 offset; u32 target_rva; };",
    ]
    offsets = []
    cursor = 0
    segments = []
    for index, (entry, start, _, body) in enumerate(parts):
        cursor = (cursor + 15) & ~15
        offsets.append(cursor)
        for segment_index, (segment_start, segment_end) in enumerate(ranges[entry]):
            fragment = body[segment_start - start:segment_end - start]
            values = ",".join(f"0x{byte:02x}" for byte in fragment)
            name = f"code_{index}_{segment_index}"
            lines.append(f"static const u8 {name}[] = {{{values}}};")
            segments.append((name, len(fragment), cursor + segment_start - start))
        cursor += len(body)
    lines.append("static const struct Part parts[] = {")
    lines += [f"  {{{offsets[index]}, {entry - start}}},"
              for index, (entry, start, _, body) in enumerate(parts)]
    lines.append("};")
    lines.append("static const struct Segment segments[] = {")
    lines += [f"  {{{name}, {size}, {offset}}}," for name, size, offset in segments]
    lines.append("};")
    lines.append("static const struct Abs absolute[] = {")
    lines += [f"  {{{index}, {offset}}}," for index, offset in absolute]
    lines.append("};")
    lines.append("static const struct Rel relative[] = {")
    lines += [f"  {{{index}, {offset}, 0x{target:08x}u}},"
              for index, offset, target in relative]
    lines.append("};")
    lines += [
        "static u32 read32(const u8 *p) {",
        "  return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;",
        "}",
        "static void write32(u8 *p, u32 value) {",
        "  p[0] = (u8)value; p[1] = (u8)(value >> 8);",
        "  p[2] = (u8)(value >> 16); p[3] = (u8)(value >> 24);",
        "}",
        "int __stdcall DllMain(void *module, u32 reason, void *reserved) {",
        "  (void)module; (void)reserved;",
        "  if (reason != 1) return 1;",
        "  u8 *image = (u8 *)GetModuleHandleA(0);",
        f"  u8 *code = (u8 *)VirtualAlloc(0, {cursor}, 0x3000, 4);",
        "  if (!image || !code) return 0;",
        "  for (u32 i = 0; i < sizeof(segments) / sizeof(segments[0]); ++i) {",
        "    u8 *dest = code + segments[i].offset;",
        "    for (u32 j = 0; j < segments[i].size; ++j) dest[j] = segments[i].bytes[j];",
        "  }",
        f"  for (u32 i = 0; i < {len(parts)}; ++i) {{",
        "    mgr_entries[i] = code + parts[i].offset + parts[i].entry_offset;",
        "  }",
        "  for (u32 i = 0; i < sizeof(absolute) / sizeof(absolute[0]); ++i) {",
        "    u8 *p = code + parts[absolute[i].part].offset + absolute[i].offset;",
        "    write32(p, read32(p) + (u32)image - 0x400000u);",
        "  }",
        "  for (u32 i = 0; i < sizeof(relative) / sizeof(relative[0]); ++i) {",
        "    u8 *p = code + parts[relative[i].part].offset + relative[i].offset;",
        "    write32(p, (u32)(image + relative[i].target_rva) - ((u32)p + 4));",
        "  }",
        "  u32 old_protection;",
        f"  if (!VirtualProtect(code, {cursor}, 0x20, &old_protection)) return 0;",
        f"  return FlushInstructionCache(GetCurrentProcess(), code, {cursor}) != 0;",
        "}",
    ]
    return "\n".join(lines) + "\n"


def emit_asm(parts):
    lines = ["// Tail jumps preserve the original x86 calling convention.", ".text", ".extern _mgr_entries"]
    for index, (entry, _, _, _) in enumerate(parts):
        name = f"mgr_{entry:08X}"
        lines += [f".globl _{name}", f"_{name}:",
                  f"  jmp *_mgr_entries+{index * 4}"]
    return "\n".join(lines) + "\n"


def build():
    image = EXE.read_bytes()
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise SystemExit("Installed EXE differs from the pinned analysis image")
    pe = pefile.PE(data=image, fast_load=True)
    if pe.OPTIONAL_HEADER.ImageBase != IMAGE_BASE:
        raise SystemExit("Unexpected PE preferred base")
    parts, ranges = catalog(pe, image)
    if len(parts) != 206:
        raise ValueError("Unexpected export selection count")
    absolute, relative = fixups(pe, image, parts, ranges)
    generated = SDK / "x86"
    generated.mkdir(exist_ok=True)
    c_source = generated / "memorymgr.c"
    asm_source = generated / "memorymgr.s"
    c_source.write_text(emit_c(parts, ranges, absolute, relative))
    asm_source.write_text(emit_asm(parts))
    c_obj = generated / "memorymgr.obj"
    asm_obj = generated / "memorymgr_asm.obj"
    subprocess.run(["clang", "--target=i686-windows-gnu", "-O2",
                    "-ffreestanding", "-fno-builtin", "-c", str(c_source),
                    "-o", str(c_obj)], check=True)
    subprocess.run(["clang", "--target=i686-windows-gnu", "-c",
                    str(asm_source), "-o", str(asm_obj)], check=True)
    OUTPUT.mkdir(parents=True, exist_ok=True)
    dll = OUTPUT / "mgr_wwise.dll"
    command = ["lld-link", "/dll", "/machine:x86", "/safeseh:no",
               "/nodefaultlib", "/entry:DllMain", "/out:" + str(dll)]
    command += ["/export:mgr_" + f"{entry:08X}" for entry, _, _, _ in parts]
    command += [str(c_obj), str(asm_obj),
                "/usr/lib/wine/i386-windows/libkernel32.a"]
    subprocess.run(command, check=True)
    for obj in (c_obj, asm_obj):
        obj.unlink()
    import_library = OUTPUT / "mgr_wwise.lib"
    if import_library.exists():
        import_library.unlink()
    dll_pe = pefile.PE(str(dll))
    names = {item.name.decode("ascii") for item in dll_pe.DIRECTORY_ENTRY_EXPORT.symbols
             if item.name}
    expected = {f"mgr_{entry:08X}" for entry, _, _, _ in parts}
    if names != expected:
        raise ValueError(f"DLL export mismatch: {names ^ expected}")
    entry_ends = {int(row["entry"], 16): int(row["end_exclusive"], 16)
                  for row in rows("function_ranges.tsv")
                  if int(row["start"], 16) <= int(row["entry"], 16)
                  < int(row["end_exclusive"], 16)}
    patched_entries = {
        entry: (f"mgr_{entry:08X}",
                body[entry - start:entry - start + min(5, entry_ends[entry] - entry)])
        for entry, start, _, body in parts}
    patched = patch_exe(image, patched_entries)
    (OUTPUT / EXE.name).write_bytes(patched)
    for name in ("GameData", "steam_api.dll", "steam_appid.txt"):
        link = OUTPUT / name
        target = EXE.parent / name
        if link.is_symlink() and link.resolve() == target.resolve():
            continue
        if link.exists() or link.is_symlink():
            raise ValueError(f"Refusing to replace an overlay item: {link}")
        os.symlink(target, link, target_is_directory=target.is_dir())
    print(f"Built {dll} and copied EXE with {len(parts)} redirected exports")
    print(f"Relocated {len(absolute)} absolute addresses and {len(relative)} direct calls")


if __name__ == "__main__":
    build()
