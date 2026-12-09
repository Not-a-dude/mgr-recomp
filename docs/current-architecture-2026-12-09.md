# Architecture of our tools and runtime

This document describes project-authored components. Detailed engine maps,
original program analysis and local execution evidence are not distributed.

## Three cooperating systems

```mermaid
flowchart TD
  Input[User-supplied PE32] --> Lift[Remill / LLVM lifting tools]
  Lift --> FP[x87 semantic legalization]
  FP --> Objects[Private AArch64 game objects]
  Objects --> AOT[Private AOT library + our runtime]
  Wine[ARM64 Wine / Proton] --> FEX[FEX x86 execution]
  FEX --> Bridge[Our WOW64 PE bridge]
  Bridge --> Unix[Our Unix state adapter]
  Unix --> AOT
  AOT -->|yield with restored x86 context| FEX
  Wine --> Facade[Our D3D9 / D3DX facade]
  Facade --> Host[Native graphics host]
  AOT -->|validated native gates| Host
  Host --> Frame[Draw snapshots / resource versions]
  Frame --> Graph[Render graph / Vulkan batches]
  Graph --> WSI[Turnip / WSI / compositor]
```

The original program remains i386; host modules are AArch64. Guest pointers,
registers and stack retain 32-bit semantics. Host pointers and Unix transport
layout follow the host ABI. This boundary is explicitly converted rather than
treating a guest pointer as an arbitrary native object.

## CPU preparation and execution

The lifting tools consume a hash-checked user input and locally generated
catalogs. Batches permit bounded code generation and caching. Link tools combine
the private generated objects with our runtime, lookup and external math support.
The generated objects and linked game library are not distributable source.

The runtime preserves explicit x86 machine state. Software extended80 support
handles x87 operations unavailable directly in AArch64. Compilation success
does not establish dynamic coverage, equivalence or efficient NEON generation.

Our WOW64 bridge forwards ordinary execution to FEX and can intercept selected
entries. The Unix adapter loads guest state, refreshes memory-map metadata,
executes available traces and yields at external boundaries. DirectView observes
Wine-owned mappings; it does not own their lifetime. Metadata checks are not a
lock against concurrent unmapping. AOT-only mutexes also do not establish atomic
interoperability with FEX; broader shared-memory worker activation needs care.

Wine remains responsible for Windows environment/services. The standalone PE
loader and partial Win32 bootstrap are verification tools, not full replacements
for Wine threading, exceptions and OS compatibility. Optional manually authored
NEON helpers are distinct from lifted code and must not be described as active
unless their complete machine contract is implemented and tested.

## Native graphics

The PE32 facade provides COM/stdcall compatibility and stable low-address object
IDs. `game_abi.h` carries method calls into `game_unix.cpp`; Vulkan objects remain
native. The host resolves IDs and dispatches operations into our renderer.

| Source under `runtime/vulkan/` | Responsibility |
|---|---|
| `pe_d3d9.c`, `pe_d3dx9.c`, `game_abi.h` | Guest API and transport |
| `game_unix.cpp`, `game_d3dx.cpp` | Native object host and supported D3DX operations |
| `game_renderer_resources.cpp` | Resource versions, uploads, caches and readbacks |
| `game_renderer_draw.cpp` | Immutable draw-state and constants snapshots |
| `game_renderer_dispatch.cpp` | API methods, queries, Present and controls |
| `game_renderer_flush.cpp` | Frame planning, rewrites, command recording and submission |
| `render_graph.*` | Pass compatibility, attachments, barriers and load/store |
| `renderer.*`, `backend.*` | Vulkan resources, pipelines, device and queue |
| `game_presenter.*` | Native WSI and final image transfer/presentation |

Resource versions, pins and deferred destruction keep queued draws valid after
later updates. Queries/readbacks preserve observable completion semantics.
`record_overlap` overlaps CPU recording with the previous GPU batch; it does not
create a recorder thread or independent GPU queue. Present uses the same graphics
queue with a separate final transfer submission. Serialization and waits must be
measured before removing them: some implement dependencies required by the API.

`sm3_to_spirv.py` translates user-supplied SM3 programs offline. Generated GLSL,
SPIR-V and metadata remain private. Synthetic compiler fixtures are authored here.
ASTC caches likewise derive from user data and remain outside the source tree.

## Launch and verification

`native_steam_run.py` wraps Steam's existing command; `native_game_run.py` is a
separate diagnostic runner with different defaults. Both use a private runtime
workspace. The deploy tool installs locally generated artifacts, not bundled game
code. Effective settings, installed hashes and actual dynamic counters must be
recorded before comparing runs. Compiled coverage is not executed coverage.

Structural/source checks and synthetic correctness tests can run without private
research notes. Real-game equivalence, visual output and performance require the
user's licensed input and separate local evidence. No achieved FPS is inferred
from this architecture description.
