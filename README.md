# mgr-recomp

Source tools for studying and translating a user-supplied licensed Windows game,
with an AArch64 execution runtime and an independently implemented Vulkan backend.

This repository contains our tooling, compatibility adapters, runtime source,
authored synthetic tests and patches. It does **not** distribute the game,
assets, extracted middleware, original shader bodies, lifted game code or saves.
Development must not use leaked game source or private SDK source as an input.
Users must provide their own supported Steam installation; there is no game or
DRM replacement bundled here.

The implementation is hybrid: Wine/FEX retain Windows compatibility and remaining
x86 execution; selected code can run through AOT. The native graphics route uses
our D3D9/D3DX facade and Vulkan backend. This is not a complete native source port,
and the performance target is not a claim of achieved gameplay performance.

- [Our architecture](docs/current-architecture-2026-12-09.md)
- [Build inputs and verification](docs/development.md)
- [Source distribution and private boundary](docs/source-distribution.md)
- [Mobile renderer engineering](docs/mobile-rendering.md)
- [Agent rules](AGENTS.md)

Check the source boundary before preparing a distributable snapshot:

```sh
python3 tools/test_source_boundary.py
python3 tools/check_source_boundary.py
python3 tools/check_source_boundary.py --export analysis/public-source.tar
```

The export contains source files and a SHA-256 manifest, without Git history.
The public history starts from a source-only snapshot. Earlier development
history and private research backups are not part of that snapshot and must
not be reintroduced by merging or pushing old branches.
External dependencies are obtained separately with their own licenses; no
third-party or proprietary code is relicensed by this repository. A project
license must be selected by the owners before public distribution.
