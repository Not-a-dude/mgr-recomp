# Development and verification

## Inputs

Compiler/runtime sources and synthetic fixtures are included. External inputs
are obtained separately: LLVM/Clang, Remill, SoftFloat, Vulkan headers/loader,
shader tools, Wine/FEX and, for real-game work, the user's licensed installation.
Their absence must produce an actionable missing-input error, not cause tools to
download original game data or use a bundled substitute.

The Remill compatibility patch is `patches/remill-llvm23.patch`. Apply it to a
legitimately obtained upstream checkout under ignored `third_party/`. SoftFloat
preparation and arithmetic checks are documented in
[ARM64_FP80_TESTS.md](../tools/ARM64_FP80_TESTS.md).

For optional RenderDoc App API capture support:

```sh
python3 tools/prepare_renderdoc_header.py --download
```

This fetches only an official external header, verifies its reviewed hash and
retains the upstream MIT notice. The upstream URL is hash-guarded; a future
changed header will fail rather than silently update. A previously obtained
matching header can instead be passed with `--source PATH`.

## Source-only checks

```sh
python3 tools/test_source_boundary.py
python3 tools/check_source_boundary.py
python3 tools/test_sm3_to_spirv.py
python3 tools/test_prepare_game_graphics.py
```

The shader tests construct invented token streams. They do not prove equivalence
for a particular game corpus. Host Vulkan tests require a usable local Vulkan
driver and the headers/tools selected by `runtime/vulkan/CMakeLists.txt`.
Cross/Remill tests require their external toolchains. Tests using real original
code obtain it from the user's own hash-checked EXE at execution time.

## Generated files

Use `analysis/` for extraction, catalogs, bitcode, codegen, shader/texture caches,
captures, binaries and receipts. Use `docs-private/` for detailed engine notes.
The render-audit builder rejects `--docs docs/...`; use, for example,
`--docs docs-private/render-audit-local` instead. Middleware cataloging accepts
an explicitly supplied private `--envelopes` file; research maps are not bundled.

The repository is a set of tools rather than a one-command, fully native game
distribution. Prepared game libraries cannot be shipped in its source export.
See [source-distribution.md](source-distribution.md) before adding inputs or
preparing a publication candidate.
