#!/usr/bin/env python3
"""Queue unaligned relocated targets outside the current function bodies."""

import csv
from collections import Counter

from verify_catalog import ROOT


DIRECTORY = ROOT / "analysis/catalog/full"


def main():
    with (DIRECTORY / "functions.tsv").open(newline="") as source:
        known = {int(row["entry"], 16)
                 for row in csv.DictReader(source, delimiter="\t")}
    with (DIRECTORY / "function_ranges.tsv").open(newline="") as source:
        bodies = sorted((int(row["start"], 16), int(row["end_exclusive"], 16))
                        for row in csv.DictReader(source, delimiter="\t"))
    with (DIRECTORY / "code_pointer_runs.tsv").open(newline="") as source:
        counts = Counter(int(row["target"], 16)
                         for row in csv.DictReader(source, delimiter="\t"))
    remaining = []
    index = 0
    for address, references in sorted(counts.items()):
        if address % 16 == 0 or address in known:
            continue
        while index < len(bodies) and bodies[index][1] <= address:
            index += 1
        if index < len(bodies) and bodies[index][0] <= address:
            continue
        remaining.append((address, references))
    remaining.sort(key=lambda entry: (-entry[1], entry[0]))
    with (DIRECTORY / "unaligned_candidates.tsv").open("w", newline="") as target:
        writer = csv.writer(target, delimiter="\t")
        writer.writerow(("entry", "references"))
        for address, references in remaining:
            writer.writerow((f"{address:08X}", references))
    print(f"Queued {len(remaining)} unaligned pointers outside known functions")


if __name__ == "__main__":
    main()
