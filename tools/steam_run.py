#!/usr/bin/env python3
"""Steam %command% prefix for the private AArch64 AOT candidate.

Preserves the supplied Steam/Proton/runtime command and genuine Steam environment.
Replaces one installed EXE argument, never starts a nested Proton, and writes only
under ~/mgr-aot. --check/--dry-run perform no filesystem mutations or execution.
The native Vulkan backend is not yet connected; this launcher does not enable it.
"""
import argparse
from dataclasses import dataclass
import fcntl
import hashlib
import json
import ntpath
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile

EXE_NAME = 'METAL GEAR RISING REVENGEANCE.exe'
EXE_SHA256 = '7174741f46ab4c222304b0f1b9291a2281d53368016347e65d2ea404ff07ad34'
CPU_DLL = 'mgr_wow64_game_aot.dll'
HEADROOM = 2 * 1024**3
REGISTRY_KEY = r'[Software\\Microsoft\\Wow64\\x86]'


@dataclass(frozen=True)
class Config:
    home: Path
    root: Path
    original_game: Path
    expected_exe_hash: str = EXE_SHA256

    @property
    def prefix(self):
        return self.root / 'compatdata/pfx'

    @property
    def candidate(self):
        return self.root / 'game' / EXE_NAME


@dataclass
class Plan:
    config: Config
    command: list
    environment: dict
    original_hash: str
    candidate_hash: str | None
    registry: str
    bytes_needed: int


def sha256(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024*1024), b''):
            digest.update(block)
    return digest.hexdigest()


def private_path(config, path):
    """All mutated files must resolve within the real private root/home."""
    home = config.home.resolve()
    root = config.root.resolve()
    if root == home or not root.is_relative_to(home):
        raise ValueError('Private root must be a separate directory under home')
    if not path.resolve().is_relative_to(root):
        raise ValueError(f'Private output escapes candidate directory: {path}')
    return path


def registry_with_backend(text):
    lines = text.splitlines(keepends=True)
    header = re.compile(re.escape(REGISTRY_KEY)+r'(?:[ \t]+[0-9]+)?[ \t]*$')
    positions = [i for i, line in enumerate(lines) if header.fullmatch(line.rstrip('\r\n'))]
    if len(positions) != 1:
        raise ValueError('Expected one existing private Wow64 x86 registry section')
    start = positions[0]
    end = next((i for i in range(start+1, len(lines)) if lines[i].startswith('[')), len(lines))
    section = ''.join(lines[start:end])
    pattern = r'^@="[^"\r\n]*"[ \t]*$'
    if len(re.findall(pattern, section, re.M)) != 1:
        raise ValueError('Expected one private Wow64 x86 default backend value')
    section = re.sub(pattern, '@="'+CPU_DLL+'"', section, flags=re.M)
    return ''.join(lines[:start])+section+''.join(lines[end:])


def command_with_candidate(command, original, candidate):
    if not command:
        raise ValueError('Steam command is missing; use steam_run.py %command%')
    matches = []
    for index, arg in enumerate(command):
        if ntpath.basename(arg).lower() != EXE_NAME.lower():
            continue
        if Path(arg).resolve() == original.resolve():
            matches.append(index)
    if len(matches) != 1:
        raise ValueError('Expected exactly one installed game EXE argument in %command%')
    result = list(command)
    result[matches[0]] = str(candidate)
    return result


def existing_game_processes(proc_root=Path('/proc'), own_pid=None):
    """Inspect executable identity, not arbitrary Steam/reaper command text."""
    own_pid = os.getpid() if own_pid is None else own_pid
    found = []
    for process in proc_root.iterdir():
        if not process.name.isdigit() or int(process.name) == own_pid:
            continue
        try:
            comm = (process/'comm').read_text().strip().lower()
            args = (process/'cmdline').read_bytes().split(b'\0')
        except (OSError, UnicodeError):
            continue
        if 'metal gear' in comm:
            found.append(int(process.name))
            continue
        # Proton/python, Steam and launch wrappers can contain the EXE as an
        # argument while merely supervising this very invocation. Ignore those.
        loader = comm in {'wine', 'wine64', 'wine-preloader', 'wine64-preloader'} or comm.startswith('fex')
        if loader and any(ntpath.basename(arg.decode(errors='replace')).lower() == EXE_NAME.lower() for arg in args):
            found.append(int(process.name))
    return sorted(found)


