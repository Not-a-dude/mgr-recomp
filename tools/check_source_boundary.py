#!/usr/bin/env python3
"""Check/export source-only content, without Git history or ignored research.

This detects boundary mistakes; it cannot establish authorship or legal status.
Default: tracked working files plus unignored new files. --staged: exact index.
"""
import argparse
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import subprocess
import tarfile

ROOT = Path(__file__).resolve().parents[1]
ROOT_FILES = {'.gitignore', 'AGENTS.md', 'README.md', 'SOURCE-MANIFEST.json'}
SOURCE_DIRS = {'docs', 'runtime', 'tools', 'patches', '.github'}
SUFFIXES = {'.md', '.py', '.c', '.cpp', '.h', '.inc', '.s', '.java', '.vert',
            '.frag', '.patch', '.sh', '.json', '.yml', '.yaml'}
PRIVATE_PARTS = {'analysis', 'docs-private', 'third_party', 'overlay', 'lab',
                 '__pycache__', '.git', 'GameData', 'SaveData'}


def problem(name, data, mode='100644'):
    path = PurePosixPath(name)
    if path.is_absolute() or '..' in path.parts or not path.parts:
        return 'unsafe path'
    if mode not in ('100644', '100755'):
        return 'symlinks, submodules and non-regular files are not source exports'
    if PRIVATE_PARTS.intersection(path.parts):
        return 'private/generated/dependency directory'
    if len(path.parts) == 1:
        if name not in ROOT_FILES:
            return 'unreviewed top-level file'
    elif path.parts[0] not in SOURCE_DIRS:
        return 'unreviewed source directory'
    if name not in ROOT_FILES and path.name != 'CMakeLists.txt' and path.suffix not in SUFFIXES:
        return 'non-source extension (assets/binaries/captures are prohibited)'
    if len(data) > 2 * 1024 * 1024:
        return 'large payload requires explicit review'
    if b'\0' in data:
        return 'binary payload'
    try:
        source = data.decode('utf-8')
    except UnicodeDecodeError:
        return 'non-UTF8 payload'
    if source.startswith(('; ModuleID =', '; Function Attrs:', 'BC\xc0\xde')):
        return 'generated LLVM/game code'
    # Match raw evidence records, not tools that merely construct their schema.
    if path.suffix == '.json':
        try:
            value = json.loads(source)
        except ValueError:
            return 'invalid JSON'
        if isinstance(value, dict) and any(key in value for key in ('raw_result', 'evidence_items')):
            return 'raw reverse-engineering evidence belongs in private research'
    return None


def selected_files(root, staged=False):
    owner = subprocess.run(['git', 'rev-parse', '--show-toplevel'], cwd=root,
                           capture_output=True, text=True)
    owns_git = owner.returncode == 0 and Path(owner.stdout.strip()).resolve() == root.resolve()
    if not owns_git:
        if staged:
            raise ValueError('--staged requires a Git index owned by this source directory')
        # A freshly unpacked source archive has no .git. Do not accidentally
        # inspect a parent repository when it is unpacked inside another tree.
        for path in sorted(root.rglob('*')):
            if '__pycache__' in path.relative_to(root).parts or path.suffix in ('.pyc', '.pyo'):
                continue
            if path.is_symlink():
                yield path.relative_to(root).as_posix(), b'', '120000'
            elif path.is_file():
                yield path.relative_to(root).as_posix(), path.read_bytes(), '100755' if path.stat().st_mode & 0o111 else '100644'
        return
    if staged:
        raw = subprocess.check_output(['git', 'ls-files', '--stage', '-z'], cwd=root)
        for item in raw.split(b'\0'):
            if not item:
                continue
            header, raw_name = item.split(b'\t', 1)
            mode, oid, stage = header.decode().split()
            name = raw_name.decode()
            if stage != '0':
                raise ValueError(f'Unresolved index entry: {name}')
            data = (subprocess.check_output(['git', 'cat-file', 'blob', oid], cwd=root)
                    if mode in ('100644', '100755', '120000') else b'')
            yield name, data, mode
    else:
        raw = subprocess.check_output(
            ['git', 'ls-files', '--cached', '--others', '--exclude-standard', '-z'], cwd=root)
        for name in sorted(set(item.decode() for item in raw.split(b'\0') if item)):
            path = root/name
            if path.is_symlink():
                yield name, b'', '120000'
            elif path.exists():
                if not path.is_file():
                    yield name, b'', '160000'
                else:
                    yield name, path.read_bytes(), '100755' if path.stat().st_mode & 0o111 else '100644'


def check(root=ROOT, staged=False):
    files = list(selected_files(Path(root), staged))
    errors = [(name, reason) for name, data, mode in files
              if (reason := problem(name, data, mode))]
    return files, errors


def export_source(files, output):
    # A fresh archive never inherits .git, ignored files or directory symlinks.
    manifest = {'format': 1, 'content': 'project source only; no Git history',
                'files': {name: hashlib.sha256(data).hexdigest()
                          for name, data, _ in files}}
    entries = files + [('SOURCE-MANIFEST.json',
                       (json.dumps(manifest, indent=2, sort_keys=True)+'\n').encode(), '100644')]
    with Path(output).open('xb') as stream, tarfile.open(fileobj=stream, mode='w') as archive:
        for name, data, mode in sorted(entries):
            info = tarfile.TarInfo('mgr-recomp/'+name)
            info.size = len(data)
            info.mode = 0o755 if mode == '100755' else 0o644
            info.mtime = 0
            archive.addfile(info, io.BytesIO(data))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--staged', action='store_true')
    parser.add_argument('--export', type=Path, help='Create a fresh source-only tar, never overwrite')
    args = parser.parse_args()
    files, errors = check(staged=args.staged)
    if errors:
        for name, reason in errors:
            print(f'REJECT {name}: {reason}')
        parser.exit(1, f'Source boundary rejected {len(errors)} file(s).\n')
    print(f'Source boundary: {len(files)} files passed structural checks; authorship review remains necessary.')
    if args.export:
        from private_outputs import require_private_output
        output = require_private_output(args.export)
        output.parent.mkdir(parents=True, exist_ok=True)
        export_source(files, output)
        print(f'Exported without Git history: {output}')


if __name__ == '__main__':
    main()
