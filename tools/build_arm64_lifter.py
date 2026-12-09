#!/usr/bin/env python3
"""Build the batch PE lifter with the existing Remill build's toolchain."""

import argparse
import json
import os
import shlex
import subprocess
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "third_party/remill/build/remill"
SOURCE = ROOT / "tools/arm64_lift_driver.cpp"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=ROOT / "tools/bin/arm64-lift-driver")
    args = parser.parse_args()
    available = sorted(os.sched_getaffinity(0))
    if len(available) > 2:
        os.sched_setaffinity(0, available[:2])
    os.nice(15)
    try:
        commands = json.loads((BUILD / "compile_commands.json").read_text())
        original = next(row for row in commands if row["file"].endswith("/bin/lift/Lift.cpp"))
        compile_args = shlex.split(original["command"])
        output_index = compile_args.index("-o")
        del compile_args[output_index:output_index + 2]
        compile_args.remove(original["file"])
        compile_args = [arg for arg in compile_args if arg not in ("-O3", "-c")]
        output = args.output.resolve()
        output.parent.mkdir(parents=True, exist_ok=True)
        obj = output.with_suffix(".o")
        subprocess.run([*compile_args, "-std=c++17", "-O1", "-c", SOURCE, "-o", obj],
                       cwd=BUILD, check=True)
        commands = subprocess.check_output(
            ["ninja", "-t", "commands", "remill-lift-23"], cwd=BUILD, text=True)
        link = shlex.split(commands.splitlines()[-1])
        first = link.index("-Wl,--start-group")
        last = link.index("-Wl,--end-group")
        subprocess.run([compile_args[0], str(obj), "-o", output, *link[first:last + 1]],
                       cwd=BUILD, check=True)
        obj.unlink()
        print(f"Built {output}")
    except (OSError, ValueError, StopIteration, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
