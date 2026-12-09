#!/usr/bin/env python3
"""Exercise real guest Win32 thunks on native and AArch64/QEMU builds."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('exe', type=Path, help='User-supplied original Steam executable')
    args = parser.parse_args()
    os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])
    os.nice(15)
    with tempfile.TemporaryDirectory(prefix='bootstrap-', dir=ROOT / 'analysis/arm64') as directory:
        work = Path(directory)
        profile = work / 'Профиль 😀'
        profile.mkdir()
        environment = dict(os.environ)
        for key in list(environment):
            if key.lower() in {'userprofile', 'homedrive', 'homepath', 'appdata',
                               'localappdata', 'mgr_user_profile', 'mgr_test_keep'}:
                del environment[key]
        environment.update({'LANG': 'ru_RU.UTF-8', 'LC_ALL': 'ru_RU.UTF-8',
                            'USERPROFILE': 'original-one', 'UserProfile': 'original-two',
                            'HomeDrive': 'Q:', 'HomePath': '\\old',
                            'AppData': 'old-roaming', 'LocalAppData': 'old-local',
                            'MGR_TEST_KEEP': 'Привет 😀'})
        for target in ('x86_64-linux-gnu', 'aarch64-linux-gnu'):
            binary = work / target
            command = ['clang++', '--target=' + target, '-std=c++17', '-O1',
                       '-Wall', '-Wextra', '-Werror', '-Wno-deprecated-literal-operator',
                       '-DADDRESS_SIZE_BITS=32', '-isystem', ROOT / 'third_party/remill/include',
                       '-I', ROOT / 'runtime/arm64']
            if target.startswith('aarch64'):
                command += ['--sysroot=/usr/aarch64-linux-gnu', '-static', '-fuse-ld=lld']
            command += [ROOT / 'runtime/arm64' / name for name in (
                'win32_bootstrap_smoke.cpp', 'win32_bootstrap.cpp', 'win32_files.cpp',
                'win32_sync.cpp', 'guest_memory.cpp', 'pe_image.cpp')]
            subprocess.run([*map(str, command), '-pthread', '-o', str(binary)], check=True)
            run = [str(binary), str(args.exe.resolve())]
            if target.startswith('aarch64'):
                run.insert(0, 'qemu-aarch64-static')
            subprocess.run([*run, 'preserve'], env=environment, check=True)
            subprocess.run([*run, 'override'], env={**environment, 'MGR_USER_PROFILE': str(profile)},
                           check=True)
            for invalid in ('relative-profile', str(work / 'missing-profile')):
                subprocess.run([*run, 'invalid'],
                               env={**environment, 'MGR_USER_PROFILE': invalid}, check=True)
            assert list(profile.iterdir()) == [], 'Bootstrap wrote into the profile directory'
            print(target + ': environment, profile override and bootstrap checks passed', flush=True)


if __name__ == '__main__':
    main()
