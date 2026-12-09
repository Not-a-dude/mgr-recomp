#!/usr/bin/env python3
"""Select executable AK/Wwise exports from the pinned Ghidra function catalog."""

import csv
import hashlib
from pathlib import Path

import pefile

from verify_catalog import EXE, EXPECTED_SHA256, ROOT


OUT = ROOT / "analysis/sdk/ak-exports"
FULL = ROOT / "analysis/catalog/full"


def read_rows(path):
    with path.open(newline="") as source:
        return list(csv.DictReader(source, delimiter="\t"))


def write_rows(path, columns, rows):
    with path.open("w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=columns, delimiter="\t")
        writer.writeheader()
        writer.writerows(rows)


def main():
    image = EXE.read_bytes()
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise SystemExit("Installed EXE differs from the pinned analysis image")
    pe = pefile.PE(data=image, fast_load=True)
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"]])
    exports = {}
    for item in pe.DIRECTORY_ENTRY_EXPORT.symbols:
        section = pe.get_section_by_rva(item.address)
        if item.name and section and section.Characteristics & 0x20000000:
            exports[f"{pe.OPTIONAL_HEADER.ImageBase + item.address:08X}"] = (
                item.name.decode("ascii"))
    if len(exports) != 206:
        raise SystemExit(f"Expected 206 executable exports, got {len(exports)}")
    functions = {row["entry"]: row for row in read_rows(FULL / "functions.tsv")}
    if not set(exports) <= functions.keys():
        raise SystemExit("Some PE exports are missing from the Ghidra catalog")
    selected = []
    for entry in sorted(exports):
        row = dict(functions[entry])
        if row["name"] != exports[entry]:
            raise SystemExit(f"Ghidra name differs from PE export: {entry}")
        selected.append(row)
    ranges = [row for row in read_rows(FULL / "function_ranges.tsv")
              if row["entry"] in exports]
    OUT.mkdir(parents=True, exist_ok=True)
    write_rows(OUT / "functions.tsv",
               ("entry", "thunk", "noreturn", "callconv", "name"), selected)
    write_rows(OUT / "function_ranges.tsv",
               ("entry", "start", "end_exclusive"), ranges)
    print(f"Selected {len(selected)} code exports and {len(ranges)} body ranges")


if __name__ == "__main__":
    main()
