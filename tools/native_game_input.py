#!/usr/bin/env python3
"""Run on Joyeuse: send one real Return using the existing private Win32 helper.

Never launches MGR. Reconnects to its existing private wineserver, removing
process-local inherited FD/bootstrap values that are invalid in a new process.
"""
import os
from pathlib import Path
import subprocess

home = Path.home()
root = home / 'mgr-aot'
games = []
for process in Path('/proc').iterdir():
    try:
        if 'metal gear' in (process / 'comm').read_text().lower():
            games.append(process)
    except OSError:
        pass
if len(games) != 1:
    raise SystemExit(f'Expected exactly one MGR, found {len(games)}')
env = dict(word.decode(errors='replace').split('=', 1)
           for word in (games[0] / 'environ').read_bytes().split(b'\0') if b'=' in word)
if Path(env.get('WINEPREFIX', '')).resolve() != (root / 'compatdata/pfx').resolve():
    raise SystemExit('Refusing to send input outside the private MGR prefix')
for name in ('WINESERVERSOCKET', 'WINELOADERNOEXEC', 'WINEPRELOADRESERVE'):
    env.pop(name, None)
env['WINEDEBUG'] = '-all'
wine = home / '.local/share/Steam/steamapps/common/Proton 11.0 (ARM64)/files/bin-arm64/wine'
helper = root / 'bin/menu-input.exe'
if not helper.is_file():
    raise SystemExit('Existing private menu-input.exe helper is missing')
result = subprocess.run([str(wine), str(helper)], env=env, capture_output=True,
                        text=True, timeout=20)
print(f'Win32 input helper exit={result.returncode}')
print((result.stdout + result.stderr)[-1800:])
raise SystemExit(result.returncode)
