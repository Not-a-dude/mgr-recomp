#!/usr/bin/env python3
"""Plan or run one explicitly selected synthetic shader case, never the game.

Default --plan performs no execution. CaptureScope must be integrated in an
offscreen fixture before it can emit an RDC; injection alone is insufficient.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import time

ROOT = Path(__file__).resolve().parents[2]
ALLOWED = {'mgr_vulkan_shader_audit', 'mgr_vulkan_renderer_smoke',
           'mgr-shadow-zero-test', 'mgr-dead-copy-test'}


def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case', type=Path)
    parser.add_argument('--run', action='store_true', help='Explicitly execute the synthetic case')
    parser.add_argument('--plan', action='store_true', help='No execution (default)')
    parser.add_argument('--trace', action='store_true', help='Request Perfetto; requires a driver compiled with its producer')
    parser.add_argument('--renderdoc', action='store_true', help='Require injected RenderDoc and integrated capture scope')
    args = parser.parse_args()
    if args.run and args.plan:
        parser.error('Choose run or plan')
    spec = json.loads(args.case.read_text())
    command = spec['argv']
    if not command or not all(isinstance(x, str) for x in command):
        parser.error('Case argv must be a nonempty string array')
    executable = Path(command[0])
    if not executable.is_absolute(): executable = ROOT / executable
    if executable.name not in ALLOWED:
        parser.error('Only explicitly allowed native synthetic executables can run')
    command[0] = str(executable)
    receipt = {'case': str(args.case.resolve()), 'case_sha256': digest(args.case),
               'argv': command, 'cwd': str(ROOT), 'inputs': {},
               'available_tools': {x: shutil.which(x) for x in ['renderdoccmd', 'perfetto', 'tracebox']},
               'execution_requested': args.run, 'game': False}
    for name in spec.get('inputs', []):
        path = Path(name)
        if not path.is_absolute(): path = ROOT / path
        receipt['inputs'][str(path)] = digest(path) if path.is_file() else None
    receipt['executable_sha256'] = digest(executable) if executable.is_file() else None
    env = os.environ.copy()
    selected = dict(spec.get('environment', {}))
    if args.trace: selected.update(MESA_GPU_TRACES='perfetto')
    # Latest user preference: BO dumping perturbs this investigation.
    for source in (env, selected):
        flags = source.get('TU_DEBUG', '').replace(',', ' ').split()
        flags = [flag for flag in flags if flag != 'bos']
        if flags: source['TU_DEBUG'] = ','.join(flags)
        else: source.pop('TU_DEBUG', None)
    receipt['environment_overrides'] = selected
    receipt['renderdoc_scope_integrated'] = bool(spec.get('renderdoc_scope_integrated', False))
    if not args.run:
        print(json.dumps(receipt, indent=2)); return
    if not executable.is_file() or any(value is None for value in receipt['inputs'].values()):
        parser.error('Build the named synthetic executable and generate its inputs first')
    if args.renderdoc and not receipt['renderdoc_scope_integrated']:
        parser.error('Integrate capture_scope.h before requesting offscreen capture')
    available = sorted(os.sched_getaffinity(0))
    os.sched_setaffinity(0, available[:2])
    os.nice(max(0, 15-os.getpriority(os.PRIO_PROCESS, 0)))
    out = ROOT / 'lab/shader-cage/runs' / str(time.time_ns())
    out.mkdir(parents=True)
    if args.renderdoc:
        library = spec.get('renderdoc_library')
        if not library or not Path(library).is_file():
            parser.error('Case needs the installed RenderDoc library for this architecture')
        selected['LD_PRELOAD'] = str(library)
        selected['MGR_SHADER_CAGE_CAPTURE'] = str(out / 'shader')
    env.update(selected)
    receipt.update(start=time.time(), environment_overrides=selected)
    (out / 'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    with (out / 'stdout.log').open('wb') as stdout, (out / 'stderr.log').open('wb') as stderr:
        result = subprocess.run(command, cwd=ROOT, env=env, stdout=stdout, stderr=stderr)
    receipt.update(end=time.time(), exit_code=result.returncode,
                   captures=[str(p) for p in out.glob('*.rdc')])
    (out / 'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print(out)
    raise SystemExit(result.returncode)


if __name__ == '__main__':
    main()
