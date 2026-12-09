#!/usr/bin/env python3
"""Exercise Remill AArch64 arithmetic and Win32-call continuations in Wine/FEX.

Requires an already prepared, isolated ARM64 Wine probe directory with run-wine,
run-wineserver and prefix/system.reg. Never supply a Steam or game prefix.
Generated artifacts stay under the caller's ignored probe directory.
"""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

import pefile

ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / "runtime/arm64"
IMPORTS = (
    "LdrLoadDll", "LdrGetProcedureAddress", "RtlGetCurrentPeb",
    "RtlAddVectoredExceptionHandler", "RtlWow64GetThreadContext", "RtlWow64SetThreadContext",
    "NtAllocateVirtualMemory", "NtFreeVirtualMemory", "NtProtectVirtualMemory",
    "NtFlushInstructionCache", "NtWriteFile",
)
BACKEND_KEY = r"[Software\\Microsoft\\Wow64\\x86]"


def run(*command):
    subprocess.run([str(x) for x in command], check=True, cwd=ROOT)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build(out, files, unixlib=False, game_library=None):
    out.mkdir(parents=True, exist_ok=True)
    guest = out / "wow64_aot_smoke.exe"
    run("clang", "--target=i686-windows-msvc", "-O1", "-ffreestanding", "-fno-stack-protector",
        "-c", RUNTIME / "wow64_probe_guest.c", "-o", out / "guest.obj")
    run("lld-link", "/entry:mainCRTStartup", "/subsystem:console", "/nodefaultlib",
        "/safeseh:no", "/fixed", "/export:aot_candidate", "/export:aot_import_candidate",
        "/export:native_hits,data", "/export:native_yields,data", "/export:tick_value,data",
        out / "guest.obj", "/usr/lib/wine/i386-windows/libkernel32.a", f"/out:{guest}")
    image = pefile.PE(str(guest))
    exports = {symbol.name.decode(): image.OPTIONAL_HEADER.ImageBase + symbol.address
               for symbol in image.DIRECTORY_ENTRY_EXPORT.symbols}
    entry = exports["aot_candidate"]
    import_entry = exports["aot_import_candidate"]
    disassembly = subprocess.check_output(
        ["llvm-objdump", "-d", "--no-show-raw-insn", f"--start-address={import_entry}",
         f"--stop-address={import_entry + 128}", str(guest)], text=True)
    (out / "import-disassembly.txt").write_text(disassembly)
    instructions = []
    for line in disassembly.splitlines():
        match = re.match(r"^\s*([0-9a-f]+):\s+(\S+)", line)
        if match:
            instructions.append((int(match.group(1), 16), match.group(2)))
            if match.group(2).startswith("ret"):
                break
    calls = [index for index, (_, mnemonic) in enumerate(instructions) if mnemonic.startswith("call")]
    if len(calls) != 1 or calls[0] + 1 >= len(instructions):
        raise RuntimeError("Expected exactly one real guest CALL in the synthetic import candidate")
    continuation = instructions[calls[0] + 1][0]
    roots = (entry, import_entry, continuation)
    (out / "ranges.tsv").write_text(
        "entry\tstart\tend_exclusive\n" + "".join(
            f"{root:08x}\t{root:08x}\t{root + 0x20:08x}\n" for root in roots))
    lifter = ROOT / "tools/bin/arm64-lift-driver"
    run(lifter, "--exe", guest, "--ranges", out / "ranges.tsv", "--output", out / "candidate.bc",
        "--ir", out / "candidate.ll", "--metadata", out / "candidate.tsv")
    # This is an integer-only trace, so no fp80 legalizer or softfloat library is needed.
    run("llc", "-mtriple=aarch64-windows-msvc", "-filetype=obj", "-O1",
        out / "candidate.bc", "-o", out / "candidate.obj")
    rows = list(csv.DictReader((out / "candidate.tsv").open(), delimiter="\t"))
    traces = [row for row in rows if row["kind"] == "trace"]
    if len(traces) != 3 or any(row["kind"] == "external" for row in rows):
        raise RuntimeError("The probe must contain arithmetic, import and continuation trace roots")
    trace_names = {int(row["address"], 16): row["name"] for row in traces}
    config = (f'#define CANDIDATE_VA 0x{entry:08x}u\n'
              f'#define HITS_VA 0x{exports["native_hits"]:08x}u\n'
              f'#define YIELDS_VA 0x{exports["native_yields"]:08x}u\n'
              f'#define IMPORT_VA 0x{import_entry:08x}u\n'
              f'#define CONTINUATION_VA 0x{continuation:08x}u\n'
              f'#define LIFTED_NAME {trace_names[entry]}\n'
              f'#define LIFTED_IMPORT_NAME {trace_names[import_entry]}\n'
              f'#define LIFTED_CONTINUATION_NAME {trace_names[continuation]}\n')
    for row in rows:
        if row["kind"] == "register":
            config += f'#define REG_{row["name"]} 0x{row["address"]}\n'
    (out / "config.h").write_text(config)
    backend = files / "lib/wine/aarch64-windows/libwow64fex.dll"
    native = pefile.PE(str(backend))
    names = [symbol.name.decode() for symbol in native.DIRECTORY_ENTRY_EXPORT.symbols]
    (out / "wrapper.def").write_text("LIBRARY mgr_wow64_aot\nEXPORTS\n" + "\n".join(names) + "\n")
    # Wine uses RtlFindExportedRoutineByName for BT exports. PE forwarder strings
    # are unsuitable here: publish real ARM64 tail stubs, resolving with LdrGetProcedureAddress.
    assembly, header = "", ""
    for name in names:
        if name == "BTCpuProcessInit":
            continue
        assembly += (f".text\n.p2align 2\n.globl {name}\n{name}:\n"
                     f" adrp x16, ptr_{name}\n ldr x16, [x16, :lo12:ptr_{name}]\n br x16\n"
                     f".data\n.p2align 3\n.globl ptr_{name}\nptr_{name}:\n .quad 0\n")
        header += f"extern void *ptr_{name};\n"
    header += "static int bind_backend(Handle module) {\n"
    for name in names:
        if name != "BTCpuProcessInit":
            header += (f' {{ char text[]="{name}"; Ansi name={{sizeof(text)-1,sizeof(text),text}}; '
                       f'if(LdrGetProcedureAddress(module,&name,0,&ptr_{name})<0) return 0; }}\n')
    header += "return 1;\n}\n"
    (out / "forward.s").write_text(assembly)
    (out / "forward_bind.h").write_text(header)
    (out / "ntdll.def").write_text("LIBRARY ntdll.dll\nEXPORTS\n" + "\n".join(IMPORTS) + "\n")
    run("llvm-dlltool", "-m", "arm64", "-d", out / "ntdll.def", "-l", out / "ntdll-arm64.lib")
    run("clang", "--target=aarch64-windows-msvc", "-c", out / "forward.s", "-o", out / "forward.obj")
    run("clang", "--target=aarch64-windows-msvc", "-c", RUNTIME / "wow64_probe_jump.s",
        "-o", out / "jump.obj")
    run("clang", "--target=aarch64-windows-msvc", "-O1", "-ffreestanding", "-funwind-tables",
        "-fno-stack-protector", "-Wall", "-Wextra", "-Werror", "-I", out, "-c",
        RUNTIME / "wow64_probe_bridge.c", "-o", out / "bridge.obj")
    run("lld-link", "/dll", "/entry:DllMain", "/nodefaultlib", f'/def:{out / "wrapper.def"}',
        f'/out:{out / "mgr_wow64_aot.dll"}', out / "bridge.obj", out / "forward.obj",
        out / "candidate.obj", out / "jump.obj", out / "ntdll-arm64.lib")
    if unixlib:
        run("llc", "-mtriple=aarch64-linux-gnu", "-filetype=obj", "-relocation-model=pic", "-O1",
            out / "candidate.bc", "-o", out / "candidate-elf.o")
        run("clang++", "--target=aarch64-linux-gnu", "--sysroot=/usr/aarch64-linux-gnu", "-fuse-ld=lld",
            "-shared", "-fPIC", "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
            "-DADDRESS_SIZE_BITS=32", "-I", out, "-I", RUNTIME,
            "-isystem", ROOT / "third_party/remill/include",
            RUNTIME / "wine_unix_probe.cpp", RUNTIME / "wow64_context.cpp",
            out / "candidate-elf.o", "-Wl,-z,defs", "-o", out / "mgr_wine_unix_aot.so")
        (out / "ntdll-unix.def").write_text(
            "LIBRARY ntdll.dll\nEXPORTS\n" + "\n".join((*IMPORTS, "NtQueryVirtualMemory")) + "\n")
        run("llvm-dlltool", "-m", "arm64", "-d", out / "ntdll-unix.def", "-l", out / "ntdll-unix.lib")
        (out / "wrapper-unix.def").write_text(
            "LIBRARY mgr_wow64_unix\nEXPORTS\n" + "\n".join(names) + "\n")
        run("clang", "--target=aarch64-windows-msvc", "-O1", "-ffreestanding", "-funwind-tables",
            "-fno-stack-protector", "-Wall", "-Wextra", "-Werror", "-I", out, "-I", RUNTIME,
            "-c", RUNTIME / "wine_unix_probe_bridge.c", "-o", out / "bridge-unix.obj")
        run("lld-link", "/dll", "/entry:DllMain", "/nodefaultlib", f'/def:{out / "wrapper-unix.def"}',
            f'/out:{out / "mgr_wow64_unix.dll"}', out / "bridge-unix.obj", out / "forward.obj",
            out / "ntdll-unix.lib")
    if game_library:
        run("clang", "--target=i686-windows-msvc", "-O1", "-ffreestanding", "-fno-stack-protector",
            "-c", RUNTIME / "wine_game_probe_guest.c", "-o", out / "game-fixture.obj")
        run("lld-link", "/entry:mainCRTStartup", "/subsystem:console", "/nodefaultlib", "/fixed",
            "/safeseh:no", "/export:game_fixture_status,data", out / "game-fixture.obj",
            "/usr/lib/wine/i386-windows/libkernel32.a", f'/out:{out / "wine_game_fixture.exe"}')
        run("clang", "--target=aarch64-windows-msvc", "-O1", "-ffreestanding", "-funwind-tables",
            "-fno-stack-protector", "-Wall", "-Wextra", "-Werror", "-DGAME_LIBRARY_PROBE",
            "-I", out, "-I", RUNTIME, "-c", RUNTIME / "wine_unix_probe_bridge.c",
            "-o", out / "bridge-game.obj")
        run("lld-link", "/dll", "/entry:DllMain", "/nodefaultlib", f'/def:{out / "wrapper-unix.def"}',
            f'/out:{out / "mgr_wow64_game.dll"}', out / "bridge-game.obj", out / "forward.obj",
            out / "ntdll-unix.lib")
    provenance = {str(path): digest(path) for path in (
        RUNTIME / "wow64_probe_guest.c", RUNTIME / "wow64_probe_bridge.c",
        RUNTIME / "wow64_probe_jump.s", Path(__file__).resolve(), lifter,
        guest, out / "candidate.bc", out / "candidate.obj", out / "mgr_wow64_aot.dll", backend)}
    (out / "provenance.json").write_text(json.dumps(provenance, indent=2) + "\n")
    if unixlib:
        for path in (RUNTIME / "wine_unix_probe.h", RUNTIME / "wine_unix_probe.cpp",
                     RUNTIME / "wine_unix_probe_bridge.c", RUNTIME / "wow64_context.cpp",
                     out / "candidate-elf.o", out / "mgr_wine_unix_aot.so", out / "mgr_wow64_unix.dll"):
            provenance[str(path)] = digest(path)
        (out / "provenance-unix.json").write_text(json.dumps(provenance, indent=2) + "\n")


