#!/usr/bin/env python3
"""Lift the verified seed catalog from the original PE with Remill."""

import shutil
import subprocess

from verify_catalog import EXE, ROOT, verified_seed_ranges


LIFTER = ROOT / "third_party/remill/build/remill/bin/lift/remill-lift-23"
OUTPUT = ROOT / "analysis/ir"


def lift_range(start, entry, body, bitcode, ir=None):
    command = [
        str(LIFTER), "--arch", "x86", "--os", "windows",
        "--address", str(start), "--entry_address", str(entry),
        "--bytes", body.hex(), "--bc_out", str(bitcode),
    ]
    if ir is not None:
        command.extend(["--ir_out", str(ir)])
    subprocess.run(command, check=True)
    subprocess.run(["opt", "-passes=verify", "-disable-output", str(bitcode)], check=True)


def main():
    if not LIFTER.is_file():
        raise SystemExit(f"Build Remill first: {LIFTER}")
    llvm_as = shutil.which("llvm-as")
    opt = shutil.which("opt")
    if llvm_as is None or opt is None:
        raise SystemExit("llvm-as and opt are required to verify generated IR")

    ranges = verified_seed_ranges(EXE.read_bytes())
    OUTPUT.mkdir(parents=True, exist_ok=True)
    for start, _, entry, _, body in ranges:
        stem = OUTPUT / f"{entry:08X}"
        lift_range(start, entry, body, stem.with_suffix(".bc"), stem.with_suffix(".ll"))
        subprocess.run([llvm_as, str(stem.with_suffix(".ll")),
                        "-o", "/dev/null"], check=True)
        print(f"Lifted {entry:08X}: {len(body)} PE bytes -> {stem.with_suffix('.ll')}")


if __name__ == "__main__":
    main()
