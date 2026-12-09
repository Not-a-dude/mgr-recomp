#!/usr/bin/env python3
"""Invented SM3 fixtures only: semantic lowering/precision/bounds, no game data."""
import struct
import re
import tempfile
from pathlib import Path
import subprocess
import unittest

from sm3_to_spirv import (ALPHA_TEST_SPECIALIZATION, Emitter, Unsupported,
                         alpha_test_source, compile_shader, parse_shader,
                         uniform_texture_source, float_defs, ubo_def_eligible)


def reg(typ, n=0, dest=False, mask=15, modifier=0, relative=False):
    bits=0x80000000|((typ&7)<<28)|((typ&0x18)<<8)|n
    bits|=(mask<<16 if dest else 0xe4<<16)
    bits|=modifier<<(20 if dest else 24)
    if relative:bits|=0x2000
    return bits


def ins(op,*operands,control=0):
    return [(len(operands)<<24)|(control<<16)|op,*operands]


def blob(stage,*instructions):
    words=[0xfffe0300 if stage=='vert' else 0xffff0300]
    for item in instructions:words.extend(item)
    words.append(0xffff)
    return struct.pack('<'+str(len(words))+'I',*words)


def declaration(typ,n=0,semantic=5,index=0):
    return ins(31,0x80000000|semantic|(index<<16),reg(typ,n,True))


def sampler(n=0,cube=False):
    return ins(31,0x80000000|((3 if cube else 2)<<27),reg(10,n,True))


