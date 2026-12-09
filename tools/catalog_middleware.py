#!/usr/bin/env python3
"""Extend middleware envelopes with SDK RTTI methods and report boundary gaps."""

import argparse
import bisect
import csv
import hashlib
import json
import os
import re
import subprocess
from collections import Counter, defaultdict
from pathlib import Path

import pefile

from catalog_havok_rtti import catalog
from verify_catalog import EXPECTED_SHA256, ROOT


PAGE = 4096


def sdk_owner(name):
    if re.search(r"(?:^\.\?A[UV](?:\?\$)?hk|@hk[A-Za-z])", name):
        return "havok"
    if re.search(r"^\.\?A[UV]Cri", name):
        return "cri"
    if re.search(r"^\.\?A[UV](?:CAk|IAk)|@AK@@", name):
        return "wwise"
    return None


def rows(path):
    with path.open() as source:
        return list(csv.DictReader(source, delimiter="\t"))


def align_execution_boundaries(exe, image, pe, text, pages, bodies, instruction_seeds):
    """Carry adjacent glue when an instruction crosses an ownership boundary."""
    base = pe.OPTIONAL_HEADER.ImageBase
    first = base + text.VirtualAddress
    end = first + text.Misc_VirtualSize
    ranges = sorted((start, stop) for spans in bodies.values() for start, stop in spans)
    starts = [span[0] for span in ranges]
    cache = {}

    def inspect(address):
        if address in cache:
            return cache[address]
        position = bisect.bisect_right(starts, address - 1) - 1
        begin = None
        if position >= 0 and ranges[position][1] > address:
            begin = ranges[position][0]
        anchors = [seed for seed in instruction_seeds if address - PAGE <= seed < address]
        if anchors:
            begin = max(anchors)
        if begin is None:
            low = max(first, address - PAGE)
            data = image[text.PointerToRawData + low - first:
                         text.PointerToRawData + address - first + 16]
            matches = [match for match in re.finditer(b"\xcc{2,}", data)
                       if low + match.end() <= address and (low + match.end()) % 16 == 0]
            if matches:
                begin = low + matches[-1].end()
                if begin == address:
                    cache[address] = ("aligned", None)
                    return cache[address]
        if begin is None:
            cache[address] = ("unknown", None)
            return cache[address]
        output = subprocess.check_output([
            "objdump", "-d", "--insn-width=16", f"--start-address={begin}",
            f"--stop-address={min(address + 16, end)}", exe,
        ], text=True)
        cursor = begin
        result = ("unknown", None)
        for line in output.splitlines():
            match = re.match(r"\s*([\da-f]+):\s+((?:[\da-f]{2} )+)\s*(\S+)", line)
            if not match:
                continue
            start = int(match[1], 16)
            raw = bytes.fromhex(match[2])
            if start != cursor or match[3] in {"(bad)", ".byte"}:
                break
            offset = text.PointerToRawData + start - first
            if image[offset:offset + len(raw)] != raw:
                raise ValueError(f"Instruction bytes differ at {start:#x}")
            cursor += len(raw)
            if start < address < cursor:
                result = ("straddle", hex(start))
                break
            if cursor == address or start == address:
                result = ("aligned", None)
                break
        cache[address] = result
        return result

    carried = []
    unknown = []
    for _ in range(128):
        changed = False
        unknown = []
        for page in range(first // PAGE + 1, (end + PAGE - 1) // PAGE):
            left, right = pages.get(page - 1), pages.get(page)
            if left == right:
                continue
            status, instruction = inspect(page * PAGE)
            if status == "unknown":
                unknown.append(hex(page * PAGE))
            if status != "straddle":
                continue
            module = left or right
            moved_page = page if left else page - 1
            previous = pages.get(moved_page)
            pages[moved_page] = module
            carried.append({"page": hex(moved_page * PAGE), "module": module,
                            "previous_module": previous or "game",
                            "crossing_instruction": instruction})
            changed = True
        if not changed:
            return carried, unknown
    raise ValueError("Page ownership did not converge to instruction boundaries")


def build(exe, envelopes):
    image = exe.read_bytes()
    if hashlib.sha256(image).hexdigest() != EXPECTED_SHA256:
        raise ValueError("Unsupported EXE SHA-256")
    spec = json.loads(envelopes.read_text())
    if spec["exe_sha256"] != EXPECTED_SHA256:
        raise ValueError("Envelope input hash mismatch")
    pe = pefile.PE(data=image, fast_load=True)
    text = next(s for s in pe.sections if s.Name.rstrip(b"\0") == b".text")
    base = pe.OPTIONAL_HEADER.ImageBase
    text_start = base + text.VirtualAddress
    text_end = text_start + text.Misc_VirtualSize
    pages = {}
    for item in spec["ranges"]:
        start, end = (int(item[key], 0) for key in ("start", "end"))
        for page in range(start // PAGE, (end + PAGE - 1) // PAGE):
            if page in pages and pages[page] != item["module"]:
                raise ValueError(f"Conflicting envelopes at {page * PAGE:#x}")
            pages[page] = item["module"]

    directory = ROOT / "analysis/catalog/full"
    bodies = defaultdict(list)
    for row in rows(directory / "function_ranges.tsv"):
        bodies[int(row["entry"], 16)].append(
            (int(row["start"], 16), int(row["end_exclusive"], 16)))
    counts = defaultdict(Counter)
    candidates = defaultdict(set)
    retained_host_targets = defaultdict(set)
    shared_pages = defaultdict(set)
    missing_entries = []
    validated_slots = set()
    for table in catalog(image):
        validated_slots.update(table.address + index * 4 for index in range(len(table.slots)))
        module = sdk_owner(table.name)
        if not module:
            continue
        counts[module]["tables"] += 1
        for target in table.slots:
            candidates[module].add(target)
            # Methods implemented by the game's adapters and shared CRT stubs
            # can appear in SDK vtables. Keep those host implementations in the
            # original module unless an explicit ownership envelope includes them.
            if target < 0x01004000 and target // PAGE not in pages:
                retained_host_targets[module].add(target)
                continue
            ranges = bodies.get(target)
            if not ranges:
                missing_entries.append({"module": module, "target": f"0x{target:08x}"})
                ranges = [(target, target + 1)]
            for start, end in ranges:
                if not text_start <= start < end <= text_end:
                    raise ValueError(f"RTTI body outside .text at {target:#x}")
                for page in range(start // PAGE, (end + PAGE - 1) // PAGE):
                    if page in pages and pages[page] != module:
                        shared_pages[page].update((module, pages[page]))
                    else:
                        pages[page] = module

    carried, unknown_boundaries = align_execution_boundaries(
        exe, image, pe, text, pages, bodies,
        [int(address, 0) for address in spec.get("instruction_seeds", [])])
    merged = []
    for page, module in sorted(pages.items()):
        start = page * PAGE
        end = min(start + PAGE, text_end)
        if merged and merged[-1]["module"] == module and int(merged[-1]["end"], 0) == start:
            merged[-1]["end"] = hex(end)
        else:
            merged.append({"module": module, "start": hex(start), "end": hex(end)})
    external = defaultdict(set)
    for row in rows(directory / "direct_calls.tsv"):
        source, target = (int(row[key], 16) for key in ("source", "target"))
        module = pages.get(source // PAGE)
        if module and target // PAGE not in pages:
            external[module].add(target)

    spec["ranges"] = merged
    spec["validated_vtable_slots"] = [hex(address) for address in sorted(validated_slots)]
    spec["validated_switch_slots"] = sorted({row["slot"] for row in rows(
        directory / "verified_switch_targets.tsv")})
    spec["boundary_audit"] = {
        "instruction_boundary_extensions": carried,
        "instruction_boundaries_without_decode_evidence": unknown_boundaries,
        "rtti": {module: {"tables": counts[module]["tables"],
                           "distinct_targets": len(candidates[module]),
                           "unrouted_targets": sum(target // PAGE not in pages
                                                   and target not in retained_host_targets[module]
                                                   for target in candidates[module]),
                           "retained_host_targets": [hex(target) for target in sorted(
                               retained_host_targets[module])]}
                 for module in ("havok", "cri", "wwise")},
        "shared_pages": [{"address": hex(page * PAGE), "modules": sorted(modules),
                          "execution_module": pages[page]}
                         for page, modules in sorted(shared_pages.items())],
        "rtti_targets_without_function_entry": missing_entries,
        "direct_callees_outside_routed_pages": {
            module: [hex(target) for target in sorted(targets)]
            for module, targets in external.items()},
    }
    return spec


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--envelopes", type=Path, required=True,
                        help="Private ownership metadata generated from your own game; not distributed")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    available = sorted(os.sched_getaffinity(0))
    if len(available) > 2:
        os.sched_setaffinity(0, available[:-2])
    os.nice(15)
    try:
        result = build(args.exe, args.envelopes)
        args.output.write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result["boundary_audit"]["rtti"], indent=2))
        for module, targets in result["boundary_audit"]["direct_callees_outside_routed_pages"].items():
            print(f"{module}: {len(targets)} external direct callees require classification")
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
