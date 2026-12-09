"""Synthetic native Steam route checks: no game files, Wine or device."""
import hashlib
import json
import os
from pathlib import Path
import tempfile
import unittest
import native_steam_run as wrapper
from steam_run import REGISTRY_KEY, EXE_NAME, CPU_DLL

class NativeSteamTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.home = Path(self.tmp.name)
        self.base = self.home/'mgr-aot'
        self.root = self.base/'native-vulkan'
        self.original = self.home/'Steam Library/game'
        self.original.mkdir(parents=True)
        self.data = b'invented executable'
        self.digest = hashlib.sha256(self.data).hexdigest()
        (self.original/EXE_NAME).write_bytes(self.data)
        (self.original/'GameData').mkdir()
        (self.original/'steam_api.dll').write_bytes(b'invented genuine API input')
        for name in ['lib/wine/aarch64-unix/mgr_wine_game.so',
                     'lib/wine/aarch64-unix/mgr_game_graphics.so', 'bin/'+CPU_DLL,
                     'game/d3d9.dll', 'game/d3dx9_43.dll', 'shaders/manifest.json']:
            f=self.root/name; f.parent.mkdir(parents=True,exist_ok=True); f.write_bytes(b'fixture')
        (self.root/'game'/EXE_NAME).write_bytes(self.data)
        for name in ['GameData','steam_api.dll']:
            (self.root/'game'/name).symlink_to(self.original/name)
        receipt=dict(shader_manifest_sha256=wrapper.sha256(self.root/'shaders/manifest.json'),
            bridge_files={n:wrapper.sha256(self.root/'game'/n) for n in ['d3d9.dll','d3dx9_43.dll']})
        (self.root/'deployment-receipt.json').write_text(json.dumps(receipt))
        self.prefix=self.base/'compatdata/pfx'
        (self.prefix/'drive_c/windows/system32').mkdir(parents=True)
        (self.prefix/'drive_c/windows/system32'/CPU_DLL).write_bytes(b'fixture')
        self.reg=REGISTRY_KEY+' 123\n@="mgr_wow64_game_aot.dll"\n\n'
        (self.prefix/'system.reg').write_text(self.reg)
        self.env=dict(STEAM_COMPAT_INSTALL_PATH=str(self.original),SteamAppId='235460',
            DISPLAY=':1',TU_DEBUG='bos',MESA_GPU_TRACES='perfetto',LD_PRELOAD='overlay',
            MGR_RENDERDOC_REQUEST='inherited',VK_INSTANCE_LAYERS='VK_LAYER_RENDERDOC_Capture')
        self.command=['/armada/helper','/Steam Runtime/entry','/Proton/proton',
                      'waitforexitandrun',str(self.original/EXE_NAME),'extra argument']
    def test_astc_and_dump_paths_are_private_opt_in(self):
        _,_,_,env=self.plan()
        self.assertNotIn('MGR_NATIVE_ASTC_CACHE',env)
        self.assertNotIn('MGR_NATIVE_TEXTURE_DUMP',env)
        (self.root/'runtime-flags.json').write_text(json.dumps(dict(MGR_NATIVE_ASTC='1',MGR_NATIVE_TEXTURE_DUMP='1')))
        _,_,_,env=self.plan()
        self.assertEqual(env['MGR_NATIVE_ASTC_CACHE'],str(self.root/'textures-astc'))
        self.assertEqual(env['MGR_NATIVE_TEXTURE_DUMP'],str(self.root/'texture-sources'))
    def tearDown(self):self.tmp.cleanup()
    def plan(self):return wrapper.build_plan(self.home,self.command,self.env,self.digest)
    def test_preserves_steam_command_selects_native_and_private_prefix(self):
        _,root,cmd,env=self.plan()
        self.assertEqual(cmd,self.command[:4]+[str(root/'game'/EXE_NAME),'extra argument'])
        self.assertEqual(env['WINEPREFIX'],str(self.prefix))
        self.assertEqual(env['SteamAppId'],'235460')
        self.assertEqual(env['DISPLAY'],':1')
        self.assertEqual(env['MGR_NATIVE_WIDTH'],'1600')
        self.assertEqual(env['MGR_NATIVE_HEIGHT'],'720')
        self.assertIn('wined3d=',env['WINEDLLOVERRIDES'])
        for key in ['TU_DEBUG','MESA_GPU_TRACES','LD_PRELOAD','MGR_RENDERDOC_REQUEST','VK_INSTANCE_LAYERS']:
            self.assertNotIn(key,env)
        self.assertEqual((self.prefix/'system.reg').read_text(),self.reg)
        self.assertFalse((root/'logs').exists())
    def test_update_and_receipt_mismatch_refuse_without_overwrite(self):
        (self.original/EXE_NAME).write_bytes(b'new Steam build')
        with self.assertRaisesRegex(ValueError,'Unsupported installed'):self.plan()
        self.assertEqual((self.root/'game'/EXE_NAME).read_bytes(),self.data)
        (self.original/EXE_NAME).write_bytes(self.data)
        (self.root/'game/d3d9.dll').write_bytes(b'overwritten')
        with self.assertRaisesRegex(ValueError,'facade differs'):self.plan()
    def test_reset_prefix_rejected_without_repair(self):
        p=self.prefix/'system.reg';p.write_text(REGISTRY_KEY+'\n@="libwow64fex.dll"\n\n')
        before=p.read_bytes()
        with self.assertRaisesRegex(ValueError,'no longer selects'):self.plan()
        self.assertEqual(p.read_bytes(),before)
    def test_wrong_app_and_ambiguous_argv_rejected(self):
        self.env['SteamAppId']='other'
        with self.assertRaisesRegex(ValueError,'another app'):self.plan()
        self.env['SteamAppId']='235460';self.command.append(str(self.original/EXE_NAME))
        with self.assertRaisesRegex(ValueError,'exactly one'):self.plan()

    def test_private_flags_select_cpu_and_gpu_controls_without_steam_edits(self):
        flags = self.root/'runtime-flags.json'
        flags.write_text(json.dumps({'MGR_AOT_HOT_DSP':'1',
                                     'MGR_NATIVE_RECORD_OVERLAP':'0',
                                     'MGR_NATIVE_DEFER_READBACK':'0',
                                     'MGR_NATIVE_MAIN_BIG_CORES':'1',
                                     'MGR_NATIVE_CPU_PHASES':'0'}))
        _, _, cmd, env = self.plan()
        self.assertEqual(env['MGR_AOT_HOT_DSP'], '1')
        self.assertEqual(env['MGR_NATIVE_RECORD_OVERLAP'], '0')
        self.assertEqual(env['MGR_NATIVE_DEFER_READBACK'], '0')
        self.assertEqual(env['MGR_NATIVE_MAIN_BIG_CORES'], '1')
        self.assertEqual(env['MGR_NATIVE_CPU_PHASES'], '0')
        self.assertEqual(cmd[-1], 'extra argument')
        self.assertEqual((self.prefix/'system.reg').read_text(), self.reg)
        self.assertEqual(env['MGR_NATIVE_WIDTH'], '1600')
        self.assertEqual(env['MGR_NATIVE_HEIGHT'], '720')

    def test_private_flags_reject_other_environment_and_non_boolean_values(self):
        flags = self.root/'runtime-flags.json'
        for value in ({'TU_DEBUG':'bos'}, {'MGR_AOT_HOT_DSP':True},
                      {'MGR_NATIVE_RECORD_OVERLAP':'yes'}, ['MGR_AOT_HOT_DSP']):
            flags.write_text(json.dumps(value))
            with self.assertRaisesRegex(ValueError, 'Invalid private'):
                self.plan()

    def test_shadow_clip_policy_has_its_own_bounded_enum(self):
        flags = self.root/'runtime-flags.json'
        for value in ['0','1','2']:
            flags.write_text(json.dumps({'MGR_NATIVE_SHADOW_CLIP_POLICY':value}))
            self.assertEqual(self.plan()[3]['MGR_NATIVE_SHADOW_CLIP_POLICY'],value)
        for values in [{'MGR_NATIVE_SHADOW_CLIP_POLICY':'3'}, {'MGR_NATIVE_RECORD_OVERLAP':'2'}]:
            flags.write_text(json.dumps(values))
            with self.assertRaisesRegex(ValueError,'Invalid private'):self.plan()

    def test_renderdoc_is_explicit_private_and_does_not_prepare_files_in_check(self):
        config, root, _, clean = self.plan()
        with self.assertRaisesRegex(ValueError, 'Prepare the private'):
            wrapper.renderdoc_environment(config, root/'logs/fixture')
        capture_root = self.base/'tools/renderdoc-1.46'
        library = capture_root/'usr/lib64/renderdoc/librenderdoc.so'
        layer = capture_root/'layer/renderdoc_capture.json'
        library.parent.mkdir(parents=True);library.write_bytes(b'fixture')
        layer.parent.mkdir(parents=True)
        layer.write_text(json.dumps({'layer':dict(name='VK_LAYER_RENDERDOC_Capture',library_path=str(library))}))
        env = wrapper.renderdoc_environment(config, root/'logs/fixture')
        self.assertEqual(env['VK_INSTANCE_LAYERS'], 'VK_LAYER_RENDERDOC_Capture')
        self.assertNotIn('VK_LAYER_PATH', env)
        self.assertEqual(env['VK_ADD_LAYER_PATH'], str(layer.parent))
        self.assertTrue(env['MGR_RENDERDOC_REQUEST'].startswith(str(root/'logs/fixture/renderdoc')))
        self.assertNotIn('VK_INSTANCE_LAYERS', clean)
        self.assertFalse((root/'logs').exists())
        layer.write_text(json.dumps({'layer':dict(name='VK_LAYER_RENDERDOC_Capture',library_path='/system/library.so')}))
        with self.assertRaisesRegex(ValueError, 'does not refer'):
            wrapper.renderdoc_environment(config, root/'logs/fixture')

if __name__=='__main__':unittest.main()