def build_plan(config, command, environment):
    root = config.root.resolve()
    private_path(config, root)
    prefix = private_path(config, config.prefix)
    if not prefix.is_dir():
        raise ValueError('Private prefix absent; prepare its dedicated copy first')
    original = config.original_game / EXE_NAME
    if original.resolve().is_relative_to(root):
        raise ValueError('Installed input unexpectedly points inside private candidate')
    original_hash = sha256(original)
    if original_hash != config.expected_exe_hash:
        raise ValueError(f'Unsupported installed EXE hash {original_hash}; regenerate AOT before using a new Steam build')
    candidate = private_path(config, config.candidate)
    if candidate.is_symlink():
        raise ValueError('Private EXE must be an independent regular copy, not a symlink')
    candidate_hash = sha256(candidate) if candidate.exists() else None
    if candidate_hash is not None and candidate_hash != config.expected_exe_hash:
        raise ValueError('Private EXE differs from pinned build; preserving it rather than overwriting')
    library = private_path(config, root/'lib/wine/aarch64-unix/mgr_wine_game.so')
    source_dll = private_path(config, root/'bin'/CPU_DLL)
    if not library.is_file() or not library.stat().st_size or not source_dll.is_file() or not source_dll.stat().st_size:
        raise ValueError('Native AOT library / CPU wrapper is missing or empty')
    registry_file = private_path(config, prefix/'system.reg')
    registry = registry_with_backend(registry_file.read_text())
    destination = private_path(config, prefix/'drive_c/windows/system32'/CPU_DLL)
    for name in ('GameData', 'steam_api.dll'):
        source = config.original_game/name
        if not source.exists():
            raise ValueError(f'Installed game input missing: {source}')
    for name in ('GameData', 'steam_api.dll', 'steam_appid.txt'):
        link = root/'game'/name
        source = config.original_game/name
        # These deliberate asset symlinks point to the user's real installation.
        # Their parent must remain private; an existing unexpected file is kept.
        private_path(config, link.parent)
        if link.is_symlink():
            if link.resolve() != source.resolve():
                raise ValueError(f'Unexpected private asset symlink: {link}')
        elif link.exists():
            raise ValueError(f'Unexpected copied asset at {link}; preserving it')
    for key in ('SteamAppId', 'SteamGameId', 'STEAM_COMPAT_APP_ID'):
        if environment.get(key) not in (None, '', '235460'):
            raise ValueError(f'{key} identifies another app; refusing cross-app launch')
    env = dict(environment)
    env['STEAM_COMPAT_DATA_PATH'] = str(root/'compatdata')
    env['WINEPREFIX'] = str(prefix)
    inherited = env.get('WINEDLLPATH', '')
    dllpath = str(root/'lib/wine')
    env['WINEDLLPATH'] = dllpath + (':'+inherited if inherited else '')
    env.setdefault('WINEDEBUG', '-all')
    env.setdefault('MGR_TRACE_AOT', '')
    env.setdefault('WINEFSYNC', '0')
    env.setdefault('WINEESYNC', '0')
    env.setdefault('PROTON_NO_NTSYNC', '1')
    env['PROTON_LOG_DIR'] = str(root/'logs')
    env['DXVK_LOG_PATH'] = str(root/'logs')
    # Do not synthesize Steam IDs, drop overlay/preload variables, scan another
    # Steam process environment, or select a different Proton/display session.
    bytes_needed = (0 if candidate_hash else original.stat().st_size) + source_dll.stat().st_size + len(registry.encode()) + 65536
    return Plan(config, command_with_candidate(command, original, candidate), env,
                original_hash, candidate_hash, registry, bytes_needed)


