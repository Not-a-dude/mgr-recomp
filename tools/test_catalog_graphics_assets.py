#!/usr/bin/env python3
"""Synthetic parser boundaries only; no shipped game bytes or execution."""
import struct
import unittest
from catalog_graphics_assets import dat_entries, shader_metadata, utf_table, decode_sm3_instruction, summarize_sm3_features


class GraphicsParsers(unittest.TestCase):
    def test_dat_directory_and_extent(self):
        b=bytearray(64)
        b[:4]=b'DAT\0'
        struct.pack_into('<6I',b,4,1,32,36,40,52,56)
        struct.pack_into('<I',b,32,60)
        b[36:40]=b'vso\0'
        struct.pack_into('<I',b,40,8)
        b[44:52]=b'a.vso\0\0\0'
        struct.pack_into('<I',b,52,4)
        self.assertEqual(dat_entries(b)[0]['offset'],60)
        struct.pack_into('<I',b,52,5)
        with self.assertRaises(ValueError): dat_entries(b)
        struct.pack_into('<I',b,52,4)
        struct.pack_into('<I',b,40,999)
        with self.assertRaises(ValueError): dat_entries(b)

    def test_shader_end_is_required(self):
        self.assertEqual(shader_metadata(struct.pack('<2I',0xfffe0300,0xffff))['stage'],'vertex')
        with self.assertRaises(ValueError): shader_metadata(struct.pack('<2I',0xffff0300,0))
        with self.assertRaises(ValueError): shader_metadata(struct.pack('<3I',0xffff0300,0xffff,1))

    def test_shader_truncated_instruction(self):
        with self.assertRaises(ValueError):
            shader_metadata(struct.pack('<3I',0xfffe0300,0x03000001,0xffff))

    def test_shader_truncated_comment(self):
        with self.assertRaises(ValueError):
            shader_metadata(struct.pack('<3I',0xfffe0300,0x0005fffe,0xffff))

    def test_shader_truncated_ctab(self):
        with self.assertRaises(ValueError):
            shader_metadata(struct.pack('<4I',0xfffe0300,0x0001fffe,0x42415443,0xffff))
        # A CTAB header advertising one constant outside its declared comment.
        ctab=b'CTAB'+struct.pack('<7I',28,0,0xfffe0300,1,28,0,0)
        with self.assertRaises(ValueError):
            shader_metadata(struct.pack('<2I',0xfffe0300,(len(ctab)//4<<16)|0xfffe)+ctab+struct.pack('<I',0xffff))

    def reg(self, typ, index=0, *, source=False, extra=0):
        return 0x80000000 | (typ&7)<<28 | (typ&0x18)<<8 | index | (0x00e40000 if source else 0x000f0000) | extra

    def test_sm3_literal_definitions_do_not_decode_as_registers(self):
        # Literal bit patterns intentionally look invalid as register operands.
        for opcode,typ,kind,literals in ((81,2,'float32',[0,0x7fc00000,0xffffffff,0x3f800000]),
                                        (48,7,'int32',[0xffffffff,0,1,2]),
                                        (47,14,'bool',[1])):
            words=[self.reg(typ,3)]+literals
            ins=decode_sm3_instruction(opcode|len(words)<<24,words)
            self.assertEqual(len(ins['operands']),1)
            self.assertEqual(ins['immediates'],{'type':kind,'count':len(literals)})
            with self.assertRaises(ValueError): decode_sm3_instruction(opcode|(len(words)-1)<<24,words[:-1])

    def test_sm3_relative_source_and_modifiers(self):
        words=[self.reg(0,2,extra=1<<20),self.reg(2,7,source=True,extra=0x2000|1<<24),self.reg(3,source=True)]
        ins=decode_sm3_instruction(1|len(words)<<24,words)
        src=ins['operands'][1]
        self.assertEqual(src['register_index'],7)
        self.assertEqual(src['source_modifier'],'negate')
        self.assertEqual(src['relative_address']['register_type'],'addr_or_texture')
        self.assertEqual(ins['operands'][0]['destination_modifier'],1)
        altered=decode_sm3_instruction(1|2<<24,[self.reg(0)&~0x000e0000,
                    (self.reg(1,source=True)&~0x00ff0000)|0x00aa0000|11<<24])
        self.assertEqual(altered['operands'][0]['write_mask'],'x')
        self.assertEqual(altered['operands'][1]['swizzle'],'zzzz')
        self.assertEqual(altered['operands'][1]['source_modifier'],'absolute')
        self.assertEqual(summarize_sm3_features([ins])['relative_registers'],{'source:float_const':1})
        with self.assertRaises(ValueError): decode_sm3_instruction(1|2<<24,words[:-1])

    def test_sm3_declarations_controls_and_sampler_split_type(self):
        sampler=decode_sm3_instruction(31|2<<24,[0x80000000|3<<27,self.reg(10,15)])
        self.assertEqual(sampler['declaration'],{'sampler_type':'cube'})
        self.assertEqual(sampler['operands'][0]['register_index'],15)
        semantic=decode_sm3_instruction(31|2<<24,[0x80000000|9<<16|5,self.reg(1,2)])
        self.assertEqual(semantic['declaration'],{'semantic':'texcoord','semantic_index':9})
        texture=decode_sm3_instruction(66|3<<24|1<<16,[self.reg(0),self.reg(1,source=True),self.reg(10,source=True)])
        self.assertEqual(texture['instruction_control'],1)

    def test_sm3_predicate_and_operand_shape_boundaries(self):
        words=[self.reg(0),self.reg(19,source=True),self.reg(1,source=True)]
        ins=decode_sm3_instruction(1|3<<24|1<<28,words)
        self.assertTrue(ins['predicated'])
        self.assertEqual(ins['predicate']['register_type'],'predicate')
        with self.assertRaises(ValueError): decode_sm3_instruction(1|2<<24,[self.reg(0),0])
        with self.assertRaises(ValueError): decode_sm3_instruction(1|3<<24,[self.reg(0),self.reg(1,source=True),self.reg(1,source=True)])
        # TEXKILL has one encoded destination-form register and no source token.
        self.assertEqual(len(decode_sm3_instruction(65|1<<24,[self.reg(0)])['operands']),1)

    def utf_fixture(self):
        # @UTF header, one per-row uint32 column, a row and string table.
        b=bytearray(50); b[:4]=b'@UTF'
        struct.pack_into('>5I2HI',b,4,42,29,33,42,0,1,4,1)
        b[32]=0x54; struct.pack_into('>I',b,33,2)
        struct.pack_into('>I',b,37,123)
        b[41:50]=b'T\0number\0'
        return b

    def test_utf_row_and_bounds(self):
        b=self.utf_fixture()
        self.assertEqual(utf_table(b),[{'number':123}])
        with self.assertRaises(ValueError): utf_table(b[:-1])
        struct.pack_into('>I',b,8,1000)
        with self.assertRaises(ValueError): utf_table(b)

    def test_utf_string_cannot_escape_table(self):
        b=self.utf_fixture()+b'escaped\0'
        struct.pack_into('>I',b,33,9)
        with self.assertRaises(ValueError): utf_table(b)


if __name__=='__main__': unittest.main()
