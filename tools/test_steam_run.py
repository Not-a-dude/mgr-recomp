#!/usr/bin/env python3
"""Synthetic launch argv/environment/staging tests. No game/Wine is executed."""
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

import steam_run as launcher


class SteamLaunchTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='mgr-steam-fixture-')
        self.home = Path(self.temp.name)
        self.root = self.home/'mgr-aot'
        self.original = self.home/'Steam Library/steamapps/common/METAL GEAR RISING REVENGEANCE'
        self.original.mkdir(parents=True)
        self.data = b'invented EXE fixture, not game data'
        (self.original/launcher.EXE_NAME).write_bytes(self.data)
        (self.original/'GameData').mkdir()
        (self.original/'steam_api.dll').write_bytes(b'genuine-input-fixture')
        self.prefix = self.root/'compatdata/pfx'
        (self.prefix/'drive_c/windows/system32').mkdir(parents=True)
        self.registry = ('WINE REGISTRY Version 2\n\n'+launcher.REGISTRY_KEY+
                         ' 123\n@="libwow64fex.dll"\n"other"="kept"\n\n[Unrelated] 99\n@="keep-me"\n')
        # Keep the Wine timestamp after ']' to exercise the real .reg syntax.
        (self.prefix/'system.reg').write_text(self.registry)
        (self.root/'bin').mkdir()
        (self.root/'bin'/launcher.CPU_DLL).write_bytes(b'synthetic arm64 CPU DLL')
        (self.root/'lib/wine/aarch64-unix').mkdir(parents=True)
        (self.root/'lib/wine/aarch64-unix/mgr_wine_game.so').write_bytes(b'synthetic ARM64 ELF')
        self.config = launcher.Config(self.home,self.root,self.original,hashlib.sha256(self.data).hexdigest())
        self.env = dict(os.environ)
        self.env.update({'SteamAppId':'235460','SteamGameId':'235460','STEAM_COMPAT_APP_ID':'235460',
                         'WINEDLLPATH':'/existing/wine','DISPLAY':':1','WAYLAND_DISPLAY':'gamescope-0',
                         'LD_PRELOAD':'preserved-overlay-fixture'})
        self.proc = self.home/'proc';self.proc.mkdir()

    def tearDown(self):
        self.temp.cleanup()

    def command(self):
        return ['/usr/libexec/armada/armada-game-launch','/runtime with spaces/_v2-entry-point',
                '--verb=waitforexitandrun','--','/Proton 11 ARM64/proton','waitforexitandrun',
                str(self.original/launcher.EXE_NAME),'--user-option','value with spaces']

    def plan(self,command=None):
        return launcher.build_plan(self.config,command or self.command(),self.env)

    def test_exact_argument_replacement_preserves_runtime_and_extra_args(self):
        original = self.command();plan=self.plan(original)
        expected=list(original);expected[6]=str(self.config.candidate)
        self.assertEqual(plan.command,expected)
        self.assertEqual(plan.environment['LD_PRELOAD'],self.env['LD_PRELOAD'])
        self.assertEqual(plan.environment['DISPLAY'],':1')
        self.assertEqual(plan.environment['SteamAppId'],'235460')
        self.assertEqual(plan.environment['WINEDLLPATH'],str(self.root/'lib/wine')+':/existing/wine')
        self.assertEqual(plan.environment['STEAM_COMPAT_DATA_PATH'],str(self.root/'compatdata'))
        self.assertFalse(self.config.candidate.exists())
        self.assertEqual((self.prefix/'system.reg').read_text(),self.registry)
        self.assertFalse((self.root/'logs').exists())

    def test_wrong_and_ambiguous_exe_args_rejected(self):
        with self.assertRaises(ValueError):self.plan(['/bin/true','another.exe'])
        with self.assertRaises(ValueError):self.plan(self.command()+[str(self.original/launcher.EXE_NAME)])

    def test_pinned_hash_and_existing_candidate_protection(self):
        (self.original/launcher.EXE_NAME).write_bytes(b'new unsupported Steam update')
        with self.assertRaisesRegex(ValueError,'Unsupported installed'):self.plan()
        (self.original/launcher.EXE_NAME).write_bytes(self.data)
        self.config.candidate.parent.mkdir();self.config.candidate.write_bytes(b'precious old patched candidate')
        with self.assertRaisesRegex(ValueError,'preserving'):self.plan()
        self.assertEqual(self.config.candidate.read_bytes(),b'precious old patched candidate')

    def test_private_paths_and_candidate_symlink_escape_rejected(self):
        (self.root/'game').mkdir();self.config.candidate.symlink_to(self.original/launcher.EXE_NAME)
        with self.assertRaises(ValueError):self.plan()
        outside=self.home/'outside-prefix';outside.mkdir()
        with self.assertRaises(ValueError):launcher.private_path(self.config,outside/'system.reg')

    def test_prepare_keeps_original_files_and_registry_sections(self):
        plan=self.plan();before=(self.original/launcher.EXE_NAME).read_bytes()
        launcher.prepare(plan,free_bytes=launcher.HEADROOM+plan.bytes_needed)
        self.assertEqual((self.original/launcher.EXE_NAME).read_bytes(),before)
        self.assertEqual(self.config.candidate.read_bytes(),before)
        self.assertFalse(self.config.candidate.is_symlink())
        self.assertTrue((self.root/'game/GameData').is_symlink())
        self.assertEqual((self.root/'game/steam_api.dll').resolve(),self.original/'steam_api.dll')
        result=(self.prefix/'system.reg').read_text()
        self.assertIn(launcher.REGISTRY_KEY+' 123\n',result)
        self.assertIn('@="'+launcher.CPU_DLL+'"\n"other"="kept"',result)
        self.assertTrue(result.endswith('[Unrelated] 99\n@="keep-me"\n'))
        self.assertEqual((self.prefix/'drive_c/windows/system32'/launcher.CPU_DLL).read_bytes(),
                         (self.root/'bin'/launcher.CPU_DLL).read_bytes())

    def test_headroom_failure_does_not_write_candidate(self):
        plan=self.plan()
        with self.assertRaisesRegex(ValueError,'2 GiB'):
            launcher.prepare(plan,free_bytes=launcher.HEADROOM+plan.bytes_needed-1)
        self.assertFalse(self.config.candidate.exists())

    def add_process(self,pid,comm,args):
        p=self.proc/str(pid);p.mkdir()
        (p/'comm').write_text(comm+'\n')
        (p/'cmdline').write_bytes(b'\0'.join(arg.encode() for arg in args)+b'\0')

    def test_process_guard_ignores_steam_and_proton_supervisors(self):
        exe=str(self.original/launcher.EXE_NAME)
        self.add_process(1,'steam',['steam',exe])
        self.add_process(2,'python3',['python3','proton','waitforexitandrun',exe])
        self.add_process(3,'reaper',['reaper',exe])
        self.assertEqual(launcher.existing_game_processes(self.proc,own_pid=99),[])
        self.add_process(4,'METAL GEAR RISI',[exe])
        self.add_process(5,'wine64',['wine64',r'Z:\game\METAL GEAR RISING REVENGEANCE.exe'])
        self.assertEqual(launcher.existing_game_processes(self.proc,own_pid=99),[4,5])

    def test_fake_steam_command_observes_argv_env_and_held_lock(self):
        observer=self.home/'observer.py';output=self.home/'observed.json'
        observer.write_text('''import fcntl,json,os,pathlib,sys
lock=pathlib.Path(os.environ["STEAM_COMPAT_DATA_PATH"]).parent/"run.lock"
with lock.open("r") as file:
 try:fcntl.flock(file,fcntl.LOCK_EX|fcntl.LOCK_NB);held=False
 except BlockingIOError:held=True
pathlib.Path(sys.argv[1]).write_text(json.dumps({"args":sys.argv[2:],"prefix":os.environ["WINEPREFIX"],"steam":os.environ["SteamAppId"],"session":os.environ["WAYLAND_DISPLAY"],"lock_held":held,"cwd":os.getcwd()}))
''')
        env=dict(self.env);env.pop('LD_PRELOAD') # invented preload is not an ELF library.
        plan=launcher.build_plan(self.config,[sys.executable,str(observer),str(output),
                   str(self.original/launcher.EXE_NAME),'trailing value with spaces'],env)
        with patch.object(launcher.shutil,'disk_usage') as disk:
            disk.return_value.free=launcher.HEADROOM+plan.bytes_needed
            self.assertEqual(launcher.execute(plan,proc_root=self.proc),0)
        seen=json.loads(output.read_text())
        self.assertEqual(seen['args'],[str(self.config.candidate),'trailing value with spaces'])
        self.assertEqual(seen['prefix'],str(self.prefix))
        self.assertEqual(seen['session'],'gamescope-0')
        self.assertTrue(seen['lock_held'])
        self.assertEqual(seen['cwd'],str(self.root/'game'))

    def test_cross_app_identity_rejected(self):
        env=dict(self.env);env['SteamAppId']='999'
        with self.assertRaises(ValueError):launcher.build_plan(self.config,self.command(),env)


if __name__=='__main__':unittest.main()
