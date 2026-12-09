#!/usr/bin/env python3
"""Find PE-relocated code pointer runs that may represent callback/vtables."""

import csv
import hashlib
import struct
from collections import Counter

import pefile

from verify_catalog import EXE, EXPECTED_SHA256, ROOT


OUTPUT = ROOT / "analysis/catalog/full"


def main():
    image = EXE.read_bytes()
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise SystemExit("EXE SHA-256 differs from the analyzed binary")
    pe = pefile.PE(data=image, fast_load=True)
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    base = pe.OPTIONAL_HEADER.ImageBase
    code = [section for section in pe.sections
            if section.Characteristics & 0x20000000]
    sources = [section for section in pe.sections
               if section.Name.rstrip(b"\0") in (b".rdata", b".data")]
    pointers = {}
    for block in pe.DIRECTORY_ENTRY_BASERELOC:
        for entry in block.entries:
            if entry.type != 3:
                continue
            source = next((section for section in sources
                           if section.VirtualAddress <= entry.rva <
                           section.VirtualAddress + section.SizeOfRawData - 3), None)
            if source is None:
                continue
            offset = (source.PointerToRawData + entry.rva -
                      source.VirtualAddress)
            target = struct.unpack_from("<I", image, offset)[0]
            if not any(base + section.VirtualAddress <= target <
                       base + section.VirtualAddress + section.Misc_VirtualSize
                       for section in code):
                continue
            pointers[base + entry.rva] = (target,
                source.Name.decode("ascii").rstrip("\0"))

    runs = []
    current = []
    for source in sorted(pointers):
        if current and source != current[-1] + 4:
            if len(current) >= 3:
                runs.append(current)
            current = []
        current.append(source)
    if len(current) >= 3:
        runs.append(current)

    OUTPUT.mkdir(parents=True, exist_ok=True)
    with (OUTPUT / "code_pointer_runs.tsv").open("w", newline="") as target:
        writer = csv.writer(target, delimiter="\t")
        writer.writerow(("run_start", "source", "target", "section", "run_length"))
        for run in runs:
            for source in run:
                address, section = pointers[source]
                writer.writerow((f"{run[0]:08X}", f"{source:08X}",
                                 f"{address:08X}", section, len(run)))
    counts = Counter(pointers[source][1] for source in pointers)
    print(f"Code pointers in raw .rdata/.data: {len(pointers)} {dict(counts)}")
    print(f"Runs of >=3 adjacent code pointers: {len(runs)}; "
          f"rows: {sum(map(len, runs))}; longest: "
          f"{max(map(len, runs), default=0)}")


if __name__ == "__main__":
    main()
