#!/usr/bin/env python3
"""Invented staging identities and exact DEF literal validation."""
import copy
import hashlib
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import prepare_game_graphics as stage
from test_sm3_to_spirv import blob,ins,reg,declaration

class UboVariantStagingTests(unittest.TestCase):
    def test_optional_stage_pins_input_canonical_spirv_and_exact_defs(self):
        payload=blob('vert',declaration(1,0,0),declaration(6,0,0),
                     ins(81,reg(2,8,True),0x80000000,1,0x7fc12345,0x7f800000),
                     ins(46,reg(3,0,True),reg(1)),
                     ins(1,reg(6,0,True),reg(2,40,relative=True),reg(3)))
        digest=hashlib.sha256(payload).hexdigest();canonical=hashlib.sha256(payload[:stage.bytecode_end(payload)]).hexdigest()
        ordinary={'sha256':digest,'stage':'vert'}
        with tempfile.TemporaryDirectory() as temp:
            out=Path(temp);source=out/'source-ubo-def.spv';source.write_bytes(b'\x03\x02\x23\x07'+b'fixture')
            variant={'sha256':digest,'stage':'vert','ubo_override_abi':1,'float_defs':[{'register':8,'bits':[0x80000000,1,0x7fc12345,0x7f800000]}],
                     'spirv':str(source),'spirv_sha256':hashlib.sha256(source.read_bytes()).hexdigest()}
            result=stage.stage_ubo_variant(ordinary,variant,payload,out,canonical)
            self.assertEqual(result['ubo_override_canonical_sha256'],canonical)
            self.assertEqual(result['float_defs'],variant['float_defs'])
            for key,value in [('stage','frag'),('ubo_override_abi',2),('sha256','0'*64),
                              ('fp16_arithmetic_instructions',1),
                              ('float_defs',[{'register':8,'bits':[0,1,0x7fc12345,0x7f800000]}])]:
                forged=copy.deepcopy(variant);forged[key]=value
                with self.assertRaises(ValueError):stage.stage_ubo_variant(ordinary,forged,payload,out,canonical)
            with self.assertRaises(ValueError):stage.stage_ubo_variant(ordinary,variant,payload,out,'0'*64)
            forged_ordinary=dict(ordinary,sha256='0'*64)
            with self.assertRaises(ValueError):stage.validate_ubo_variant(forged_ordinary,variant,payload)
            source.write_bytes(b'changed')
            with self.assertRaises(ValueError):stage.stage_ubo_variant(ordinary,variant,payload,out,canonical)

    def test_optional_stage_rejects_static_only_or_def_free_shader(self):
        for payload in [blob('vert',ins(81,reg(2,8,True),0,0,0,0),
                             ins(1,reg(6,0,True),reg(2,8))),
                        blob('vert',ins(1,reg(6,0,True),reg(2,40,relative=True),reg(3)))]:
            digest=hashlib.sha256(payload).hexdigest()
            ordinary={'sha256':digest,'stage':'vert'}
            variant={'sha256':digest,'stage':'vert','ubo_override_abi':1,
                     'float_defs':stage.float_defs(stage.parse_shader(payload))}
            with self.assertRaises(ValueError):stage.validate_ubo_variant(ordinary,variant,payload)

class PointSpriteStagingTests(unittest.TestCase):
    def test_point_variant_pins_payload_canonical_alpha_origin_and_file(self):
        payload=blob('frag',declaration(1,0),ins(1,reg(8,0,True),reg(1,0)))
        digest=hashlib.sha256(payload).hexdigest()
        ordinary={'sha256':digest,'stage':'frag','declarations':[{'semantic':'texcoord'}],
                  'samplers':[],'writes_depth':False,'alpha_test_specialization':{'enable':{'id':0}}}
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp);source=root/'source-point-sprite.spv';output=root/'staged';output.mkdir()
            source.write_bytes(b'\x03\x02\x23\x07'+b'fixture')
            variant=dict(ordinary,point_sprite_abi=1,point_coord_origin='upper-left',
                         point_sprite_texcoord_mask=1,fp16_arithmetic_instructions=0,
                         spirv=str(source),spirv_sha256=hashlib.sha256(source.read_bytes()).hexdigest())
            with patch.object(stage,'POINT_SPRITE_INPUTS',{digest}):
                result=stage.stage_point_sprite_variant(ordinary,variant,payload,output,digest)
                self.assertEqual((output/result['point_sprite_file']).read_bytes(),source.read_bytes())
                self.assertEqual(result['point_sprite_coord_origin'],'upper-left')
                self.assertEqual(result['point_sprite_canonical_sha256'],digest)
                self.assertEqual(result['point_sprite_texcoord_mask'],1)
                for key,value in [('stage','vert'),('point_sprite_abi',2),('sha256','0'*64),
                                  ('point_coord_origin','lower-left'),('point_sprite_texcoord_mask',0),
                                  ('fp16_arithmetic_instructions',1),('alpha_test_specialization',None),
                                  ('declarations',[]),('samplers',[{}]),('writes_depth',True)]:
                    forged=copy.deepcopy(variant);forged[key]=value
                    with self.assertRaises(ValueError):stage.stage_point_sprite_variant(ordinary,forged,payload,output,digest)
                with self.assertRaises(ValueError):stage.stage_point_sprite_variant(ordinary,variant,payload,output,'0'*64)
                source.write_bytes(b'changed')
                with self.assertRaises(ValueError):stage.stage_point_sprite_variant(ordinary,variant,payload,output,digest)
            with self.assertRaises(ValueError):stage.stage_point_sprite_variant(ordinary,variant,payload,output,digest)