def atomic_write(path, data, mode=None):
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix='.'+path.name+'.', delete=False) as stream:
        temporary = Path(stream.name)
        try:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
            if mode is not None:
                os.fchmod(stream.fileno(), mode)
        except BaseException:
            temporary.unlink(missing_ok=True)
            raise
    try:
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def prepare(plan, free_bytes=None):
    config = plan.config
    available = shutil.disk_usage(config.home).free if free_bytes is None else free_bytes
    if available < HEADROOM + plan.bytes_needed:
        raise ValueError('Preparation would leave less than 2 GiB storage free')
    for path in (config.root/'game', config.root/'logs', config.prefix/'drive_c/windows/system32'):
        private_path(config, path).mkdir(parents=True, exist_ok=True)
    if not config.candidate.exists():
        atomic_write(config.candidate, (config.original_game/EXE_NAME).read_bytes(), 0o755)
    if sha256(config.candidate) != config.expected_exe_hash:
        raise ValueError('Private EXE changed during preparation')
    source_dll = config.root/'bin'/CPU_DLL
    destination = private_path(config, config.prefix/'drive_c/windows/system32'/CPU_DLL)
    if not destination.exists() or sha256(destination) != sha256(source_dll):
        atomic_write(destination, source_dll.read_bytes(), 0o644)
    registry = private_path(config, config.prefix/'system.reg')
    if registry.read_text() != plan.registry:
        atomic_write(registry, plan.registry.encode(), registry.stat().st_mode & 0o777)
    for name in ('GameData', 'steam_api.dll', 'steam_appid.txt'):
        source = config.original_game/name
        link = config.root/'game'/name
        if source.exists() and not link.exists() and not link.is_symlink():
            link.symlink_to(source)


def execute(plan, proc_root=Path('/proc')):
    config = plan.config
    private_path(config, config.root).mkdir(parents=True, exist_ok=True)
    with private_path(config, config.root/'run.lock').open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise ValueError('Another MGR candidate launcher holds the run lock')
        processes = existing_game_processes(proc_root)
        if processes:
            raise ValueError(f'Existing MGR processes {processes}; refusing a second instance')
        prepare(plan)
        # Holding the supervisor/lock until Steam's supplied command exits keeps
        # competing launchers out. No second Proton or installed wineserver kill.
        child = subprocess.Popen(plan.command, cwd=config.root/'game', env=plan.environment,
                                 start_new_session=True)
        previous = {}
        def forward(signum, frame):
            del frame
            try:
                os.killpg(child.pid, signum)
            except ProcessLookupError:
                pass
        try:
            for signum in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
                previous[signum] = signal.signal(signum, forward)
            return child.wait()
        finally:
            for signum, handler in previous.items():
                signal.signal(signum, handler)


def describe(plan):
    return {'command': plan.command, 'cwd': str(plan.config.root/'game'),
            'original_exe_sha256': plan.original_hash, 'candidate_exe_sha256': plan.candidate_hash,
            'candidate_copy_needed': plan.candidate_hash is None,
            'bytes_needed_upper_bound': plan.bytes_needed,
            'environment_overrides': {key: plan.environment[key] for key in
                ('STEAM_COMPAT_DATA_PATH', 'WINEPREFIX', 'WINEDLLPATH', 'PROTON_LOG_DIR', 'DXVK_LOG_PATH')},
            'mode': 'AArch64 AOT + genuine Wine/FEX; native Vulkan not yet integrated'}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', '--dry-run', action='store_true', dest='check')
    parser.add_argument('--prepare-only', action='store_true')
    parser.add_argument('--root', type=Path, default=Path.home()/'mgr-aot')
    parser.add_argument('command', nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    command = args.command[1:] if args.command[:1] == ['--'] else args.command
    home = Path.home()
    original = Path(os.environ.get('STEAM_COMPAT_INSTALL_PATH',
                    str(home/'.local/share/Steam/steamapps/common/METAL GEAR RISING REVENGEANCE')))
    config = Config(home, args.root.resolve(), original)
    try:
        plan = build_plan(config, command, os.environ)
        if args.check:
            print(json.dumps(describe(plan), indent=2))
            return 0
        if args.prepare_only:
            with private_path(config, config.root/'run.lock').open('a') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                if existing_game_processes():
                    raise ValueError('MGR is active; private prefix preparation refused')
                prepare(plan)
            print('Private candidate prepared. No command executed.')
            return 0
        return execute(plan)
    except (OSError, ValueError) as error:
        print('MGR Steam wrapper: '+str(error), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
