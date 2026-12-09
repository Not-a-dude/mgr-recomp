#!/usr/bin/env python3
"""Synthetic CFG checks for conservative graphics-register provenance."""
import unittest
from catalog_graphics import find_typed_calls

NAMES = {'IDirect3DDevice9': [str(i) for i in range(120)], 'IDirect3D9': [str(i) for i in range(17)]}
PREFIX = [(0x100, 'mov', 'eax,DWORD PTR ds:0x1f206d4'), (0x105, 'mov', 'ecx,DWORD PTR [eax]')]

class ProvenanceTests(unittest.TestCase):
    def scan(self, suffix):
        return find_typed_calls(PREFIX + suffix, {0x100}, NAMES)

    def test_register_and_direct_memory_call(self):
        rows = self.scan([(0x107,'mov','edx,DWORD PTR [ecx+0x44]'),(0x10a,'call','edx'),(0x10c,'ret','')])
        self.assertEqual([x['slot'] for x in rows], [17])
        rows = self.scan([(0x107,'call','DWORD PTR [ecx+0x40]'),(0x10a,'ret','')])
        self.assertEqual([x['slot'] for x in rows], [16])

    def test_volatile_and_partial_clobber(self):
        self.assertEqual(self.scan([(0x107,'call','0x200'),(0x10a,'call','DWORD PTR [ecx+0x44]')]), [])
        self.assertEqual(self.scan([(0x107,'mov','cl,0x0'),(0x10a,'call','DWORD PTR [ecx+0x44]')]), [])
        self.assertEqual(self.scan([(0x107,'xchg','ecx,ebx'),(0x10a,'call','DWORD PTR [ecx+0x44]')]), [])

    def test_disagreeing_branch_merge(self):
        rows = self.scan([(0x107,'je','0x115'),(0x109,'mov','ecx,0x0'),(0x10e,'jmp','0x116'),(0x115,'nop',''),(0x116,'call','DWORD PTR [ecx+0x44]'),(0x119,'ret','')])
        self.assertEqual(rows, [])

    def test_early_return_preserves_taken_path(self):
        rows = self.scan([(0x107,'jne','0x110'),(0x109,'ret',''),(0x110,'call','DWORD PTR [ecx+0x44]'),(0x113,'ret','')])
        self.assertEqual([x['slot'] for x in rows], [17])

    def test_matching_branch_merge(self):
        rows = self.scan([(0x107,'je','0x115'),(0x109,'nop',''),(0x10e,'jmp','0x116'),(0x115,'nop',''),(0x116,'call','DWORD PTR [ecx+0x44]'),(0x119,'ret','')])
        self.assertEqual([x['slot'] for x in rows], [17])

if __name__ == '__main__':
    unittest.main()
