#!/usr/bin/env python3
"""Create the first bounded Ghidra work queue from authenticated PE entries."""

import csv
import hashlib
import struct
from pathlib import Path

import pefile

from verify_catalog import EXE, EXPECTED_SHA256, ROOT


OUTPUT = ROOT / "analysis/catalog/full"


def main():
    image = EXE.read_bytes()
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise SystemExit("EXE SHA-256 differs from the analyzed binary")
    pe = pefile.PE(data=image, fast_load=True)
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"],
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_TLS"],
    ])
    base = pe.OPTIONAL_HEADER.ImageBase

    def executable(va):
        section = pe.get_section_by_rva(va - base)
        return section is not None and bool(section.Characteristics & 0x20000000)

    seeds = [(base + pe.OPTIONAL_HEADER.AddressOfEntryPoint, "pe_entry", "")]
    for symbol in pe.DIRECTORY_ENTRY_EXPORT.symbols:
        va = base + symbol.address
        if executable(va):
            name = symbol.name.decode("ascii", "replace") if symbol.name else ""
            seeds.append((va, "export", name))

    if hasattr(pe, "DIRECTORY_ENTRY_TLS"):
        callbacks = pe.DIRECTORY_ENTRY_TLS.struct.AddressOfCallBacks
        if callbacks:
            offset = pe.get_offset_from_rva(callbacks - base)
            for index in range(256):
                callback = struct.unpack_from("<I", image, offset + index * 4)[0]
                if callback == 0:
                    break
                if not executable(callback):
                    raise SystemExit(f"TLS callback outside executable image: {callback:08X}")
                seeds.append((callback, "tls_callback", str(index)))
            else:
                raise SystemExit("TLS callback table has no terminator within 256 entries")

    unique = {}
    for address, kind, name in seeds:
        unique.setdefault(address, []).append((kind, name))
    OUTPUT.mkdir(parents=True, exist_ok=True)
    with (OUTPUT / "seed_sources.tsv").open("w", newline="") as target:
        writer = csv.writer(target, delimiter="\t")
        writer.writerow(("entry", "source", "name"))
        for address in sorted(unique):
            for kind, name in unique[address]:
                writer.writerow((f"{address:08X}", kind, name))

    pending = OUTPUT / "pending.txt"
    if pending.exists():
        print(f"Preserved existing queue: {pending}")
    else:
        pending.write_text("".join(f"{address:08X}\n" for address in sorted(unique)))
    print(f"Seeded {len(unique)} executable entry addresses; "
          f"TLS callbacks: {sum(kind == 'tls_callback' for _, kind, _ in seeds)}")


if __name__ == "__main__":
    main()
