#!/usr/bin/env python3
"""Verify that the seed catalog still describes the licensed PE image."""

import csv
import hashlib
from pathlib import Path

import pefile


ROOT = Path(__file__).resolve().parents[1]
EXE = ROOT / "METAL GEAR RISING REVENGEANCE" / "METAL GEAR RISING REVENGEANCE.exe"
EXPECTED_SHA256 = "7174741f46ab4c222304b0f1b9291a2281d53368016347e65d2ea404ff07ad34"
CATALOG = ROOT / "analysis" / "catalog"


def rows(name):
    with (CATALOG / name).open(newline="") as source:
        return list(csv.DictReader(source, delimiter="\t"))


def verified_seed_ranges(image):
    digest = hashlib.sha256(image).hexdigest()
    if digest != EXPECTED_SHA256:
        raise SystemExit(f"Unexpected EXE SHA-256: {digest}")

    pe = pefile.PE(data=image, fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    functions = {int(row["entry"], 16): row for row in rows("functions.tsv")}
    ranges = []
    for row in rows("function_ranges.tsv"):
        entry, start, end = (int(row[key], 16) for key in
                             ("entry", "start", "end_exclusive"))
        if entry not in functions or not start <= entry < end:
            raise SystemExit(f"Invalid function range: {row}")
        rva = start - base
        section = pe.get_section_by_rva(rva)
        if section is None or not section.Characteristics & 0x20000000:
            raise SystemExit(f"Range is not in executable memory: {row}")
        if end - base > section.VirtualAddress + section.SizeOfRawData:
            raise SystemExit(f"Range extends beyond raw section bytes: {row}")
        offset = section.PointerToRawData + rva - section.VirtualAddress
        body = image[offset:offset + end - start]
        if len(body) != end - start:
            raise SystemExit(f"Truncated function range: {row}")
        ranges.append((start, end, entry, offset, body))

    for previous, current in zip(sorted(ranges), sorted(ranges)[1:]):
        if previous[1] > current[0]:
            raise SystemExit(f"Overlapping ranges: {previous[2]:08X}, {current[2]:08X}")
    if set(functions) != {entry for _, _, entry, _, _ in ranges}:
        raise SystemExit("Functions and ranges have different entries")
    if len(ranges) != len(functions):
        raise SystemExit("Seed lifter requires exactly one contiguous range per function")
    return sorted(ranges)


def main():
    ranges = verified_seed_ranges(EXE.read_bytes())
    for start, end, entry, offset, body in ranges:
        print(f"{entry:08X} VA={start:08X}..{end:08X} file=0x{offset:X} bytes={body.hex()}")
    print(f"Verified {len(ranges)} functions against SHA-256 {EXPECTED_SHA256}")


if __name__ == "__main__":
    main()