class QueryCounterStagingTests(unittest.TestCase):
    def test_counter_identity_and_coverage_guards(self):
        payload=blob('frag',ins(1,reg(8,0,True),reg(2)))
        digest=hashlib.sha256(payload).hexdigest()
        ordinary={'sha256':digest,'stage':'frag','declarations':[], 'samplers':[],
                  'writes_depth':False,'original_discard':False,'has_discard':True}
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp);source=root/'counter.spv';out=root/'stage';out.mkdir()
            source.write_bytes(b'\x03\x02\x23\x07fixture')
            variant=dict(ordinary,has_discard=False,query_counter_abi=2,query_counter_banks=32,
                         spirv=str(source),spirv_sha256=hashlib.sha256(source.read_bytes()).hexdigest())
            result=stage.stage_query_counter_variant(ordinary,variant,payload,out,digest)
            self.assertEqual(result['query_counter_canonical_sha256'],digest)
            self.assertEqual((out/result['query_counter_file']).read_bytes(),source.read_bytes())
            for key,value in [('sha256','0'*64),('stage','vert'),('query_counter_abi',1),('query_counter_banks',1),
                              ('has_discard',True),('writes_depth',True),('fp16_arithmetic_instructions',1),
                              ('alpha_test_specialization',{'enabled':0}),('uniform_texture_sampler_mask',1),
                              ('declarations',[{}]),('samplers',[{}])]:
                with self.assertRaises(ValueError):
                    stage.stage_query_counter_variant(ordinary,dict(variant,**{key:value}),payload,out,digest)
            with self.assertRaises(ValueError):
                stage.stage_query_counter_variant(ordinary,variant,payload,out,'0'*64)
            source.write_bytes(b'changed')
            with self.assertRaises(ValueError):
                stage.stage_query_counter_variant(ordinary,variant,payload,out,digest)

class RgbaStagingTests(unittest.TestCase):
    def test_chain_variant_checks_original_coverage_and_coordinate_plan(self):
        from sm3_to_spirv import compile_shader
        from test_sm3_to_spirv import sampler
        payload=blob('frag',sampler(),ins(2,reg(0,0,True),reg(2),reg(2,1)),
                     ins(66,reg(0,1,True),reg(0),reg(10)),
                     ins(5,reg(8,0,True),reg(0,1),reg(2,2)))
        digest=hashlib.sha256(payload).hexdigest()
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp);out=root/'staged';out.mkdir()
            ordinary=compile_shader(payload,root,alpha_test=True)
            variant=compile_shader(payload,root,alpha_test=True,color_fp16=True,
                                   color_fp16_texture=True,color_fp16_sfu=True)
            result=stage.stage_chain_variant(ordinary,variant,payload,out,digest)
            self.assertEqual(result['chain_half_abi'],6)
            for key,value in [('sha256','0'*64),('color_fp16_abi',5),('color_fp16_chain_spec_id',402),
                              ('color_fp16_alpha',True),('color_fp16_texture',False),('color_fp16_sfu',False),
                              ('color_fp16_packed_sources',[5]),('writes_depth',True),
                              ('original_discard',True),('color_fp16_masks',{'1':'xyzw'})]:
                with self.assertRaises(ValueError):
                    stage.stage_chain_variant(ordinary,dict(variant,**{key:value}),payload,out,digest)

    def test_rgba_pins_actual_compiler_coordinates_coverage_and_module(self):
        from sm3_to_spirv import compile_shader
        from test_sm3_to_spirv import sampler
        payload=blob('frag',sampler(),ins(2,reg(0,0,True),reg(2),reg(2,1)),
                     ins(66,reg(0,1,True),reg(0),reg(10)),
                     ins(5,reg(8,0,True),reg(0,1),reg(2,2)))
        digest=hashlib.sha256(payload).hexdigest()
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp);out=root/'staged';out.mkdir()
            ordinary=compile_shader(payload,root,alpha_test=True)
            variant=compile_shader(payload,root,alpha_test=True,color_fp16=True,color_fp16_alpha=True)
            result=stage.stage_rgba_variant(ordinary,variant,payload,out,digest)
            self.assertEqual(result['rgba_half_abi'],3)
            self.assertEqual((out/result['rgba_half_file']).read_bytes(),Path(variant['spirv']).read_bytes())
            for key,value in [('sha256','0'*64),('color_fp16_abi',2),('color_fp16_alpha_test_guard',False),
                              ('color_fp16_alpha',False),('writes_depth',True),('color_fp16_spec_id',401),
                              ('original_discard',True),('color_fp16_masks',{'1':'xyzw'})]:
                with self.assertRaises(ValueError):
                    stage.stage_rgba_variant(ordinary,dict(variant,**{key:value}),payload,out,digest)
            Path(variant['spirv']).write_bytes(b'changed')
            with self.assertRaises(ValueError):stage.stage_rgba_variant(ordinary,variant,payload,out,digest)

if __name__=='__main__':unittest.main()
