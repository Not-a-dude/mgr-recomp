#!/usr/bin/env python3
"""Extract hash-checked Debian ARM64 display/Vulkan dependencies, never install them."""
import hashlib
import argparse
import json
import lzma
import os
from pathlib import Path
import re
import subprocess
import tarfile
import io

ROOT = Path(__file__).resolve().parents[1] / 'analysis/arm64-graphics'
BASE = 'https://deb.debian.org/debian/'


def download(url, path):
    if not path.exists():
        temporary = path.with_suffix(path.suffix + '.part')
        subprocess.run(['curl', '-fL', '--retry', '2', url, '-o', str(temporary)], check=True)
        temporary.rename(path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--add', nargs='+', help='Add packages without re-extracting existing packages')
    args = parser.parse_args()
    os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])
    os.nice(15)
    ROOT.mkdir(parents=True, exist_ok=True)
    packages = ROOT / 'packages'
    packages.mkdir(exist_ok=True)
    sysroot = ROOT / 'sysroot'
    sysroot.mkdir(exist_ok=True)
    # Debian packages assume the merged-/usr filesystem supplied by base-files.
    for name in ('lib', 'bin', 'sbin'):
        alias = sysroot / name
        if not alias.exists() and not alias.is_symlink():
            alias.symlink_to('usr/' + name)
    index = ROOT / 'Packages.xz'
    download(BASE + 'dists/trixie/main/binary-arm64/Packages.xz', index)
    records = {}
    for paragraph in lzma.decompress(index.read_bytes()).decode().split('\n\n'):
        fields = {}
        for line in paragraph.splitlines():
            if line and not line[0].isspace() and ': ' in line:
                key, value = line.split(': ', 1)
                fields[key] = value
        if 'Package' in fields:
            records[fields['Package']] = fields
    wanted = ['libx11-6', 'libxext6', 'libfreetype6', 'libfontconfig1', 'libxrandr2',
              'libxi6', 'libxcursor1', 'libxrender1', 'libxfixes3', 'libvulkan1',
              'mesa-vulkan-drivers', 'vulkan-tools', 'libwayland-client0',
              'libwayland-egl1', 'libxkbcommon0', 'libxkbregistry0', 'libxinerama1',
              'libxxf86vm1', 'libxcomposite1', 'libxdamage1', 'libxss1', 'fonts-dejavu-core']
    manifest_path = ROOT / 'packages.json'
    previous = json.loads(manifest_path.read_text()) if manifest_path.exists() else []
    installed = {item['Package']: item for item in previous} if args.add else {}
    if args.add:
        wanted = args.add
    selected = {}
    while wanted:
        name = wanted.pop()
        if name in installed:
            continue
        if name in selected:
            continue
        item = records[name]
        selected[name] = item
        for clause in (item.get('Pre-Depends', '') + ',' + item.get('Depends', '')).split(','):
            alternatives = [re.split(r'[ :([]', part.strip())[0] for part in clause.split('|')]
            if alternatives == ['']:
                continue
            available = next((candidate for candidate in alternatives if candidate in records), None)
            if not available:
                raise RuntimeError('Unresolved dependency: ' + clause)
            wanted.append(available)
    manifest = list(installed.values())
    for name, item in sorted(selected.items()):
        archive = packages / Path(item['Filename']).name
        download(BASE + item['Filename'], archive)
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        if digest != item['SHA256']:
            raise RuntimeError('SHA256 mismatch: ' + str(archive))
        members = subprocess.check_output(['ar', 't', str(archive)], text=True).splitlines()
        member = next(value for value in members if value.startswith('data.tar'))
        payload = subprocess.check_output(['ar', 'p', str(archive), member])
        with tarfile.open(fileobj=io.BytesIO(payload), mode='r:*') as tar:
            # Debian absolute symlinks need to stay within this isolated tree.
            for entry in tar.getmembers():
                if entry.issym() and entry.linkname.startswith('/'):
                    destination = sysroot / entry.name
                    entry.linkname = os.path.relpath(sysroot / entry.linkname.lstrip('/'),
                                                    destination.parent)
                tar.extract(entry, sysroot, filter='data')
        manifest.append({key: item[key] for key in ('Package', 'Version', 'Filename', 'SHA256')})
        print(name, item['Version'], flush=True)
    (ROOT / 'packages.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print('Extracted', len(manifest), 'packages into', sysroot)


if __name__ == '__main__':
    main()
