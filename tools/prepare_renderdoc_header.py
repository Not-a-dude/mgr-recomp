#!/usr/bin/env python3
"""Fetch an external RenderDoc App API header into ignored third_party/."""
import argparse
import hashlib
from pathlib import Path
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
SHA256 = 'b7005e7dc34c3635046868bbd76d81b9b055aede0f56daa0bd39fedee0639ffb'
URL = 'https://raw.githubusercontent.com/baldurk/renderdoc/v1.x/renderdoc/api/app/renderdoc_app.h'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, help='Use a previously fetched header')
    parser.add_argument('--download', action='store_true', help='Explicitly fetch upstream')
    args = parser.parse_args()
    target = ROOT/'third_party/renderdoc/renderdoc_app.h'
    if args.source:
        data = args.source.read_bytes()
    elif target.exists():
        data = target.read_bytes()
    elif args.download:
        with urllib.request.urlopen(URL, timeout=30) as response:
            data = response.read(1024 * 1024)
    else:
        parser.error('Supply --source or --download; no dependency is bundled')
    if hashlib.sha256(data).hexdigest() != SHA256:
        parser.error('Header differs from reviewed revision; do not silently update the pin')
    if b'Permission is hereby granted' not in data:
        parser.error('Expected upstream MIT license missing')
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(data)
    print(target)


if __name__ == '__main__':
    main()
