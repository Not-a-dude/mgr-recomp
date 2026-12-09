#!/usr/bin/env python3
"""Verify bounded x86 switch table entries against PE relocations."""

import csv
import hashlib
import struct
from collections import Counter

import pefile

from verify_catalog import EXE, EXPECTED_SHA256, ROOT


DIRECTORY = ROOT / "analysis/catalog/full"


def main():
    image = EXE.read_bytes()
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise SystemExit("EXE SHA-256 differs from the analyzed binary")
    pe = pefile.PE(data=image, fast_load=True)
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    base = pe.OPTIONAL_HEADER.ImageBase
    relocated = {entry.rva for block in pe.DIRECTORY_ENTRY_BASERELOC
                 for entry in block.entries if entry.type == 3}
    with (DIRECTORY / "simple_switch_candidates.tsv").open(newline="") as source:
        candidates = list(csv.DictReader(source, delimiter="\t"))
    outcomes = Counter()
    target_rows = []
    status_rows = []
    seen = set()
    for row in candidates:
        source = int(row["source"], 16)
        compare = int(row["cmp_va"], 16)
        guard = int(row["guard_va"], 16)
        table = int(row["table_va"], 16)
        count = int(row["entries"])
        if source in seen:
            reason = "duplicate_source"
        else:
            seen.add(source)
            reason = "verified"
            if not compare < guard < source or source - compare > 64:
                reason = "guard_distance"
            elif not 1 <= count <= 1024:
                reason = "table_size"
            else:
                targets = []
                for index in range(count):
                    va = table + index * 4
                    rva = va - base
                    section = pe.get_section_by_rva(rva)
                    if (section is None or
                        rva + 4 > section.VirtualAddress + section.SizeOfRawData or
                        rva not in relocated):
                        reason = "missing_table_relocation"
                        break
                    offset = section.PointerToRawData + rva - section.VirtualAddress
                    target = struct.unpack_from("<I", image, offset)[0]
                    target_section = pe.get_section_by_rva(target - base)
                    if (target_section is None or
                        not target_section.Characteristics & 0x20000000 or
                        target - base >= target_section.VirtualAddress +
                        target_section.Misc_VirtualSize):
                        reason = "non_code_target"
                        break
                    targets.append((index, va, target))
                if reason == "verified":
                    target_rows.extend((row["function_entry"], row["source"],
                                        f"{slot:08X}", index, f"{target:08X}")
                                       for index, slot, target in targets)
        outcomes[reason] += 1
        status_rows.append((row["function_entry"], row["source"],
                            row["table_va"], count, reason))

    with (DIRECTORY / "verified_switch_targets.tsv").open("w", newline="") as out:
        writer = csv.writer(out, delimiter="\t")
        writer.writerow(("function_entry", "source", "slot", "index", "target"))
        writer.writerows(target_rows)
    with (DIRECTORY / "switch_table_status.tsv").open("w", newline="") as out:
        writer = csv.writer(out, delimiter="\t")
        writer.writerow(("function_entry", "source", "table_va", "entries", "status"))
        writer.writerows(status_rows)
    print(f"Switch candidates: {len(candidates)}; verified targets: {len(target_rows)}")
    print("Outcomes:", dict(outcomes))


if __name__ == "__main__":
    main()
