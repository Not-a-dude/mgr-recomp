#!/usr/bin/env python3
"""ABI/dependency checks for the generated facade; never loads its code."""
import json
from pathlib import Path
import re
import subprocess
import unittest

import pefile
from build_game_d3d9 import ROOT, generate

OUTPUT=ROOT/'analysis/graphics-game-d3d9'

class D3D9FacadeABI(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source,cls.methods=generate(Path('/usr/include/wine/windows/d3d9.h').read_text())

    def find(self,kind,name):
        return next(m for m in self.methods if m['kind']==kind and m['method']==name)

    def test_full_interface_slots_and_original_stack_words(self):
        self.assertEqual(sum(m['kind']==1 for m in self.methods),17)
        self.assertEqual(sum(m['kind']==2 for m in self.methods),119)
        for kind in range(1,14):
            slots=[m['slot'] for m in self.methods if m['kind']==kind]
            self.assertEqual(slots,list(range(len(slots))))
        self.assertEqual(self.find(1,'CreateDevice')['argc'],7)
        self.assertEqual(self.find(2,'DrawIndexedPrimitive')['argc'],7)
        self.assertEqual(self.find(2,'CreateTexture')['argc'],9)
        self.assertEqual(self.find(5,'LockRect')['argc'],4)

    def test_prelude_and_float_return_never_bypass_pe(self):
        exclusions={(m['kind'],m['method']) for m in self.methods if not m['aot_gate']}
        self.assertEqual(exclusions,{(1,'CreateDevice'),(1,'GetAdapterMonitor'),(2,'Reset'),
                                     (2,'GetNPatchMode'),(2,'Present'),(13,'Present')})
        self.assertIn('word_float(nSegments)',self.source)
        self.assertIn('return float_word(',self.source)
        self.assertIn('if(prelude<0)return prelude;',self.source)

    def test_compiled_stdcall_decoration_matches_packet_argc(self):
        if not (OUTPUT/'pe_d3d9.obj').exists():self.skipTest('build facade first')
        symbols=subprocess.check_output(['llvm-nm','--defined-only',OUTPUT/'pe_d3d9.obj'],text=True)
        for method in self.methods:
            symbol=f"_pe_{method['kind']}_{method['method']}@{method['argc']*4}"
            self.assertRegex(symbols,re.escape(symbol)+r'(?:\n|$)')

    def test_built_pe_has_no_renderer_fallback_import(self):
        if not (OUTPUT/'d3d9.dll').exists():self.skipTest('build facade first')
        pe=pefile.PE(str(OUTPUT/'d3d9.dll'))
        self.assertEqual(pe.FILE_HEADER.Machine,0x14c)
        imports={d.dll.decode().lower():[i.name.decode() for i in d.imports] for d in pe.DIRECTORY_ENTRY_IMPORT}
        self.assertEqual(set(imports),{'ntdll.dll','kernel32.dll','user32.dll'})
        self.assertIn('__wine_unix_call',imports['ntdll.dll'])
        exports={s.name.decode() for s in pe.DIRECTORY_ENTRY_EXPORT.symbols if s.name}
        self.assertTrue({'Direct3DCreate9','mgr_graphics_call','mgr_graphics_init'}<=exports)
        manifest=json.loads((OUTPUT/'methods.json').read_text())
        self.assertEqual(len(manifest),len(self.methods))

if __name__=='__main__':unittest.main()
