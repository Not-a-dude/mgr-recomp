#!/usr/bin/env python3
"""Build a reversible x86 PE/DLL Wwise boundary probe outside the Steam tree."""

import hashlib
import os
import struct
import subprocess
from pathlib import Path

import pefile

from verify_catalog import EXE, EXPECTED_SHA256, ROOT


OVERLAY = ROOT / "overlay" / "METAL GEAR RISING REVENGEANCE"
DLL = "mgr_wwise.dll"
# Patch recipe only: addresses and instruction lengths, never original bytes.
QUERIES = {
    0x0136CDC0: ("mgr_IsInitialized", 5),
    0x0136CE70: ("mgr_GetNumPools", 5),
    0x0136CE80: ("mgr_GetMaxPools", 5),
}


def local_query_entries(image):
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise ValueError("Installed EXE differs from the pinned input")
    pe = pefile.PE(data=image, fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    return {va: (name, image[pe.get_offset_from_rva(va-base):
                             pe.get_offset_from_rva(va-base)+length])
            for va, (name, length) in QUERIES.items()}



def align(value, amount):
    return (value + amount - 1) // amount * amount


class Bridge:
    def __init__(self, section_rva, imports, names, dll, failure, preserve_fp):
        self.code = bytearray()
        self.section_rva = section_rva
        self.imports = imports
        self.names = names
        self.dll = dll
        self.failure = failure
        self.preserve_fp = preserve_fp
        self.fixups = []
        self.labels = {}

    def label(self, name):
        self.labels[name] = len(self.code)

    def emit(self, data):
        self.code.extend(data)

    def disp(self, prefix, target, base):
        self.emit(prefix)
        offset = len(self.code)
        self.emit(b"\0" * 4)
        self.fixups.append((offset, target, base, False))

    def branch(self, prefix, target):
        self.emit(prefix)
        offset = len(self.code)
        self.emit(b"\0" * 4)
        self.fixups.append((offset, target, None, True))

    def query(self, name):
        self.label("stub_" + name)
        self.emit(b"\x9c\x60")  # pushfd; pushad
        if self.preserve_fp:
            # Keep the original stack in EBP, then align an FXSAVE area.
            self.emit(bytes.fromhex("89e581ec1002000083e4f00fae0424"))
        self.emit(b"\xe8\0\0\0\0\x5b")  # get PIC base
        base = len(self.code) - 1
        self.disp(b"\x8d\x83", "dll_name", base)  # lea eax, DLL name
        self.emit(b"\x50")
        self.disp(b"\xff\x93", self.imports["GetModuleHandleA"], base)
        self.emit(b"\x85\xc0")
        self.branch(b"\x0f\x85", "loaded_" + name)
        self.disp(b"\x8d\x83", "dll_name", base)
        self.emit(b"\x50")
        self.disp(b"\xff\x93", self.imports["LoadLibraryA"], base)
        self.emit(b"\x85\xc0")
        self.branch(b"\x0f\x84", "failed_" + name)
        self.label("loaded_" + name)
        self.disp(b"\x8d\x8b", "name_" + name, base)
        self.emit(b"\x51\x50")
        self.disp(b"\xff\x93", self.imports["GetProcAddress"], base)
        self.emit(b"\x85\xc0")
        self.branch(b"\x0f\x84", "failed_" + name)
        if self.preserve_fp:
            self.emit(bytes.fromhex("0fae0c2489ec"))  # fxrstor [esp]; mov esp, ebp
        # pushad's saved-ESP slot is ignored by popad; use it for the jump target.
        self.emit(b"\x89\x44\x24\x0c\x61\x9d\xff\x64\x24\xe8")
        self.label("failed_" + name)
        self.emit(self.failure)

    def finish(self):
        self.label("dll_name")
        self.emit(self.dll.encode("ascii") + b"\0")
        for name in self.names:
            self.label("name_" + name)
            self.emit(name.encode("ascii") + b"\0")
        for offset, target, base, relative in self.fixups:
            target_rva = (self.section_rva + self.labels[target]
                          if isinstance(target, str) else target)
            from_rva = (self.section_rva + offset + 4 if relative
                        else self.section_rva + base)
            struct.pack_into("<i", self.code, offset, target_rva - from_rva)
        return bytes(self.code)


def build_dll(image):
    # Independently authored PEB-relative accessors. Decode only the operand
    # needed by the adapter from the user's hash-checked input at build time.
    entries = local_query_entries(image)
    pe = pefile.PE(data=image, fast_load=True)
    assembly = [".text"]
    for name, body in entries.values():
        if len(body) != 5 or body[0] not in (0xa0, 0xa1):
            raise ValueError("Unsupported query load encoding")
        offset = struct.unpack_from("<I", body, 1)[0] - pe.OPTIONAL_HEADER.ImageBase
        if offset < 0 or offset >= pe.OPTIONAL_HEADER.SizeOfImage:
            raise ValueError("Query global is outside the pinned image")
        opcode = "movzbl" if body[0] == 0xa0 else "movl"
        assembly.extend([f".globl _{name}", f"_{name}:",
                         "  movl %fs:0x30, %eax", "  movl 8(%eax), %eax",
                         f"  {opcode} {offset}(%eax), %eax", "  retl"])
    source = OVERLAY / "query_adapters.s"
    source.write_text("\n".join(assembly) + "\n")
    obj = OVERLAY / "mgr_wwise.obj"
    subprocess.run(["clang", "--target=i686-windows-gnu", "-c", str(source),
                    "-o", str(obj)], check=True)
    command = ["lld-link", "/dll", "/noentry", "/machine:x86", "/safeseh:no",
               "/nodefaultlib", "/out:" + str(OVERLAY / DLL)]
    command += ["/export:" + name for name, _ in QUERIES.values()]
    subprocess.run(command + [str(obj)], check=True)
    obj.unlink()
    import_library = OVERLAY / "mgr_wwise.lib"
    if import_library.exists():
        import_library.unlink()


def patch_exe(image, entries=None, *, dll=DLL, fail_fast=False, preserve_fp=False):
    if entries is None:
        entries = local_query_entries(image)
    pe = pefile.PE(data=image, fast_load=True)
    if pe.FILE_HEADER.Machine != 0x14c or pe.OPTIONAL_HEADER.Magic != 0x10b:
        raise ValueError("Expected a 32-bit x86 PE")
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"],
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    base = pe.OPTIONAL_HEADER.ImageBase
    imports = {entry.name.decode("ascii"): entry.address - base
               for desc in pe.DIRECTORY_ENTRY_IMPORT
               if desc.dll.lower() == b"kernel32.dll"
               for entry in desc.imports if entry.name}
    required = {"GetModuleHandleA", "LoadLibraryA", "GetProcAddress"}
    if not required <= imports.keys():
        raise ValueError("The EXE is missing a required existing import")
    section_rva = align(max(section.VirtualAddress + max(
        section.Misc_VirtualSize, section.SizeOfRawData)
        for section in pe.sections), pe.OPTIONAL_HEADER.SectionAlignment)
    failure = b"\x0f\x0b" if fail_fast else b"\x61\x9d\x31\xc0\xc3"
    bridge = Bridge(section_rva, imports, [name for name, _ in entries.values()],
                    dll, failure, preserve_fp)
    for name, _ in entries.values():
        bridge.query(name)
    payload = bridge.finish()
    raw_offset = align(len(image), pe.OPTIONAL_HEADER.FileAlignment)
    raw_size = align(len(payload), pe.OPTIONAL_HEADER.FileAlignment)
    header_offset = pe.sections[-1].get_file_offset() + 40
    first_raw_offset = min(section.PointerToRawData for section in pe.sections)
    if (header_offset + 40 > min(first_raw_offset, pe.OPTIONAL_HEADER.SizeOfHeaders)
            or any(image[header_offset:header_offset + 40])):
        raise ValueError("No unused PE section-header slot")
    result = bytearray(image)
    result.extend(b"\0" * (raw_offset + raw_size - len(result)))
    result[raw_offset:raw_offset + len(payload)] = payload
    patched_rvas = set()
    for va, (name, original) in entries.items():
        offset = pe.get_offset_from_rva(va - base)
        if image[offset:offset + len(original)] != original:
            raise ValueError(f"Unexpected original bytes at {va:08X}")
        target_rva = section_rva + bridge.labels["stub_" + name]
        if len(original) < 5:
            if len(original) < 2 or image[offset + len(original):offset + len(original) + 5] != b"\xcc" * 5:
                raise ValueError(f"No verified padding for short entry {va:08X}")
            result[offset:offset + 2] = b"\xeb" + bytes((len(original) - 2,))
            pad_rva = va - base + len(original)
            result[offset + len(original):offset + len(original) + 5] = (
                b"\xe9" + struct.pack("<i", target_rva - (pad_rva + 5)))
            patched_rvas.update(range(va - base, va - base + 2))
            patched_rvas.update(range(pad_rva, pad_rva + 5))
        else:
            result[offset:offset + 5] = b"\xe9" + struct.pack(
                "<i", target_rva - (va - base + 5))
            patched_rvas.update(range(va - base, va - base + 5))
    for block in pe.DIRECTORY_ENTRY_BASERELOC:
        for relocation in block.entries:
            if relocation.type == 3 and relocation.rva in patched_rvas:
                offset = relocation.struct.get_file_offset()
                struct.pack_into("<H", result, offset, relocation.struct.Data & 0x0fff)
    result[header_offset:header_offset + 40] = struct.pack(
        "<8sIIIIIIHHI", b".mgr\0\0\0\0", len(payload), section_rva,
        raw_size, raw_offset, 0, 0, 0, 0, 0x60000020)
    struct.pack_into("<H", result, pe.FILE_HEADER.get_field_absolute_offset(
        "NumberOfSections"), pe.FILE_HEADER.NumberOfSections + 1)
    struct.pack_into("<I", result, pe.OPTIONAL_HEADER.get_field_absolute_offset(
        "SizeOfImage"), align(section_rva + len(payload),
                              pe.OPTIONAL_HEADER.SectionAlignment))
    struct.pack_into("<I", result, pe.OPTIONAL_HEADER.get_field_absolute_offset(
        "SizeOfCode"), pe.OPTIONAL_HEADER.SizeOfCode + raw_size)
    return result


def link_game_files(overlay, game=EXE.parent):
    overlay.mkdir(parents=True, exist_ok=True)
    for name in ("GameData", "steam_api.dll", "steam_appid.txt"):
        link = overlay / name
        target = game / name
        if link.is_symlink() and link.resolve() == target.resolve():
            continue
        if link.exists() or link.is_symlink():
            raise SystemExit(f"Refusing to replace an existing overlay item: {link}")
        os.symlink(target, link, target_is_directory=target.is_dir())


def main():
    image = EXE.read_bytes()
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise SystemExit("Installed EXE differs from the pinned analysis image")
    link_game_files(OVERLAY)
    build_dll(image)
    patched = patch_exe(image)
    output = OVERLAY / EXE.name
    output.write_bytes(patched)
    probe = pefile.PE(str(output), fast_load=True)
    if len(probe.sections) != 7 or probe.sections[-1].Name.rstrip(b"\0") != b".mgr":
        raise SystemExit("Patched PE section was not parsed correctly")
    print(f"Built {output} ({len(patched)} bytes), {OVERLAY / DLL}")
    print(f"Original SHA-256: {EXPECTED_SHA256}")
    print(f"Overlay SHA-256: {hashlib.sha256(patched).hexdigest()}")


if __name__ == "__main__":
    main()
