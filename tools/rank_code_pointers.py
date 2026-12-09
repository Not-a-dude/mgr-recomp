#!/usr/bin/env python3
"""Rank relocated code targets for bounded Ghidra function validation."""

import csv
from collections import defaultdict

from verify_catalog import ROOT


DIRECTORY = ROOT / "analysis/catalog/full"


def main():
    with (DIRECTORY / "code_pointer_runs.tsv").open(newline="") as source:
        rows = list(csv.DictReader(source, delimiter="\t"))
    with (DIRECTORY / "functions.tsv").open(newline="") as source:
        known = {int(row["entry"], 16)
                 for row in csv.DictReader(source, delimiter="\t")}
    with (DIRECTORY / "function_ranges.tsv").open(newline="") as source:
        bodies = sorted((int(row["start"], 16), int(row["end_exclusive"], 16))
                        for row in csv.DictReader(source, delimiter="\t"))

    targets = defaultdict(lambda: {"sources": set(), "runs": set(),
                               "max_run": 0, "rdata": 0, "data": 0})
    for row in rows:
        address = int(row["target"], 16)
        target = targets[address]
        target["sources"].add(int(row["source"], 16))
        target["runs"].add(int(row["run_start"], 16))
        target["max_run"] = max(target["max_run"], int(row["run_length"]))
        target["rdata" if row["section"] == ".rdata" else "data"] += 1

    candidates = []
    body_index = 0
    for address in sorted(targets):
        if address in known:
            continue
        while body_index < len(bodies) and bodies[body_index][1] <= address:
            body_index += 1
        if body_index < len(bodies) and bodies[body_index][0] <= address:
            continue
        target = targets[address]
        if address % 16 != 0:
            continue
        candidates.append((address, target))
    candidates.sort(key=lambda item: (
        -len(item[1]["sources"]), -item[1]["rdata"],
        -len(item[1]["runs"]), item[0]))

    with (DIRECTORY / "pointer_candidates.tsv").open("w", newline="") as target:
        writer = csv.writer(target, delimiter="\t")
        writer.writerow(("entry", "references", "rdata_references",
                         "data_references", "runs", "max_run_length"))
        for address, facts in candidates:
            writer.writerow((f"{address:08X}", len(facts["sources"]),
                             facts["rdata"], facts["data"],
                             len(facts["runs"]), facts["max_run"]))
    print(f"Ranked {len(candidates)} aligned, not-yet-cataloged code pointers")
    print("Top targets:", ", ".join(
        f"{address:08X}({len(facts['sources'])})"
        for address, facts in candidates[:10]))


if __name__ == "__main__":
    main()
