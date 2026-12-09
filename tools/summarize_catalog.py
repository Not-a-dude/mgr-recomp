#!/usr/bin/env python3
"""Summarize the current function, call, switch, and code-pointer catalogs."""

import csv
import hashlib
import json
import struct
from collections import Counter, defaultdict

import pefile

from verify_catalog import EXE, EXPECTED_SHA256, ROOT


DIRECTORY = ROOT / "analysis/catalog/full"


def rows(name):
    with (DIRECTORY / name).open(newline="") as source:
        return list(csv.DictReader(source, delimiter="\t"))


def main():
    image = EXE.read_bytes()
    digest = hashlib.sha256(image).hexdigest()
    if digest != EXPECTED_SHA256:
        raise SystemExit("EXE SHA-256 differs from the analyzed binary")
    pe = pefile.PE(data=image, fast_load=True)
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    base = pe.OPTIONAL_HEADER.ImageBase
    code = [section for section in pe.sections
            if section.Characteristics & 0x20000000]
    functions = rows("functions.tsv")
    ranges = rows("function_ranges.tsv")
    calls = rows("direct_calls.tsv")
    indirect = rows("indirect_flows.tsv")
    pointers = rows("code_pointer_runs.tsv")
    vptr_stores = rows("vptr_stores.tsv")
    switches = rows("switch_table_status.tsv")
    switch_targets = rows("verified_switch_targets.tsv")
    known = {int(row["entry"], 16) for row in functions}
    size = sum(int(row["end_exclusive"], 16) - int(row["start"], 16)
               for row in ranges)
    direct_missing = {int(row["target"], 16) for row in calls} - known
    bodies = sorted((int(row["start"], 16), int(row["end_exclusive"], 16))
                    for row in ranges)
    outside = []
    cursor = 0
    for address in sorted(direct_missing):
        while cursor < len(bodies) and bodies[cursor][1] <= address:
            cursor += 1
        if cursor >= len(bodies) or bodies[cursor][0] > address:
            outside.append(address)

    run_lengths = {int(row["run_start"], 16): int(row["run_length"])
                   for row in pointers}
    run_targets = defaultdict(set)
    vptr_tables = {int(row["table_va"], 16) for row in vptr_stores}
    for row in pointers:
        run_targets[int(row["run_start"], 16)].add(int(row["target"], 16))
    vtable_methods = []
    for row in pointers:
        table = int(row["run_start"], 16)
        if table in vptr_tables:
            source = int(row["source"], 16)
            target = int(row["target"], 16)
            vtable_methods.append((f"{table:08X}", (source - table) // 4,
                                   f"{target:08X}", int(target in known)))
    with (DIRECTORY / "vtable_methods.tsv").open("w", newline="") as out:
        writer = csv.writer(out, delimiter="\t")
        writer.writerow(("table_va", "slot", "target", "known_function_entry"))
        writer.writerows(vtable_methods)
    text_refs = Counter()
    for block in pe.DIRECTORY_ENTRY_BASERELOC:
        for entry in block.entries:
            if entry.type != 3:
                continue
            section = pe.get_section_by_rva(entry.rva)
            if (section is None or not section.Characteristics & 0x20000000 or
                entry.rva + 4 > section.VirtualAddress + section.SizeOfRawData):
                continue
            offset = section.PointerToRawData + entry.rva - section.VirtualAddress
            target = struct.unpack_from("<I", image, offset)[0]
            if target in run_lengths:
                text_refs[target] += 1
    with (DIRECTORY / "pointer_run_candidates.tsv").open("w", newline="") as out:
        writer = csv.writer(out, delimiter="\t")
        writer.writerow(("run_start", "entries", "distinct_targets",
                         "text_references", "classification"))
        for address in sorted(run_lengths):
            writer.writerow((f"{address:08X}", run_lengths[address],
                             len(run_targets[address]), text_refs[address],
                             "observed_vptr_store" if address in vptr_tables
                             else "referenced_code_pointer_run" if text_refs[address]
                             else "unreferenced_code_pointer_run"))

    report = {
        "exe_sha256": digest,
        "executable_virtual_bytes": sum(section.Misc_VirtualSize for section in code),
        "function_entries": len(functions),
        "function_body_ranges": len(ranges),
        "function_body_bytes_sum": size,
        "direct_call_edges": len(calls),
        "direct_targets_without_entry": len(direct_missing),
        "direct_targets_outside_known_bodies": len(outside),
        "indirect_calls": sum(row["kind"] == "call" for row in indirect),
        "indirect_jumps": sum(row["kind"] == "jump" for row in indirect),
        "indirect_sites_with_resolved_references": sum(
            row["resolved"] == "1" for row in indirect),
        "simple_switch_candidates": len(switches),
        "structurally_verified_switches": sum(
            row["status"] == "verified" for row in switches),
        "structurally_verified_switch_entries": len(switch_targets),
        "code_pointer_runs": len(run_lengths),
        "code_pointer_runs_referenced_from_text": len(text_refs),
        "code_pointer_rows": len(pointers),
        "code_pointer_rows_to_known_entries": sum(
            int(row["target"], 16) in known for row in pointers),
        "observed_vptr_store_sites": len(vptr_stores),
        "pointer_runs_with_observed_vptr_store": len(vptr_tables),
        "vtable_method_slots": len(vtable_methods),
        "vtable_unique_method_targets": len({row[2] for row in vtable_methods}),
        "limitations": [
            "Function catalog is not a complete disassembly of executable bytes.",
            "Observed vptr stores identify table installation, but C++ types and inheritance are unknown.",
            "Other pointer runs are not proven C++ vtables; RTTI-backed runs were not found.",
            "Switch targets are validated as relocated code pointers, not yet as decoded instructions.",
            "Indirect calls and remaining jumps require separate target resolution.",
        ],
    }
    (DIRECTORY / "summary.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
