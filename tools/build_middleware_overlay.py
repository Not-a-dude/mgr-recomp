#!/usr/bin/env python3
"""Build local x86 middleware DLLs and a routed copy of a supplied Steam EXE."""

import argparse
import csv
import hashlib
import json
import os
import struct
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory

import pefile

from build_x86_overlay import align, link_game_files
from verify_catalog import EXE, EXPECTED_SHA256, ROOT


MODULES = ("havok", "cri", "wwise")
PAGE = 4096


def run(*arguments):
    subprocess.run(arguments, check=True)


def add_imports(image, pe):
    """Extend the original import list without changing its existing IAT slots."""
    imports = pe.OPTIONAL_HEADER.DATA_DIRECTORY[1]
    old = []
    cursor = imports.VirtualAddress
    while descriptor := pe.get_data(cursor, 20):
        if descriptor == bytes(20):
            break
        old.append(descriptor)
        cursor += 20
    else:
        raise ValueError("Truncated original import descriptors")
    rva = align(max(section.VirtualAddress + max(section.Misc_VirtualSize,
                                                  section.SizeOfRawData)
                    for section in pe.sections), pe.OPTIONAL_HEADER.SectionAlignment)
    payload = bytearray((len(old) + len(MODULES) + 1) * 20)
    for index, descriptor in enumerate(old):
        payload[index * 20:index * 20 + 20] = descriptor

    def append(data, alignment=1):
        payload.extend(bytes(align(len(payload), alignment) - len(payload)))
        offset = len(payload)
        payload.extend(data)
        return rva + offset

    for index, name in enumerate(MODULES, len(old)):
        dll_name = append(f"mgr_{name}.dll\0".encode("ascii"))
        symbol = append(b"\0\0mw_present\0", 2)
        lookup = append(struct.pack("<II", symbol, 0), 4)
        iat = append(struct.pack("<II", symbol, 0), 4)
        struct.pack_into("<IIIII", payload, index * 20, lookup, 0, 0, dll_name, iat)

    result = bytearray(image)
    header_offset = pe.sections[-1].get_file_offset() + 40
    first_raw = min(section.PointerToRawData for section in pe.sections)
    if header_offset + 40 > min(first_raw, pe.OPTIONAL_HEADER.SizeOfHeaders):
        raise ValueError("No available PE section header")
    if any(result[header_offset:header_offset + 40]):
        raise ValueError("PE section-header slot is in use")
    file_alignment = pe.OPTIONAL_HEADER.FileAlignment
    raw_offset = align(len(result), file_alignment)
    raw_size = align(len(payload), file_alignment)
    result.extend(bytes(raw_offset + raw_size - len(result)))
    result[raw_offset:raw_offset + len(payload)] = payload
    result[header_offset:header_offset + 40] = struct.pack(
        "<8sIIIIIIHHI", b".mwimp\0\0", len(payload), rva, raw_size,
        raw_offset, 0, 0, 0, 0, 0xc0000040)
    struct.pack_into("<H", result, pe.FILE_HEADER.get_field_absolute_offset("NumberOfSections"),
                     pe.FILE_HEADER.NumberOfSections + 1)
    struct.pack_into("<I", result, pe.OPTIONAL_HEADER.get_field_absolute_offset("SizeOfImage"),
                     align(rva + len(payload), pe.OPTIONAL_HEADER.SectionAlignment))
    struct.pack_into("<I", result,
                     pe.OPTIONAL_HEADER.get_field_absolute_offset("SizeOfInitializedData"),
                     pe.OPTIONAL_HEADER.SizeOfInitializedData + raw_size)
    struct.pack_into("<II", result, imports.get_file_offset(), rva,
                     (len(old) + len(MODULES) + 1) * 20)
    return result