class ShaderCompilerTests(unittest.TestCase):
    @staticmethod
    def predicate_fixture(protected=False, constant=0xbf800000, modifier=0):
        def sw(typ,n,c,neg=False):
            return (reg(typ,n,modifier=int(neg)) & ~(255<<16)) | (('xyzw'.index(c)*85)<<16)
        return blob('frag',
            ins(81,reg(2,0,True),0,0x3f800000,0x80000000,constant),
            ins(5,reg(0,0,True,mask=8),sw(2,3,'x'),sw(2,4,'x')),
            ins(88,reg(0,1,True,mask=8),sw(0,0,'w',True),sw(2,0,'x'),sw(2,0,'y')),
            ins(88,reg(0,0,True,mask=8),sw(0,0,'w'),sw(2,0,'z'),sw(2,0,'w')),
            ins(2,reg(0,0,True,mask=8,modifier=modifier),sw(0,0,'w'),sw(0,1,'w')),
            ins(88,reg(0,0,True,mask=8),sw(0,0,'w'),sw(0,0,'w',True),sw(2,0,'z')),
            ins(88,reg(8,0,True,mask=7),sw(0,0,'w'),reg(2,7),reg(2,8)),
            ins(1,reg(9 if protected else 8,0,True,mask=1 if protected else 8),sw(0,0,'w') if protected else sw(2,0,'y')))

    def test_predicate_fold_exact_for_every_half_encoding(self):
        for bits in range(65536):
            w=struct.unpack('<e',struct.pack('<H',bits))[0]
            a=0.0 if -w>=0 else 1.0
            b=-0.0 if w>=0 else -1.0
            s=a+b
            t=-s if s>=0 else -0.0
            folded=-1.0 if w>0 else -0.0
            self.assertEqual(struct.pack('<e',t),struct.pack('<e',folded),hex(bits))
            self.assertEqual(t>=0,folded>=0,hex(bits))

    def test_predicate_folding_preserves_protected_paths_and_specializations(self):
        from sm3_to_spirv import color_half_masks,color_predicate_folds
        data=self.predicate_fixture();ir=parse_shader(data)
        masks=color_half_masks(ir,texture_outputs=True,sfu_outputs=True)
        self.assertEqual(sum(v=='positive-mask' for v in color_predicate_folds(ir,masks).values()),1)
        for altered in [self.predicate_fixture(protected=True),self.predicate_fixture(constant=0),self.predicate_fixture(modifier=1)]:
            parsed=parse_shader(altered)
            self.assertFalse(color_predicate_folds(parsed,color_half_masks(parsed,texture_outputs=True,sfu_outputs=True)))
        with tempfile.TemporaryDirectory() as temp:
            result=compile_shader(data,Path(temp),alpha_test=True,color_fp16=True,color_fp16_sfu=True,fold_color_predicates=True)
            self.assertEqual(result['color_predicate_folds'],1)
            self.assertEqual(result['color_predicate_spec_id'],402)
            self.assertEqual(result['color_fp16_chain_spec_id'],401)
            dis=subprocess.check_output(['spirv-dis',result['spirv']],text=True)
            self.assertIn('SpecId 402',dis)
            # Both branches compile; the unfused branch remains a real control.
            for value in ('true','false'):
                subprocess.run(['spirv-opt','--set-spec-const-default-value',f'400:true 401:true 402:{value} 0:false',
                                '--freeze-spec-const','--fold-spec-const-op-composite','-O',result['spirv'],
                                '-o',str(Path(temp)/('fold-'+value+'.spv'))],check=True,capture_output=True)

    def test_half_sfu_extends_color_chain_without_rounding_direct_position_input(self):
        data=blob('frag',declaration(1),
                  ins(5,reg(0,0,True),reg(2,5),reg(2,6)),
                  ins(32,reg(0,0,True,mask=1),reg(0),reg(2,7)),
                  ins(36,reg(0,1,True,mask=7),reg(1)),
                  ins(2,reg(8,0,True,mask=7),reg(0),reg(0,1)),
                  ins(1,reg(8,0,True,mask=8),reg(2,8)))
        emitter=Emitter(parse_shader(data),color_fp16=True,color_fp16_sfu=True)
        source=emitter.emit()
        self.assertIn('f16vec4(pow(',source)
        self.assertIn('vec4(normalize(((v0).xyzw).xyz),0.0)',source)
        self.assertNotIn('f16vec4(normalize',source)
        with tempfile.TemporaryDirectory() as temp:
            result=compile_shader(data,Path(temp),alpha_test=True,color_fp16=True,color_fp16_sfu=True)
            dis=subprocess.check_output(['spirv-dis',result['spirv']],text=True)
            self.assertEqual(result['color_fp16_abi'],6)
            self.assertEqual(result['color_fp16_chain_spec_id'],401)
            self.assertRegex(dis,r'OpExtInst %half %\w+ Pow')
            for chain in ['false','true']:
                frozen=Path(temp)/('chain-'+chain+'.spv')
                subprocess.run(['spirv-opt','--set-spec-const-default-value',f'400:true 401:{chain} 0:false',
                                '--freeze-spec-const','--fold-spec-const-op-composite','-O',
                                result['spirv'],'-o',str(frozen)],check=True,capture_output=True)
                optimized=subprocess.check_output(['spirv-dis',str(frozen)],text=True)
                self.assertEqual(bool(re.search(r'OpExtInst %half %\w+ Pow',optimized)),chain=='true')

    def test_texture_half_outputs_keep_uv_depth_and_kill_dependencies_highp(self):
        from sm3_to_spirv import color_half_masks
        data=blob('frag',sampler(),ins(2,reg(0,0,True),reg(2),reg(2,1)),
                  ins(66,reg(0,1,True),reg(0),reg(10)),ins(1,reg(8,0,True),reg(0,1)))
        masks=color_half_masks(parse_shader(data),texture_outputs=True)
        self.assertNotIn(1,masks)
        self.assertEqual(masks[2],'xyz')
        source=Emitter(parse_shader(data),color_fp16=True,color_fp16_texture=True).emit()
        self.assertIn('f16vec4(texture(s0,((r0).xyzw).xy))',source)
        self.assertNotIn('texture(s0,(f16vec4',source)
        protected=blob('frag',sampler(),ins(66,reg(0,0,True),reg(2),reg(10)),
                       ins(65,reg(0,0,True)),ins(1,reg(9,0,True),reg(0)),
                       ins(1,reg(8,0,True),reg(0)))
        self.assertNotIn(1,color_half_masks(parse_shader(protected),texture_outputs=True))
        with tempfile.TemporaryDirectory() as temp:
            result=compile_shader(data,Path(temp),alpha_test=True,color_fp16=True,color_fp16_texture=True)
            self.assertEqual(result['color_fp16_abi'],5)
            self.assertTrue(result['color_fp16_texture'])
            dis=subprocess.check_output(['spirv-dis',result['spirv']],text=True)
            self.assertIn('OpImageSampleImplicitLod %v4float',dis)
            self.assertNotIn('EarlyFragmentTests',dis)

    def test_packed_color_prototype_rejects_reserved_reads_and_relative_indices(self):
        from sm3_to_spirv import packed_color_sources,color_half_masks
        for payload in [blob('frag',ins(5,reg(8,0,True),reg(2,208),reg(2))),
                        blob('frag',ins(5,reg(8,0,True),reg(2,40,relative=True),reg(3),reg(2)))]:
            ir=parse_shader(payload)
            with self.assertRaises(Unsupported):packed_color_sources(ir,color_half_masks(ir))
        payload=blob('frag',ins(5,reg(8,0,True),reg(2,5),reg(2,8)))
        ir=parse_shader(payload)
        self.assertEqual(packed_color_sources(ir,color_half_masks(ir)),[5,8])

    def test_rgba_half_keeps_coordinates_and_alpha_test_on_fp32_path(self):
        from sm3_to_spirv import color_half_masks
        data=blob('frag',sampler(),ins(2,reg(0,0,True),reg(2),reg(2,1)),
                  ins(66,reg(0,1,True),reg(0),reg(10)),
                  ins(5,reg(0,1,True),reg(0,1),reg(2,2)),
                  ins(1,reg(8,0,True),reg(0,1)))
        masks=color_half_masks(parse_shader(data),protect_alpha=False)
        self.assertNotIn(1,masks) # Every producer of sampled UV remains FP32.
        self.assertEqual(masks[3],'xyzw')
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp)
            result=compile_shader(data,root,color_fp16=True,color_fp16_alpha=True,alpha_test=True)
            self.assertEqual(result['color_fp16_abi'],3)
            self.assertTrue(result['color_fp16_alpha_test_guard'])
            self.assertIn('mgr_rgb_half_enable && !mgr_alpha_test_enable',
                          Path(result['spirv']).with_suffix('.frag').read_text())
            for alpha,half_expected in [('false',True),('true',False)]:
                output=root/('frozen-'+alpha+'.spv')
                subprocess.run(['spirv-opt','--set-spec-const-default-value',f'0:{alpha} 400:true',
                                '--freeze-spec-const','--fold-spec-const-op-composite','-O',
                                result['spirv'],'-o',str(output)],check=True,capture_output=True)
                dis=subprocess.check_output(['spirv-dis',str(output)],text=True)
                self.assertEqual('OpTypeFloat 16' in dis,half_expected)
                self.assertIn('OpImageSampleImplicitLod',dis)
                self.assertNotIn('EarlyFragmentTests',dis)
        with self.assertRaises(Unsupported):Emitter(parse_shader(data),color_fp16_alpha=True)

    def test_query_counter_keeps_original_fp32_code_and_counts_real_lanes(self):
        data=blob('frag',declaration(1),sampler(),
                  ins(66,reg(0,0,True),reg(1),reg(10)),
                  ins(5,reg(8,0,True),reg(0),reg(2)))
        emitter=Emitter(parse_shader(data),query_counter=True)
        source=emitter.emit()
        self.assertIn('layout(early_fragment_tests)',source)
        self.assertIn('layout(offset=32) uint counter_slot',source)
        self.assertIn('!gl_HelperInvocation',source)
        self.assertIn('fix.counter_slot+mgr_bank',source)
        self.assertNotIn('subgroup',source)
        self.assertNotIn('f16vec4',source)
        with tempfile.TemporaryDirectory() as temp:
            result=compile_shader(data,Path(temp),query_counter=True)
            dis=subprocess.check_output(['spirv-dis',result['spirv']],text=True)
            for opcode in ['EarlyFragmentTests','OpAtomicIAdd','OpBitwiseAnd']:
                self.assertIn(opcode,dis)
            self.assertNotIn('OpGroupNonUniform',dis)
            self.assertEqual(result['query_counter_abi'],2)
            self.assertEqual(result['query_counter_banks'],32)
            self.assertFalse(result['has_discard'])
            self.assertFalse(result['writes_depth'])

    def test_query_counter_rejects_coverage_or_depth_changing_variants(self):
        for data in [blob('frag',ins(65,reg(0,0,True))),
                     blob('frag',ins(1,reg(9,0,True),reg(2))),
                     blob('vert',declaration(6,0,0),ins(1,reg(6,0,True),reg(2)))]:
            with self.assertRaises(Unsupported):Emitter(parse_shader(data),query_counter=True)
        plain=blob('frag',ins(1,reg(8,0,True),reg(2)))
        for options in [dict(alpha_test=True),dict(fp16=True),dict(color_fp16=True),dict(point_sprite=True)]:
            with self.assertRaises(Unsupported):Emitter(parse_shader(plain),query_counter=True,**options)

    def test_color16_component_roots_keep_coordinates_and_output_alpha(self):
        from sm3_to_spirv import color_half_masks
        data=blob('frag',sampler(),
                  ins(2,reg(0,0,True),reg(2),reg(2,1)),
                  ins(66,reg(0,1,True),reg(0),reg(10)),
                  ins(5,reg(0,2,True,mask=7),reg(0),reg(0,1)),
                  ins(1,reg(8,0,True,mask=7),reg(0,2)),
                  ins(1,reg(8,0,True,mask=8),reg(2,3)))
        masks=color_half_masks(parse_shader(data))
        self.assertEqual(masks[1],'z')
        self.assertEqual(masks[3],'xyz')
        with tempfile.TemporaryDirectory() as temp:
            report=compile_shader(data,Path(temp),alpha_test=True,color_fp16=True)
            dis=subprocess.check_output(['spirv-dis',report['spirv']],text=True)
            self.assertIn('OpCapability Float16',dis)
            self.assertIn('OpImageSampleImplicitLod',dis)
            self.assertEqual(report['color_fp16_abi'],2)
            self.assertIn('SpecId 400',dis)
            self.assertEqual(report['fp16_arithmetic_instructions'],3)

    def test_color16_read_modify_write_siblings_use_original_rhs(self):
        data=blob('frag',ins(2,reg(0,0,True),reg(2),reg(2,1)),
                  ins(4,reg(0,0,True),reg(0),reg(2,2),reg(0)),
                  ins(1,reg(8,0,True),reg(0)))
        emitter=Emitter(parse_shader(data),alpha_test=True,color_fp16=True)
        source=emitter.emit()
        self.assertEqual(emitter.color_half_masks,{2:'xyz',1:'xyz',0:'xyz'})
        hi=source.index('mgr_rgb1_0.w =')
        lo=source.index('mgr_rgb1_1.xyz =')
        store=source.index('r0.w = mgr_rgb1_0.w;')
        self.assertLess(hi,store);self.assertLess(lo,store)
        half_line=next(s for s in source.splitlines() if 'mgr_rgb1_1.xyz =' in s)
        self.assertIn('mgr_half_r0',half_line)
        self.assertNotIn('vec4((mgr_half_r0)',half_line)
        with tempfile.TemporaryDirectory() as temp:
            compile_shader(data,Path(temp),alpha_test=True,color_fp16=True)

    def test_color16_depth_derivative_kill_and_flow_are_protected(self):
        from sm3_to_spirv import color_half_masks
        for tail in [ins(91,reg(0,1,True),reg(0)),
                     ins(1,reg(9,0,True),reg(0)),
                     ins(65,reg(0,0,True))]:
            data=blob('frag',ins(2,reg(0,0,True),reg(2),reg(2,1)),tail,
                      ins(1,reg(8,0,True),reg(0)))
            masks=color_half_masks(parse_shader(data))
            self.assertNotIn('x',masks.get(0,''))
        branch=blob('frag',ins(40,reg(2)),ins(2,reg(0,0,True),reg(2),reg(2,1)),
                    ins(43),ins(1,reg(8,0,True),reg(0)))
        self.assertEqual(color_half_masks(parse_shader(branch)),{})

    def emit(self,data,fp16=False,alpha_test=False):
        compiler=Emitter(parse_shader(data),fp16,alpha_test)
        return compiler,compiler.emit()

    def test_stage_semantic_and_explicit_coordinate_contract(self):
        data=blob('vert',declaration(1,0,0),declaration(6,0,0),
                  declaration(6,1,5,8),ins(1,reg(6,0,True),reg(1)),
                  ins(1,reg(6,1,True),reg(1)))
        _,source=self.emit(data)
        self.assertIn('layout(location=8) out vec4 link8',source)
        self.assertIn('fix.position_fix.xy*o0.w',source)
        self.assertIn('o0.z*fix.position_fix.z+o0.w*fix.position_fix.w',source)

    def test_point_sprite_coordinates_replace_only_texcoord_inputs(self):
        data=blob('frag',declaration(1,0,5,0),declaration(1,1,5,3),
                  declaration(1,2,10,0),
                  ins(2,reg(0,0,True),reg(1,0),reg(1,1)),
                  ins(5,reg(8,0,True),reg(0,0),reg(1,2)))
        ordinary=Emitter(parse_shader(data)).emit()
        sprite=Emitter(parse_shader(data),point_sprite=True).emit()
        self.assertIn('in vec4 link0',ordinary)
        self.assertIn('in vec4 link3',ordinary)
        self.assertNotIn('link0',sprite)
        self.assertNotIn('link3',sprite)
        self.assertIn('in vec4 link10',sprite)
        self.assertIn('v0=vec4(gl_PointCoord.xy,0.0,1.0)',sprite)
        self.assertIn('v1=vec4(gl_PointCoord.xy,0.0,1.0)',sprite)
        self.assertIn('v2=link10',sprite)
        self.assertNotIn('1.0-gl_PointCoord',sprite)
        with tempfile.TemporaryDirectory() as temp:
            result=compile_shader(data,Path(temp),alpha_test=True,point_sprite=True)
            self.assertTrue(result['spirv'].endswith('-alpha-point-sprite.spv'))
            self.assertEqual(result['point_sprite_abi'],1)
            self.assertEqual(result['point_sprite_texcoord_mask'],9)
            self.assertEqual(result['point_coord_origin'],'upper-left')
            self.assertEqual(result['alpha_test_specialization'],ALPHA_TEST_SPECIALIZATION)
            dis=subprocess.check_output(['spirv-dis',result['spirv']],text=True)
            self.assertIn('BuiltIn PointCoord',dis)
            self.assertIn('OpDecorate %link10 Location 10',dis)
            self.assertNotIn('OpDecorate %link0 ',dis)
            self.assertNotIn('OpDecorate %link3 ',dis)
            for ident in range(3):self.assertIn('SpecId '+str(ident),dis)

    def test_point_sprite_rejects_vertex_stage(self):
        data=blob('vert',declaration(1,0,0),declaration(6,0,0),
                  ins(1,reg(6,0,True),reg(1)))
        with self.assertRaises(Unsupported):Emitter(parse_shader(data),point_sprite=True)
        with tempfile.TemporaryDirectory() as temp:
            with self.assertRaises(Unsupported):compile_shader(data,Path(temp),point_sprite=True)

    def test_literal_bits_never_become_registers(self):
        data=blob('frag',ins(81,reg(2,0,True),0xbf800000,0,0x3f800000,0x7f800000),
                  ins(1,reg(8,0,True),reg(2)))
        _,source=self.emit(data)
        self.assertIn('uintBitsToFloat(uvec4(0xbf800000u',source)

    def test_relative_index_remains_fp32(self):
        data=blob('vert',declaration(1,0,0),declaration(6,0,0),
                  ins(46,reg(3,0,True,mask=1),reg(1)),
                  ins(1,reg(6,0,True),reg(2,2,relative=True),reg(3)))
        _,source=self.emit(data,True)
        self.assertIn('get_c(2 + int(',source)
        self.assertIn('vec4 a0=vec4(0.0);',source)
        self.assertIn('vec4 c[256]',source)
        self.assertNotIn('f16vec4(',source)
        with tempfile.TemporaryDirectory() as temp:
            result=compile_shader(data,Path(temp),True)
            dis=subprocess.check_output(['spirv-dis',result['spirv']],text=True)
            self.assertIn('OpAccessChain',dis)
            self.assertNotIn('OpCapability Float16',dis)
            self.assertNotRegex(dis,r'OpTypePointer Function %_arr_')

    def test_fp16_eligible_explicit_pp_only(self):
        data=blob('frag',ins(2,reg(0,0,True,modifier=2),reg(2,0),reg(2,1)),
                  ins(1,reg(8,0,True),reg(0)))
        compiler,source=self.emit(data,True)
        self.assertEqual(compiler.fp16_count,1)
        self.assertIn('f16vec4(',source)
        compiler,source=self.emit(data)
        self.assertEqual(compiler.fp16_count,0)
        self.assertNotIn('f16vec4(',source)

    def test_fp16_texture_coordinate_producer_protected(self):
        data=blob('frag',sampler(),ins(2,reg(0,0,True,modifier=2),reg(2),reg(2,1)),
                  ins(66,reg(0,1,True),reg(0),reg(10)),ins(1,reg(8,0,True),reg(0,1)))
        compiler,_=self.emit(data,True)
        self.assertEqual(compiler.fp16_count,0)

    def test_fp16_derivative_depth_and_discard_protected(self):
        for end in [ins(91,reg(0,1,True),reg(0)),ins(1,reg(9,0,True),reg(0)),ins(65,reg(0,0,True))]:
            data=blob('frag',ins(2,reg(0,0,True,modifier=2),reg(2),reg(2,1)),end,
                      ins(1,reg(8,0,True),reg(0)))
            compiler,_=self.emit(data,True)
            self.assertEqual(compiler.fp16_count,0)

    def test_later_redefinition_is_separate_from_protected_coordinate(self):
        data=blob('frag',sampler(),ins(2,reg(0,0,True,modifier=2),reg(2),reg(2,1)),
                  ins(1,reg(0,1,True),reg(0)),ins(66,reg(0,2,True),reg(0,1),reg(10)),
                  ins(2,reg(0,0,True,modifier=2),reg(2,2),reg(2,3)),
                  ins(1,reg(8,0,True),reg(0)))
        compiler,_=self.emit(data,True)
        self.assertEqual(compiler.fp16_count,1)

    def test_texkill_read_does_not_kill_later_sensitive_liveness(self):
        data=blob('frag',sampler(),ins(2,reg(0,0,True,mask=8,modifier=2),reg(2),reg(2,1)),
                  ins(65,reg(0,0,True)),
                  ins(66,reg(0,1,True),reg(0),reg(10)),ins(1,reg(8,0,True),reg(0,1)))
        compiler,_=self.emit(data,True)
        self.assertEqual(compiler.fp16_count,0)

    def test_projected_sampling_and_no_early_fragment_tests(self):
        data=blob('frag',declaration(1),sampler(),
                  ins(66,reg(0,0,True),reg(1),reg(10),control=1),
                  ins(65,reg(0,0,True)),ins(1,reg(9,0,True),reg(0)),
                  ins(1,reg(8,0,True),reg(0)))
        _,source=self.emit(data)
        self.assertIn('texture(s0,',source)
        self.assertIn('/(',source)
        self.assertIn('gl_FragDepth=od.x',source)
        self.assertIn('discard;',source)
        self.assertNotIn('early_fragment_tests',source)

    def test_control_flow_lowering(self):
        data=blob('frag',ins(48,reg(7,0,True),2,0,0,0),ins(38,reg(7)),
                  ins(41,reg(2),reg(2,1),control=4),
                  ins(1,reg(0,0,True),reg(2)),ins(42),ins(1,reg(0,0,True),reg(2,1)),
                  ins(43),ins(45,reg(0),reg(2,2),control=5),ins(39),
                  ins(1,reg(8,0,True),reg(0)))
        _,source=self.emit(data)
        self.assertIn('for (int rep',source)
        self.assertIn('} else {',source)
        self.assertIn('break;',source)

    def test_static_registers_keep_partial_write_zero_defaults(self):
        data=blob('frag',ins(81,reg(2,0,True),0x3f800000,0,0,0),
                  ins(1,reg(0,7,True,mask=1),reg(2)),
                  ins(1,reg(8,0,True),reg(0,7)))
        _,source=self.emit(data)
        self.assertIn('vec4 r7=vec4(0.0);',source)
        self.assertNotIn('vec4 r0=',source)
        self.assertNotIn('r[',source)
        self.assertNotIn('for (int k',source)
        with tempfile.TemporaryDirectory() as temp:
            result=compile_shader(data,Path(temp))
            self.assertEqual(result['register_lowering'],'static-scalars-v1')
            dis=subprocess.check_output(['spirv-dis',result['spirv']],text=True)
            self.assertNotIn('OpLoopMerge',dis)
            self.assertNotIn('OpTypeArray',dis)
            self.assertRegex(dis,r'OpConstantComposite %v4float %float_1 %float_0 %float_0 %float_0')

    def test_real_runtime_rep_loop_is_preserved(self):
        data=blob('frag',ins(38,reg(7)),
                  ins(2,reg(0,0,True),reg(0),reg(2)),ins(39),
                  ins(1,reg(8,0,True),reg(0)))
        with tempfile.TemporaryDirectory() as temp:
            result=compile_shader(data,Path(temp))
            dis=subprocess.check_output(['spirv-dis',result['spirv']],text=True)
            self.assertEqual(dis.count('OpLoopMerge'),1)
            self.assertNotRegex(dis,r'OpTypePointer Function %_arr_')

    def test_uniform_texture_only_plain_fragment_2d_tex(self):
        data=blob('frag',sampler(),ins(66,reg(0,0,True),reg(2),reg(10)),
                  ins(66,reg(0,1,True),reg(2),reg(10),control=1),
                  ins(66,reg(0,2,True),reg(2),reg(10),control=2),
                  ins(95,reg(0,3,True),reg(2),reg(10)),
                  ins(2,reg(0,0,True),reg(0),reg(0,1)),
                  ins(2,reg(0,0,True),reg(0),reg(0,2)),
                  ins(2,reg(8,0,True),reg(0),reg(0,3)))
        emitter=Emitter(parse_shader(data),uniform_textures=True)
        source=emitter.emit()
        self.assertEqual(emitter.uniform_slots,{0})
        self.assertEqual(source.count('mgr_ut0_sample('),2) # declaration plus plain TEX
        self.assertIn('textureLod(s0,',source)
        cube=blob('frag',sampler(cube=True),ins(66,reg(8,0,True),reg(2),reg(10)))
        self.assertFalse(Emitter(parse_shader(cube),uniform_textures=True).uniform_slots)
        with tempfile.TemporaryDirectory() as temp:
            result=compile_shader(data,Path(temp),uniform_textures=True)
            self.assertTrue(result['spirv'].endswith('-uniform-tex.spv'))
            self.assertEqual(result['uniform_texture_spec']['0']['border_axes']['id'],69)
            dis=subprocess.check_output(['spirv-dis',result['spirv']],text=True)
            for ident in range(64,74):self.assertIn('SpecId '+str(ident),dis)
            # Disabling the optimization must retain all four real samples.
            frozen=Path(temp)/'disabled.spv'
            subprocess.run(['spirv-opt','--set-spec-const-default-value','64:false',
                            '--freeze-spec-const','-O',result['spirv'],'-o',str(frozen)],check=True,capture_output=True)
            disabled=subprocess.check_output(['spirv-dis',str(frozen)],text=True)
            self.assertEqual(disabled.count('OpImageSample'),4)

    def test_ubo_def_variant_preserves_bits_static_defs_and_signed_relative_index(self):
        bits=[0x80000000,0x00000001,0x7fc12345,0x7f800000]
        data=blob('vert',declaration(1,0,0),declaration(1,1),
                  declaration(6,0,0),declaration(6,1),
                  ins(81,reg(2,8,True),*bits),
                  ins(46,reg(3,0,True),reg(1,1)),
                  ins(1,reg(6,0,True),reg(1,0)),
                  ins(2,reg(6,1,True),reg(2,40,relative=True),reg(3),reg(2,8)))
        ir=parse_shader(data)
        self.assertEqual(float_defs(ir),[{'register':8,'bits':bits}])
        ordinary=Emitter(ir).emit();variant=Emitter(ir,ubo_def_overlay=True).emit()
        self.assertIn('constants.c[40 + int(',variant)
        self.assertIn('get_c(8)',variant) # static literal path remains
        for raw in bits:self.assertIn(f'0x{raw:08x}u',variant)
        with self.assertRaises(Unsupported):Emitter(ir,fp16=True,ubo_def_overlay=True)
        with tempfile.TemporaryDirectory() as temp:
            directory=Path(temp);disassemblies=[]
            for name,source in [('ordinary',ordinary),('variant',variant)]:
                glsl=directory/(name+'.vert');spv=directory/(name+'.spv');glsl.write_text(source)
                subprocess.run(['glslangValidator','-V','--target-env','vulkan1.1','-Od',str(glsl),'-o',str(spv)],check=True,capture_output=True)
                subprocess.run(['spirv-opt','-O',str(spv),'-o',str(spv)],check=True,capture_output=True)
                subprocess.run(['spirv-val','--target-env','vulkan1.1',str(spv)],check=True,capture_output=True)
                disassemblies.append(subprocess.check_output(['spirv-dis',str(spv)],text=True))
            self.assertGreater(disassemblies[0].count('OpSelectionMerge'),0)
            self.assertEqual(disassemblies[1].count('OpSelectionMerge'),0)
            self.assertIn('OpConvertFToS',disassemblies[1]) # negative offset remains signed
            self.assertIn('OpAccessChain',disassemblies[1])
            # Production compilation uses the same semantic eligibility rule
            # as staging, with no asset-name/hash allowlist.
            compiled=compile_shader(data,directory,ubo_def_overlay=True)
            self.assertEqual(compiled['ubo_override_abi'],1)
            self.assertEqual(compiled['float_defs'],float_defs(ir))
            self.assertEqual(compiled['fp16_arithmetic_instructions'],0)

    def test_ubo_def_eligibility_requires_vertex_def_and_dynamic_read(self):
        position=[declaration(1,0,0),declaration(6,0,0),
                  ins(1,reg(6,0,True),reg(1))]
        definition=ins(81,reg(2,8,True),0,0,0,0x3f800000)
        relative=[ins(46,reg(3,0,True),reg(1)),
                  ins(1,reg(6,0,True),reg(2,40,relative=True),reg(3))]
        accepted=blob('vert',*position,definition,*relative)
        self.assertTrue(ubo_def_eligible(parse_shader(accepted)))
        for rejected in [blob('frag',definition,*relative),
                         blob('vert',*position,definition),
                         blob('vert',*position,*relative),
                         blob('vert',*position,ins(81,reg(2,256,True),0,0,0,0),*relative)]:
            self.assertFalse(ubo_def_eligible(parse_shader(rejected)))
            with tempfile.TemporaryDirectory() as temp:
                with self.assertRaises(Unsupported):
                    compile_shader(rejected,Path(temp),ubo_def_overlay=True)

    def test_ubo_def_signed_bounds_preserve_unchecked_index_expression(self):
        data=blob('vert',declaration(1,0,0),declaration(6,0,0),
                  ins(81,reg(2,0,True),0,0,0,0),
                  ins(81,reg(2,255,True),1,2,3,4),
                  ins(46,reg(3,0,True),reg(1)),
                  ins(1,reg(6,0,True),reg(2,40,relative=True),reg(3)))
        ir=parse_shader(data)
        ordinary=Emitter(ir).emit();overlay=Emitter(ir,ubo_def_overlay=True).emit()
        self.assertIn('get_c(40 + int(((a0).xyzw).x))',ordinary)
        self.assertIn('constants.c[40 + int(((a0).xyzw).x)]',overlay)
        # Signed offsets -41/-40/215/216 lead to -1/0/255/256 in both
        # expressions. Out-of-range array access stays undefined; the variant
        # must not clamp/wrap or substitute a DEF for that invalid access.
        self.assertNotIn('clamp(',overlay)
        with tempfile.TemporaryDirectory() as temp:
            result=compile_shader(data,Path(temp),ubo_def_overlay=True)
            dis=subprocess.check_output(['spirv-dis',result['spirv']],text=True)
            self.assertIn('OpConvertFToS',dis)
            self.assertIn('OpIAdd',dis)
            self.assertNotIn('OpSelectionMerge',dis)
            self.assertNotIn('SClamp',dis)
            self.assertNotIn('UClamp',dis)

    def test_ubo_defs_last_definition_and_integer_boolean_banks_are_independent(self):
        data=blob('vert',ins(81,reg(2,8,True),1,2,3,4),
                  ins(48,reg(7,8,True),5,6,7,8),ins(47,reg(14,8,True),1),
                  ins(81,reg(2,8,True),9,10,11,12))
        self.assertEqual(float_defs(parse_shader(data)),[{'register':8,'bits':[9,10,11,12]}])

    def test_uniform_texture_compiled_border_axes_and_boundaries(self):
        # Fold the actual generated helper, not a Python copy of its logic.
        cases=[((0.25,0.75),3,False),((-0.001,0.5),1,True),
               ((0.0,0.0),3,False),((1.0,0.5),1,True),
               ((0.5,1.0),2,True),((-2.0,3.0),0,False),
               ((-2.0,0.5),2,False),((0.5,-0.001),2,True),
               ((0.99999994,0.5),1,False)]
        with tempfile.TemporaryDirectory() as temp:
            directory=Path(temp)
            for uv,axes,border in cases:
                expected='vec4(0.125,0.25,0.5,1.0)' if border else 'vec4(1.0,0.5,0.25,0.0)'
                source='\n'.join(['#version 450','layout(set=2,binding=0) uniform sampler2D s0;',
                    *uniform_texture_source(0),'layout(location=0) out vec4 color;',
                    f'void main() {{ vec4 value=mgr_ut0_sample(vec2({uv[0]},{uv[1]}));',
                    f'vec4 expected={expected}; if(value.x!=expected.x || value.y!=expected.y || value.z!=expected.z || value.w!=expected.w) discard; color=value; }}'])
                glsl=directory/'probe.frag';spv=directory/'probe.spv';frozen=directory/'folded.spv'
                glsl.write_text(source)
                subprocess.run(['glslangValidator','-V','--target-env','vulkan1.1',str(glsl),'-o',str(spv)],check=True,capture_output=True)
                spec=f'64:true 65:1 66:0.5 67:0.25 68:0 69:{axes} 70:0.125 71:0.25 72:0.5 73:1'
                subprocess.run(['spirv-opt','--set-spec-const-default-value',spec,
                                '--freeze-spec-const','--fold-spec-const-op-composite','-O',str(spv),'-o',str(frozen)],check=True,capture_output=True)
                subprocess.run(['spirv-val','--target-env','vulkan1.1',str(frozen)],check=True,capture_output=True)
                dis=subprocess.check_output(['spirv-dis',str(frozen)],text=True)
                self.assertNotIn('OpImageSample',dis,(uv,axes))
                self.assertNotIn('OpKill',dis,(uv,axes))

    def test_shadow_zero_specialization_is_pinned_and_keeps_arithmetic(self):
        from sm3_to_spirv import SHADOW_RECEIVER_INPUT, SHADOW_ZERO_REGISTERS
        data=blob('frag',sampler(),ins(66,reg(0,0,True),reg(2),reg(10)),
                  ins(9,reg(0,1,True),reg(0),reg(2,10)),
                  ins(6,reg(0,1,True),reg(0,1)),
                  ins(65,reg(0,1)),ins(1,reg(8,0,True),reg(0)))
        ir=parse_shader(data)
        self.assertNotIn('constant_id=300',Emitter(ir,uniform_textures=True).emit())
        # Emitter-only invented fixture exercises the pinned source branch;
        # compile_shader still obtains its identity from the supplied bytes.
        ir['sha256']=SHADOW_RECEIVER_INPUT
        self.assertNotIn('constant_id=300',Emitter(ir).emit())
        source=Emitter(ir,uniform_textures=True).emit()
        self.assertIn('constant_id=300',source)
        self.assertIn('constant_id=301',source)
        self.assertIn('mgr_shadow_unit_bounds && n==184',source)
        self.assertIn('constants.c[184].x',source)
        self.assertIn('constants.c[184].w',source)
        predicate=' || '.join(f'n=={n}' for n in SHADOW_ZERO_REGISTERS)
        self.assertIn('mgr_shadow_zero_cascade && ('+predicate+')',source)
        self.assertIn('dot(',source)
        self.assertIn('1.0/',source)
        self.assertIn('discard;',source)
        self.assertIn('return constants.c[n]',source)

    def test_shadow_float32_controls_are_declared_and_cache_stable(self):
        from unittest.mock import patch
        data=blob('frag',sampler(),ins(66,reg(0,0,True),reg(2),reg(10)),
                  ins(2,reg(8,0,True),reg(0),reg(2,184)))
        with tempfile.TemporaryDirectory() as temp:
            with patch('sm3_to_spirv.SHADOW_RECEIVER_INPUT',parse_shader(data)['sha256']):
                candidate=compile_shader(data,Path(temp),uniform_textures=True)
                repeated=compile_shader(data,Path(temp),prior=candidate,uniform_textures=True)
            self.assertTrue(candidate['float32_signed_zero_inf_nan_preserve'])
            self.assertEqual(candidate['spirv_sha256'],repeated['spirv_sha256'])
            dis=subprocess.check_output(['spirv-dis',candidate['spirv']],text=True)
            self.assertIn('OpCapability SignedZeroInfNanPreserve',dis)
            self.assertIn('SignedZeroInfNanPreserve 32',dis)
            self.assertNotIn('DenormPreserve',dis)
            ordinary=compile_shader(data,Path(temp))
            self.assertFalse(ordinary['float32_signed_zero_inf_nan_preserve'])
            plain=subprocess.check_output(['spirv-dis',ordinary['spirv']],text=True)
            self.assertNotIn('SignedZeroInfNanPreserve',plain)

    def test_bad_stream_and_unknown_semantic_are_rejected(self):
        with self.assertRaises(ValueError):parse_shader(b'\0'*8)
        with self.assertRaises(ValueError):parse_shader(struct.pack('<2I',0xffff0300,0))
        with self.assertRaises(Unsupported):self.emit(blob('frag',declaration(1,semantic=5,index=15)))

    def test_alpha_variant_cache_metadata_and_coverage_precision(self):
        data=blob('frag',ins(2,reg(0,0,True,modifier=2),reg(2),reg(2,1)),
                  ins(1,reg(8,0,True),reg(0)))
        compiler,source=self.emit(data,True,True)
        self.assertEqual(compiler.fp16_count,0)
        self.assertNotIn('f16vec4(',source)
        self.assertNotIn('early_fragment_tests',source)
        self.assertIn('mgr_alpha_pass(oc0.a)',source)
        with tempfile.TemporaryDirectory() as temp:
            directory=Path(temp)
            ordinary=compile_shader(data,directory)
            alpha=compile_shader(data,directory,True,alpha_test=True)
            self.assertNotEqual(ordinary['spirv'],alpha['spirv'])
            self.assertTrue(Path(ordinary['spirv']).exists())
            self.assertTrue(alpha['has_discard'])
            self.assertFalse(alpha['original_discard'])
            self.assertFalse(alpha['alpha_test_missing_color0'])
            self.assertEqual(alpha['alpha_test_specialization'],ALPHA_TEST_SPECIALIZATION)
            dis=subprocess.check_output(['spirv-dis',alpha['spirv']],text=True)
            for ident in range(3):self.assertIn('SpecId '+str(ident),dis)
            self.assertNotIn('OpCapability Float16',dis)

    def test_alpha_mrt_source_is_color_zero_and_vertex_unchanged(self):
        data=blob('frag',ins(1,reg(8,1,True),reg(2)))
        _,source=self.emit(data,alpha_test=True)
        self.assertIn('mgr_alpha_pass(oc0.a)',source)
        self.assertNotIn('mgr_alpha_pass(oc1.a)',source)
        vertex=blob('vert',declaration(1,0,0),declaration(6,0,0),
                    ins(1,reg(6,0,True),reg(1)))
        _,ordinary=self.emit(vertex)
        _,alpha=self.emit(vertex,alpha_test=True)
        self.assertEqual(ordinary,alpha)

    def test_alpha_all_compare_functions_and_nan_specialization(self):
        # Compile the exact emitted helper, specialize all eight D3DCMPFUNCs,
        # and fold a constant-alpha fragment. This checks compiled comparisons,
        # including unordered !=, rather than comparing a Python clone.
        cases=[(0.5,127,[False,False,False,False,True,True,True,True]),
               (0.0,0,[False,False,True,True,False,False,True,True]),
               (1.0,255,[False,False,True,True,False,False,True,True]),
               (float('nan'),127,[False,False,False,False,False,True,False,True]),
               (float('inf'),127,[False,False,False,False,True,True,True,True]),
               (-float('inf'),127,[False,True,False,True,False,True,False,True])]
        with tempfile.TemporaryDirectory() as temp:
            directory=Path(temp)
            for alpha,reference,expected in cases:
                bits=struct.unpack('<I',struct.pack('<f',alpha))[0]
                source='\n'.join(['#version 450',*alpha_test_source(),
                    'layout(location=0) out vec4 color;',
                    'void main() {',
                    f'if(mgr_alpha_test_enable && !mgr_alpha_pass(uintBitsToFloat(0x{bits:08x}u))) discard;',
                    'color=vec4(1.0);','}'])
                glsl=directory/'constant.frag';spv=directory/'constant.spv';frozen=directory/'frozen.spv'
                glsl.write_text(source)
                subprocess.run(['glslangValidator','-V','--target-env','vulkan1.1',str(glsl),'-o',str(spv)],
                               check=True,capture_output=True)
                for func,passes in enumerate(expected,1):
                    spec=f'0:true 1:{func} 2:{reference}'
                    subprocess.run(['spirv-opt','--set-spec-const-default-value',spec,
                                    '--freeze-spec-const','--fold-spec-const-op-composite','-O',
                                    str(spv),'-o',str(frozen)],check=True,capture_output=True)
                    subprocess.run(['spirv-val','--target-env','vulkan1.1',str(frozen)],check=True,capture_output=True)
                    dis=subprocess.check_output(['spirv-dis',str(frozen)],text=True)
                    self.assertEqual('OpKill' not in dis,passes,(alpha,reference,func))
                # Disabled alpha testing must not discard even for NEVER.
                subprocess.run(['spirv-opt','--set-spec-const-default-value','0:false 1:1 2:127',
                                '--freeze-spec-const','-O',str(spv),'-o',str(frozen)],check=True,capture_output=True)
                self.assertNotIn('OpKill',subprocess.check_output(['spirv-dis',str(frozen)],text=True))

    def test_alpha_reference_all_256_values_have_exact_fp32_normalization(self):
        # The generated integer normalization must equal host-rounded r/255,
        # including values where reciprocal strength reduction double-rounds.
        with tempfile.TemporaryDirectory() as temp:
            directory=Path(temp);glsl=directory/'reference.frag';spv=directory/'reference.spv';frozen=directory/'frozen.spv'
            glsl.write_text('\n'.join(['#version 450',*alpha_test_source(),
                'layout(constant_id=3) const uint expected_bits=0u;',
                'layout(location=0) out vec4 color;',
                'void main(){ if(mgr_alpha_reference_bits()!=expected_bits) discard; color=vec4(1.0); }']))
            subprocess.run(['glslangValidator','-V','--target-env','vulkan1.1',str(glsl),'-o',str(spv)],
                           check=True,capture_output=True)
            for reference in range(256):
                expected=struct.unpack('<I',struct.pack('<f',reference/255))[0]
                subprocess.run(['spirv-opt','--set-spec-const-default-value',f'2:{reference} 3:{expected}',
                                '--freeze-spec-const','--fold-spec-const-op-composite','-O',str(spv),'-o',str(frozen)],
                               check=True,capture_output=True)
                dis=subprocess.check_output(['spirv-dis',str(frozen)],text=True)
                self.assertNotIn('OpKill',dis,reference)

    def test_compiler_and_validator_synthetic_stages(self):
        vertex=blob('vert',declaration(1,0,0),declaration(6,0,0),ins(1,reg(6,0,True),reg(1)))
        fragment=blob('frag',ins(2,reg(0,0,True,modifier=2),reg(2),reg(2,1)),ins(1,reg(8,0,True),reg(0)))
        with tempfile.TemporaryDirectory() as temp:
            for data,half in [(vertex,False),(fragment,False),(fragment,True)]:
                result=compile_shader(data,Path(temp),half)
                self.assertTrue(Path(result['spirv']).read_bytes().startswith(b'\x03\x02\x23\x07'))
                if half:
                    text=subprocess.check_output(['spirv-dis',result['spirv']],text=True)
                    self.assertIn('OpCapability Float16',text)
                    self.assertRegex(text,r'OpFAdd\s+%v4half')


if __name__=='__main__':unittest.main()
