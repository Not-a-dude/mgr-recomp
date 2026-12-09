# Source distribution boundary

## Included material

The distributable tree consists of project-authored compiler/build tools,
compatibility code, CPU/Vulkan runtime, synthetic tests and documentation of those
components. Our patches to legitimately available external projects are allowed.
Minimal input identities, addresses and ABI metadata may accompany compatibility
recipes; original executable bodies must be read from the user's verified input.

Synthetic shaders/PE fixtures are authored test programs, generated as needed.
They must not contain original game shaders, copied tables or game algorithms
transcribed from disassembly/decompilation. Calling material a patch or converting
it to C, assembly, LLVM, SPIR-V or a byte array does not establish ownership.

## Local material

| Location | Purpose | Included in source export |
|---|---|---|
| `docs/` | Our architecture, interfaces, build/test and contribution rules | Yes |
| `docs-private/` | Local engine research and historical evidence, including mixed notes | No |
| `analysis/` | User-derived catalogs, code, shader/texture caches and captures | No |
| `third_party/` | Legitimately obtained external dependencies, with licenses | No |
| `overlay/`, `lab/` | Local experiments, prepared binaries, laboratory state | No |
| User's Steam installation | Original game and assets | No |

Private placement is a project publication policy, not a claim that every address
or analytical observation is legally restricted. Conversely, an ignored path is
not permission to use leaked sources or unauthorized SDK material. Such inputs
must not be obtained or used at all.

Users supply their own licensed game. Extraction and recompilation happen locally;
the results remain local. Tools must not download game assets, distribute cracked
executables, implement DRM circumvention or depend on a leaked source tree.
The licensed input does not imply a right to redistribute its contents.

## Dependencies and provenance

Use official/public upstream interfaces and record origin/version/license when
adding dependency tooling. Preserve their license notices in the external local
checkout. Do not place vendor manuals or SDK headers in this source-only tree.
For example, `prepare_renderdoc_header.py` verifies a separately obtained header
in ignored `third_party/`; `arm64_fp80_build.py` prepares external SoftFloat.

For each new source/fixture, the contributor must be able to explain its origin:
project-authored implementation, public interface facts, authored test data, or
an allowed upstream patch. Unknown provenance requires review before inclusion.
The current boundary audit is not certification of every line's provenance and
does not establish that Konami or another rights holder will approve publication.

## Validation and packaging

```sh
python3 tools/check_source_boundary.py
python3 tools/check_source_boundary.py --staged
python3 tools/test_source_boundary.py
python3 tools/check_source_boundary.py --export analysis/public-source.tar
```

The first command examines working source files, including unignored new files.
The second examines the exact Git index, including accidentally force-added
ignored paths. Both reject non-source payloads, private directories and symlinks.
These are structural checks: review the actual changes for copied code/data too.
Artifact writers use `private_outputs.py` to reject output into public source
directories. External user-selected workspaces are permitted and remain the
user's responsibility; they are not added to source exports.

The export is a fresh tar of checked source bytes with a SHA-256 manifest.
It contains no `.git`, dependencies, original game files or private notes.
Exporting does not upload or publish anything and is not a legal clearance.

## Legacy Git history and the public root

Pre-publication development commits retain the vendor PDF, bytecode caches, detailed research documents
and embedded original instruction literals removed from the working tree.
Deleting them in a new commit does not remove them from history. Do not publish
this legacy history or use its `git bundle` as a source release. The public
repository starts from a new root made from a reviewed source-only snapshot.
Earlier history is retained only in ignored local backups. Never merge those
old branches back or push backup refs. Replacing advertised Git history cannot
erase third-party clones, hosting caches or separately retained objects.
