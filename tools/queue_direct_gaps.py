#!/usr/bin/env python3
"""Queue executable direct-call targets missing from the saved catalog."""

import csv
import hashlib

import pefile

from verify_catalog import EXE, EXPECTED_SHA256, ROOT


DIRECTORY = ROOT / "analysis/catalog/full"


def rows(name):
    with (DIRECTORY / name).open(newline="") as source:
        return list(csv.DictReader(source, delimiter="\t"))


def main():
    image = EXE.read_bytes()
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise SystemExit("EXE SHA-256 differs from the analyzed binary")
    pe = pefile.PE(data=image, fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    known = {int(row["entry"], 16) for row in rows("functions.tsv")}
    queue_path = DIRECTORY / "pending.txt"
    existing = {int(line, 16) for line in queue_path.read_text().splitlines()}
    missing = set()
    for row in rows("direct_calls.tsv"):
        address = int(row["target"], 16)
        if address in known:
            continue
        section = pe.get_section_by_rva(address - base)
        if section is not None and section.Characteristics & 0x20000000:
            missing.add(address)
    queue = sorted(existing | missing)
    queue_path.write_text("".join(f"{address:08X}\n" for address in queue))
    print(f"Queued {len(queue)} executable direct-call targets "
          f"({len(missing)} absent from exported function entries)")


if __name__ == "__main__":
    main()
