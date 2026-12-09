#!/usr/bin/env python3
"""Catalogue relocated MSVC x86 RTTI vtables in a user-supplied PE."""

import argparse
import csv
import json
import re
import struct
import sys
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path

import pefile


TYPE_NAME = re.compile(rb"\.\?A[UV][ -~]{1,280}@@\x00")
HAVOK_NAME = re.compile(r"\.\?A[UV]hk[A-Za-z0-9]*[A-Z][A-Za-z0-9_]*@@")
EXECUTE = 0x20000000


@dataclass(frozen=True)
class Vtable:
    address: int
    locator: int
    descriptor: int
    name: str
    slots: tuple[int, ...]

    @property
    def havok(self):
        return HAVOK_NAME.fullmatch(self.name) is not None


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def catalog(data):
    pe = pefile.PE(data=data, fast_load=True)
    if pe.FILE_HEADER.Machine != 0x14C or pe.OPTIONAL_HEADER.Magic != 0x10B:
        raise ValueError("Expected a 32-bit x86 PE")
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    if not hasattr(pe, "DIRECTORY_ENTRY_BASERELOC"):
        raise ValueError("PE has no base relocation table")

    base = pe.OPTIONAL_HEADER.ImageBase
    data_sections = [section for section in pe.sections if not section.Characteristics & EXECUTE]
    executable_ranges = [(base + section.VirtualAddress,
                          base + section.VirtualAddress + section.SizeOfRawData)
                         for section in pe.sections if section.Characteristics & EXECUTE]
    data_relocations = {}
    for block in pe.DIRECTORY_ENTRY_BASERELOC:
        for entry in block.entries:
            if entry.type != pefile.RELOCATION_TYPE["IMAGE_REL_BASED_HIGHLOW"]:
                continue
            section = pe.get_section_by_rva(entry.rva)
            if section is None or section.Characteristics & EXECUTE:
                continue
            relative = entry.rva - section.VirtualAddress
            offset = section.PointerToRawData + relative
            if 0 <= relative <= section.SizeOfRawData - 4 and offset + 4 <= len(data):
                data_relocations[base + entry.rva] = u32(data, offset)

    references = defaultdict(list)
    for address, target in data_relocations.items():
        references[target].append(address)

    descriptors = {}
    for section in data_sections:
        start = section.PointerToRawData
        end = start + section.SizeOfRawData
        for match in TYPE_NAME.finditer(data, start + 8, end):
            # TypeDescriptor starts with the type_info vftable pointer and spare word.
            address = base + section.VirtualAddress + match.start() - start - 8
            if data_relocations.get(address) in data_relocations:
                descriptors[address] = match.group()[:-1].decode("ascii")

    tables = {}
    for descriptor, name in descriptors.items():
        for reference in references[descriptor]:
            # The x86 Complete Object Locator references the descriptor at +12.
            locator = reference - 12
            section = pe.get_section_by_rva(locator - base)
            if section is None or section.Characteristics & EXECUTE:
                continue
            relative = locator - base - section.VirtualAddress
            start = section.PointerToRawData + relative
            if not 0 <= relative <= section.SizeOfRawData - 20 or start + 20 > len(data):
                continue
            signature, offset, constructor_offset = struct.unpack_from("<III", data, start)
            if signature or offset > 0x100000 or constructor_offset > 0x100000:
                continue

            hierarchy = data_relocations.get(locator + 16)
            if not valid_hierarchy(pe, data, hierarchy, descriptor, descriptors, data_relocations):
                continue
            for locator_reference in references[locator]:
                address = locator_reference + 4
                slots = []
                slot_address = address
                while (target := data_relocations.get(slot_address)) is not None:
                    if not any(start <= target < end for start, end in executable_ranges):
                        break
                    slots.append(target)
                    slot_address += 4
                if slots:
                    tables[address] = Vtable(address, locator, descriptor, name, tuple(slots))
    return sorted(tables.values(), key=lambda table: table.address)


def valid_hierarchy(pe, data, address, descriptor, descriptors, relocations):
    if address is None:
        return False
    rva = address - pe.OPTIONAL_HEADER.ImageBase
    section = pe.get_section_by_rva(rva)
    if section is None or section.Characteristics & EXECUTE:
        return False
    relative = rva - section.VirtualAddress
    start = section.PointerToRawData + relative
    if not 0 <= relative <= section.SizeOfRawData - 16 or start + 16 > len(data):
        return False
    signature, attributes, count = struct.unpack_from("<III", data, start)
    base_array = relocations.get(address + 12)
    if signature or attributes > 15 or not 0 < count <= 1024 or base_array is None:
        return False
    base_types = [relocations.get(relocations.get(base_array + index * 4)) for index in range(count)]
    return base_types[0] == descriptor and all(base_type in descriptors for base_type in base_types)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pe", type=Path, help="user-supplied 32-bit x86 PE file")
    parser.add_argument("--format", choices=("summary", "tsv"), default="summary",
                        help="JSON summary or one TSV row per Havok vtable slot")
    args = parser.parse_args()
    try:
        tables = catalog(args.pe.read_bytes())
    except (OSError, ValueError, pefile.PEFormatError) as error:
        parser.exit(1, f"{error}\n")

    havok = [table for table in tables if table.havok]
    other_targets = {target for table in tables if not table.havok for target in table.slots}
    if args.format == "tsv":
        writer = csv.writer(sys.stdout, delimiter="\t", lineterminator="\n")
        writer.writerow(("vtable_va", "locator_va", "type_descriptor_va",
                         "msvc_type", "slot", "target_va", "shared_with_other_tables"))
        for table in havok:
            for slot, target in enumerate(table.slots):
                writer.writerow((f"{table.address:08X}", f"{table.locator:08X}",
                                 f"{table.descriptor:08X}", table.name, slot,
                                 f"{target:08X}", int(target in other_targets)))
        return

    targets = {target for table in havok for target in table.slots}
    result = {
        "rtti_vtables": len(tables),
        "havok_named_types": len({table.name for table in havok}),
        "havok_vtables": len(havok),
        "havok_slots": sum(len(table.slots) for table in havok),
        "havok_vtable_targets": len(targets),
        "shared_with_other_tables": len(targets & other_targets),
        "exclusive_to_havok_named_tables": len(targets - other_targets),
    }
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