def prepare_manifest(pe, specification):
    text = next(section for section in pe.sections if section.Name.rstrip(b"\0") == b".text")
    base = pe.OPTIONAL_HEADER.ImageBase
    start = base + text.VirtualAddress
    size = text.Misc_VirtualSize
    owners = [0] * ((size + PAGE - 1) // PAGE)
    ranges = []
    for item in specification["ranges"]:
        owner = MODULES.index(item["module"]) + 1
        begin, end = (int(item[key], 0) for key in ("start", "end"))
        if not start <= begin < end <= start + size:
            raise ValueError(f"Range outside .text: {item}")
        first = (begin - start) // PAGE
        last = (end - start + PAGE - 1) // PAGE
        for page in range(first, last):
            if owners[page] not in (0, owner):
                raise ValueError(f"Conflicting module ownership on page {start + page * PAGE:#x}")
            owners[page] = owner
        ranges.append(item)
    if set(owners) != {0, 1, 2, 3}:
        raise ValueError("The manifest must assign pages to all three modules")
    relocations = []
    for block in pe.DIRECTORY_ENTRY_BASERELOC:
        for entry in block.entries:
            if text.VirtualAddress <= entry.rva < text.VirtualAddress + size:
                if entry.type == 0:
                    continue
                if entry.type != 3 or entry.rva + 4 > text.VirtualAddress + size:
                    raise ValueError(f"Unsupported text relocation {entry.rva:#x}")
                relocations.append(entry.rva - text.VirtualAddress)
    return text, owners, relocations, ranges


def header(text, owners, relocations, pointer_relocations=(), direct_calls=()):
    lines = [f"#define MW_TEXT_RVA {text.VirtualAddress}u",
             f"#define MW_TEXT_SIZE {text.Misc_VirtualSize}u",
             f"#define MW_PAGE_COUNT {len(owners)}u",
             f"#define MW_RELOCATION_COUNT {len(relocations)}u",
             f"#define MW_POINTER_RELOCATION_COUNT {len(pointer_relocations)}u",
             f"#define MW_DIRECT_CALL_COUNT {len(direct_calls)}u",
             "static const unsigned char mw_page_owner[] = {"]
    for index in range(0, len(owners), 64):
        lines.append("  " + ",".join(map(str, owners[index:index + 64])) + ",")
    lines += ["};", "static const unsigned int mw_text_relocations[] = {"]
    for index in range(0, len(relocations), 16):
        lines.append("  " + ",".join(map(str, relocations[index:index + 16])) + ",")
    lines.extend(["};", "static const unsigned int mw_pointer_relocations[] = {"])
    lines.extend(f"  {rva}," for rva in pointer_relocations)
    if not pointer_relocations:
        lines.append("  0,")
    lines.extend(["};", "struct MwCall { unsigned int source, target; };",
                  "static const struct MwCall mw_direct_calls[] = {"])
    lines.extend(f"  {{{source}, {target}}}," for source, target in direct_calls)
    if not direct_calls:
        lines.append("  {0, 0},")
    return "\n".join(lines + ["};", ""])


def fast_bindings(pe, image, text, owners, validated_slots):
    base = pe.OPTIONAL_HEADER.ImageBase
    text_start = base + text.VirtualAddress
    text_end = text_start + text.Misc_VirtualSize

    def owner(address):
        return owners[(address - text_start) // PAGE] if text_start <= address < text_end else 0

    pointers = []
    slots = {int(address, 0) if address.lower().startswith("0x") else int(address, 16)
             for address in validated_slots}
    seh_handlers = set()
    config = getattr(pe, "DIRECTORY_ENTRY_LOAD_CONFIG", None)
    if config and config.struct.SEHandlerCount:
        table = config.struct.SEHandlerTable - base
        seh_handlers = {base + struct.unpack("<I", pe.get_data(table + index * 4, 4))[0]
                        for index in range(config.struct.SEHandlerCount)}
    for block in pe.DIRECTORY_ENTRY_BASERELOC:
        for entry in block.entries:
            if entry.type == 3:
                # SEH scope tables must retain canonical main-image addresses.
                # Rebind data only at validated vtable and switch slots.
                if not (text.VirtualAddress <= entry.rva < text.VirtualAddress + text.Misc_VirtualSize
                        or base + entry.rva in slots):
                    continue
                data = pe.get_data(entry.rva, 4)
                if len(data) != 4:
                    raise ValueError(f"Truncated image relocation at {entry.rva:#x}")
                target = struct.unpack("<I", data)[0]
                if target not in seh_handlers and owner(target):
                    pointers.append(entry.rva)
    calls = []
    catalog = ROOT / "analysis/catalog/full/direct_calls.tsv"
    with catalog.open() as source:
        for row in csv.DictReader(source, delimiter="\t"):
            address, target = (int(row[key], 16) for key in ("source", "target"))
            if not (owner(address) or owner(target)):
                continue
            if not text_start <= address < address + 5 <= text_end:
                raise ValueError(f"Call source outside .text at {address:#x}")
            offset = text.PointerToRawData + address - text_start
            raw = image[offset:offset + 5]
            if raw[0] != 0xe8 or (address + 5 + struct.unpack_from("<i", raw, 1)[0]) & 0xffffffff != target:
                raise ValueError(f"Call catalog differs from input bytes at {address:#x}")
            calls.append((address - base, target - base))
    return sorted(set(pointers)), sorted(set(calls))


def build(args):
    game = args.game_dir.resolve(strict=True)
    original = game / EXE.name
    image = original.read_bytes()
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise ValueError("Unsupported input EXE SHA-256")
    specification = json.loads(args.manifest.read_text())
    if specification["exe_sha256"] != EXPECTED_SHA256:
        raise ValueError("Manifest hash differs from the input EXE")
    output = args.output.resolve()
    if output.exists() or output.is_symlink():
        raise ValueError(f"Output already exists: {output}")
    output.parent.mkdir(parents=True, exist_ok=True)
    pe = pefile.PE(data=image, fast_load=True)
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY[name] for name in (
        "IMAGE_DIRECTORY_ENTRY_IMPORT", "IMAGE_DIRECTORY_ENTRY_BASERELOC",
        "IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG")])
    text, owners, relocations, ranges = prepare_manifest(pe, specification)
    pointers, calls = fast_bindings(pe, image, text, owners,
                                   specification.get("validated_vtable_slots", []) +
                                   specification.get("validated_switch_slots", []))

    with TemporaryDirectory(prefix=".middleware-", dir=output.parent) as temp:
        work = Path(temp)
        staging = work / "output"
        link_game_files(staging, game)
        (work / "middleware_pages.h").write_text(header(text, owners, relocations, pointers, calls))
        (work / "text.bin").write_bytes(image[text.PointerToRawData:
                                                   text.PointerToRawData + text.Misc_VirtualSize])
        source = work / "code.s"
        assembly = ['.def @feat.00; .scl 3; .type 0; .endef', '.set @feat.00, 1',
                    '.section .mwcode,"dr"', '.p2align 12', '.globl _mw_code',
                    '_mw_code:', '.incbin "text.bin"']
        config = getattr(pe, "DIRECTORY_ENTRY_LOAD_CONFIG", None)
        if config and config.struct.SEHandlerCount:
            address = config.struct.SEHandlerTable - pe.OPTIONAL_HEADER.ImageBase
            for index in range(config.struct.SEHandlerCount):
                handler = struct.unpack("<I", pe.get_data(address + index * 4, 4))[0]
                offset = handler - text.VirtualAddress
                if not 0 <= offset < text.Misc_VirtualSize:
                    raise ValueError(f"SEH handler outside .text at {handler:#x}")
                symbol = f"_mw_seh_{index}"
                assembly.extend([f".set {symbol}, _mw_code + {offset}", f".safeseh {symbol}"])
        source.write_text("\n".join(assembly) + "\n")
        code = work / "code.obj"
        run("clang", "--target=i686-windows-gnu", "-c", source, "-Wa,-I," + str(work),
            "-o", code)
        flags = ["--target=i686-windows-gnu", "-march=i686", "-O2", "-ffreestanding",
                 "-fno-builtin", "-Wall", "-Wextra", "-Werror", "-I", str(work)]
        runtime = work / "runtime.obj"
        run("clang", *flags, "-c", ROOT / "tools/middleware_runtime.c", "-o", runtime)
        library = work / "middleware.lib"
        run("lld-link", "/dll", "/machine:x86", "/safeseh:no", "/nodefaultlib",
            "/entry:DllMain", "/out:" + str(staging / "mgr_middleware.dll"),
            "/implib:" + str(library), "/export:mw_register", "/export:mw_transition_count",
            runtime, args.kernel32)
        for owner, name in enumerate(MODULES, 1):
            obj = work / f"{name}.obj"
            run("clang", *flags, f"-DMW_OWNER={owner}",
                f"-DMW_TEXT_SIZE={text.Misc_VirtualSize}", "-c",
                ROOT / "tools/middleware_module.c", "-o", obj)
            run("lld-link", "/dll", "/machine:x86", "/safeseh", "/nodefaultlib",
                "/entry:DllMain", "/export:mw_present", "/noimplib",
                "/out:" + str(staging / f"mgr_{name}.dll"),
                obj, code, library)
        patched = add_imports(image, pe)
        (staging / EXE.name).write_bytes(patched)
        (staging / "source-exe").symlink_to(original)
        specification["transport"] = "x86-text-mirrors-with-execute-routing"
        specification["fast_bindings"] = {"image_pointer_operands": len(pointers),
                                            "direct_call_sites": len(calls)}
        specification["modules"] = {
            name: {"pages": owners.count(owner), "bytes": owners.count(owner) * PAGE}
            for owner, name in enumerate(MODULES, 1)
        }
        (staging / "middleware-manifest.json").write_text(json.dumps(specification, indent=2) + "\n")
        staging.rename(output)
    print(f"Built {output}")
    for name, details in specification["modules"].items():
        print(f"{name}: {details['pages']} routed pages, {details['bytes']} bytes")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game_dir", type=Path)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--output", type=Path, default=ROOT / "overlay/middleware")
    parser.add_argument("--kernel32", type=Path,
                        default=Path("/usr/lib/wine/i386-windows/libkernel32.a"))
    args = parser.parse_args()
    # Keep at least two logical CPUs outside the builder's inherited affinity.
    available = sorted(os.sched_getaffinity(0))
    if len(available) > 2:
        os.sched_setaffinity(0, available[:-2])
    os.nice(15)
    try:
        build(args)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
