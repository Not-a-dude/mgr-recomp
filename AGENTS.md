# Project Rules & Active State (`mgr-recomp`)

## Goal & Hard Constraints
- **Target**: Stable `>= 30 FPS` on Snapdragon 720G / Adreno 618 (Turnip, Linux, Gamescope, `ssh <TARGET_USER>@<TARGET_HOST>`) at **strictly native `1600×720`** (game and UI).
- **Visual integrity**: No resolution downscaling, no `fdm-2` (4×4) on Pass 3 or models, no pixelation or broken UI. Always verify visual output via `screen.py` screenshots and check GPU/CPU clocks (`/sys/class/devfreq/5000000.gpu/cur_freq`, `max_freq == 750000000`) before trusting FPS numbers.
- **Turnip profiling**: Never send `ops\n` to `profile.request` on Turnip (causes `VkResult=1` hang); use `passes\n`.
- **Source-only distribution**: Follow [docs/source-distribution.md](docs/source-distribution.md). Distribute our tools, runtime, compiler, authored tests and patches only. The user supplies their own licensed Steam installation.
- **CPU affinity**: Opt-in per current game threads (main/render threads pinned to BIG cores `6,7`, other workers `0-5`); do not alter system governors.
- **Qualcomm Adreno engineering**: Follow our [mobile rendering notes](docs/mobile-rendering.md); vendor manuals/dependency sources are obtained separately and are not bundled:
  - Keep rendering in GMEM; avoid unnecessary GMEM Loads/Stores (`VK_ATTACHMENT_LOAD_OP_CLEAR` / `DONT_CARE`, merge compatible renderpasses/subpasses).
  - Preserve UBWC (`VK_IMAGE_TILING_OPTIMAL`, avoid `LINEAR`, CPU readbacks, and unguarded `MUTABLE_FORMAT_BIT`).
  - Preserve LRZ, Early-Z, and Fast-Z (avoid mid-frame depth-direction/func changes, `discard`, and depth writes in fragment shaders).
  - Minimize GPR usage, type-casting (`OpFConvert`), and texture cache misses; prefer strict FP16 (`mediump`) where precision allows, and Kryo big.LITTLE + NEON (`-march=armv8.2-a+fp16+dotprod+simd`) on CPU.

## Mandatory content boundary
- Never commit, stage, paste into public docs, or include in source exports any original game EXE/DLL, ROM, archive, asset, save, screenshot, audio/video, shader payload/body, disassembly listing, decompiled/pseudocode function, lifted IR, recompiled game object/library, memory dump, capture or extracted SDK source. Translation/reformatting does not make original game code ours.
- No leaked sources or non-public SDKs: do not obtain, use or reproduce them, including in ignored folders. Work from the user's licensed binaries, public interfaces and legitimately obtained dependencies. Do not label reverse-transcribed code as independently authored.
- `docs/` describes our own architecture, ABI, tooling, build/test procedures and patches. Synthetic examples must be authored here and must not reproduce game programs/data.
- `docs-private/` is the ignored local navigation/research notebook: engine internals, address/layout maps, shader/pass inventories, evidence and mixed historical reports. Start at its local `README.md` when investigating the game. It is not a distributable dependency; a fresh public checkout must not require these notes to run synthetic tests.
- `analysis/` and ignored device workspace `~/mgr-aot/native-vulkan/` hold user-derived inputs/outputs: catalogs, extracted bytes, generated shaders/IR/binaries, caches and captures. Optional local overlays/lab files are ignored too. Never force-add ignored material.
- Public compatibility recipes may contain minimal addresses, lengths, hashes, ABI facts and our patch logic. They must read original bytes from a hash-checked user input at build time, not carry original instruction/shader bodies or tables copied from the game. Keep broader reverse-engineering maps private.
- External dependencies stay external, with upstream license/provenance retained in ignored `third_party/` or supplied by the system. Public patches against legitimately available upstream projects are permitted; do not vendor their entire sources/SDK headers.
- Generated research reports must not default to `docs/`. Use `tools/private_outputs.py` in artifact producers; validate new output paths before writing, including symlink resolution.
- Before committing: run `python3 tools/check_source_boundary.py` and `python3 tools/check_source_boundary.py --staged`, review the diff for embedded bytes, copied algorithms, shader bodies and accidental assets. Passing the structural scanner is not an authorship/legal review.
- For a publication candidate, use `python3 tools/check_source_boundary.py --export analysis/public-source.tar`. The public branch starts at a reviewed source-only root. Legacy history is retained only in ignored local backups; never publish its bundles, merge old branches back, or push backup refs. No further history rewrite or remote publication without an explicit user request.
- Do not add a license grant for code whose ownership/license has not been established. A licensed game copy does not grant redistribution rights to its contents.

## Active implementation notes
- Read [docs/current-architecture-2026-12-09.md](docs/current-architecture-2026-12-09.md) for the public component map. Device-specific findings and measured checkpoints are local in `docs-private/`.
- The Steam launcher enables ntsync; the standalone diagnostic runner has different defaults. Record effective controls before comparing performance.
- `MGR_AOT_HOT_DSP` selects one lifted function, not all NEON. Manual `try_hot_dsp_neon` handlers currently decline every case. Do not describe placeholder helpers as an active native DSP replacement.
- Do not infer enabled FDM, deployed target flags, AOT execution percentage or gameplay correctness from source defaults or compiled coverage. Verify the actual build/run.