def backend_value(registry, replacement=None):
    text = registry.read_text()
    start = text.index(BACKEND_KEY)
    end = text.find("\n[", start + 1)
    if end == -1:
        end = len(text)
    section = text[start:end]
    match = re.search(r'^@="([^"]+)"$', section, re.MULTILINE)
    if not match:
        raise RuntimeError("The probe prefix has no explicit x86 CPU backend")
    if replacement is not None:
        section = section[:match.start(1)] + replacement + section[match.end(1):]
        registry.write_text(text[:start] + section + text[end:])
    return match.group(1)


def exercise(probe, out, runs, unixlib=False, files=None, game_library=None):
    prefix = probe / "prefix"
    env = dict(os.environ, WINEPREFIX=str(prefix), WINELOADER=str(probe / "run-wine"),
               WINESERVER=str(probe / "run-wineserver"), WINELOADERNOEXEC="1", DISPLAY="",
               WAYLAND_DISPLAY="", WINEFSYNC="0", WINEESYNC="0", PROTON_NO_NTSYNC="1",
               WINEDEBUG="-all", QEMU_LD_PREFIX="/usr/aarch64-linux-gnu", QEMU_CPU="cortex-a76")
    env.pop("QEMU_STRACE", None)

    def stop():
        subprocess.run([str(probe / "run-wineserver"), "-k"], env=env,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
        subprocess.run([str(probe / "run-wineserver"), "-w"], env=env,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)

    stop()
    registry = prefix / "system.reg"
    original = backend_value(registry)
    if original not in ("libwow64fex.dll", "mgr_wow64_aot.dll", "mgr_wow64_unix.dll", "mgr_wow64_game.dll"):
        raise RuntimeError(f"Unexpected existing CPU backend: {original}")
    wrapper = "mgr_wow64_game.dll" if game_library else ("mgr_wow64_unix.dll" if unixlib else "mgr_wow64_aot.dll")
    shutil.copy2(out / wrapper, prefix / "drive_c/windows/system32" / wrapper)
    if unixlib:
        if files is None:
            raise RuntimeError("Unixlib installation needs the isolated runtime files directory")
        shutil.copy2(out / "mgr_wine_unix_aot.so", files / "lib/wine/aarch64-unix/mgr_wine_unix_aot.so")
    if game_library:
        shutil.copy2(game_library, files / "lib/wine/aarch64-unix/mgr_wine_game_probe.so")
    results = []
    try:
        for index in range(runs + 1):
            negative = index == 0
            backend_value(registry, "libwow64fex.dll" if negative else wrapper)
            name = ("game-" if game_library else ("unix-" if unixlib else "")) + ("fex-only-control" if negative else f"aot-{index}")
            log = out / f"{name}.log"
            try:
                with log.open("wb") as stream:
                    executable = "./wine_game_fixture.exe" if game_library else "./wow64_aot_smoke.exe"
                    process = subprocess.run([str(probe / "run-wine"), executable],
                                             cwd=out, env=env, stdout=stream,
                                             stderr=subprocess.STDOUT, timeout=55)
            finally:
                stop()
            text = log.read_text()
            event_prefix = "AOT probe: actual Remill ARM64 " + ("ELF " if unixlib else "") + "trace"
            events = text.count(event_prefix)
            yields = text.count(event_prefix + " yielded to FEX")
            # 0x20/0x40 are exclusively the missing native-hit/yield checks;
            # ordinary FEX arithmetic, threads and GetTickCount must still pass.
            valid = ((process.returncode == 0x60 and "AOT bridge FAILED" in text and events == 0)
                     if negative else
                     (process.returncode == 0 and "AOT bridge passed (native_hits=4, native_yields=1, Win32 tick observed)" in text
                      and events == 4 and yields == 1
                      and (not unixlib or "genuine Wine unixlib dispatcher ping passed" in text)))
            if game_library:
                valid = ((process.returncode == 1 and "catalog fixture FAILED" in text) if negative else
                         (process.returncode == 0 and "catalog fixture passed" in text and
                          text.count("ELF real-game lifted function fixture passed") == 3 and
                          "genuine Wine unixlib dispatcher ping passed" in text))
            results.append(dict(name=name, returncode=process.returncode,
                                native_trace_events=events, native_yields=yields, expected_behavior=valid))
            result_name = "results-game-library.json" if game_library else ("results-unix.json" if unixlib else "results.json")
            (out / result_name).write_text(json.dumps(results, indent=2) + "\n")
            print(results[-1], flush=True)
            if not valid:
                raise RuntimeError(f"Unexpected result; inspect {log}")
    finally:
        stop()
        backend_value(registry, original)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, default=ROOT / "analysis/arm64-proton/probe")
    parser.add_argument("--files", type=Path,
                        default=ROOT / "analysis/arm64-proton/runtime/proton-cachyos-11.0-20261005-slr-arm64/files")
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--unixlib", action="store_true", help="host AOT in a real AArch64 ELF Wine unixlib")
    parser.add_argument("--game-library", type=Path, help="test an existing full-game ELF catalog on low fixtures, without launching the game")
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    reserved = {0, 1} & os.sched_getaffinity(0)
    if not reserved:
        parser.error("CPU 0 and 1 are unavailable")
    os.sched_setaffinity(0, reserved)
    if os.getpriority(os.PRIO_PROCESS, 0) < 15:
        os.setpriority(os.PRIO_PROCESS, 0, 15)
    if shutil.which("ionice"):
        run("ionice", "-c", "3", "-p", os.getpid())
    probe = args.probe.resolve()
    if not (probe / "BASELINE.md").is_file() or not (probe / "run-wine").is_file():
        parser.error("Use the dedicated, previously verified synthetic probe directory")
    out = probe / "aot"
    unixlib = args.unixlib or args.game_library is not None
    game_library = args.game_library.resolve() if args.game_library else None
    build(out, args.files.resolve(), unixlib, game_library)
    if not args.build_only:
        exercise(probe, out, args.runs, unixlib, args.files.resolve(), game_library)


if __name__ == "__main__":
    main()
