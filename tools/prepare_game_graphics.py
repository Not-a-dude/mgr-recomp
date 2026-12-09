#!/usr/bin/env python3
"""Stage our native bridge + locally compiled user shaders, never modifies Steam."""
import argparse
import hashlib
import json
from pathlib import Path
from private_outputs import require_private_output
import shutil
import struct
import sys

from catalog_graphics_assets import dat_entries
from sm3_to_spirv import SHADOW_RECEIVER_INPUT, POINT_SPRITE_INPUTS, float_defs, parse_shader, ubo_def_eligible, color_half_masks

ROOT=Path(__file__).resolve().parents[1]
SEMANTICS={'position':0,'blend_weight':1,'blend_indices':2,'normal':3,'point_size':4,
           'texcoord':5,'tangent':6,'binormal':7,'tess_factor':8,'position_t':9,
           'color':10,'fog':11,'depth':12,'sample':13}
def bytecode_end(data):
    pos=4
    while pos+4<=len(data):
        token=struct.unpack_from('<I',data,pos)[0];op=token&65535
        if op==65535:return pos+4
        words=(token>>16&0x7fff) if op==65534 else (token>>24&15)
        pos+=4+words*4
    raise ValueError('Shader has no complete END token')

def validate_ubo_variant(compiled,variant,payload):
    digest=hashlib.sha256(payload).hexdigest()
    ir=parse_shader(payload)
    if (not ubo_def_eligible(ir) or digest!=compiled['sha256'] or
        digest!=variant.get('sha256') or compiled['stage']!='vert' or
        variant.get('stage')!='vert' or variant.get('ubo_override_abi')!=1 or
        variant.get('fp16_arithmetic_instructions',0)!=0 or
        variant.get('float_defs')!=float_defs(ir)):
        raise ValueError('DEF UBO variant identity/stage/ABI/literal mismatch')

def stage_ubo_variant(compiled,variant,payload,shader_dir,key):
    validate_ubo_variant(compiled,variant,payload)
    if key!=hashlib.sha256(payload[:bytecode_end(payload)]).hexdigest():
        raise ValueError('DEF UBO canonical shader identity mismatch')
    source=Path(variant['spirv']);destination=shader_dir/source.name
    if hashlib.sha256(source.read_bytes()).hexdigest()!=variant['spirv_sha256']:
        raise ValueError('DEF UBO SPIR-V identity changed')
    if not destination.exists() or hashlib.sha256(destination.read_bytes()).hexdigest()!=variant['spirv_sha256']:
        shutil.copyfile(source,destination)
    return {'ubo_override_file':destination.name,
            'ubo_override_spirv_sha256':variant['spirv_sha256'],
            'ubo_override_input_sha256':variant['sha256'],
            'ubo_override_canonical_sha256':key,
            'ubo_override_abi':1,'float_defs':variant['float_defs']}

def stage_point_sprite_variant(compiled,variant,payload,shader_dir,key):
    digest=hashlib.sha256(payload).hexdigest()
    if (digest not in POINT_SPRITE_INPUTS or digest!=compiled['sha256'] or
        digest!=variant.get('sha256') or compiled['stage']!='frag' or
        key!=hashlib.sha256(payload[:bytecode_end(payload)]).hexdigest() or
        variant.get('stage')!='frag' or variant.get('point_sprite_abi')!=1 or
        variant.get('point_coord_origin')!='upper-left' or
        variant.get('point_sprite_texcoord_mask',0)!=1 or
        variant.get('fp16_arithmetic_instructions',0)!=0 or
        variant.get('declarations')!=compiled['declarations'] or
        variant.get('samplers')!=compiled['samplers'] or
        variant.get('writes_depth')!=compiled['writes_depth'] or
        variant.get('alpha_test_specialization')!=compiled.get('alpha_test_specialization')):
        raise ValueError('Point-sprite variant identity/stage/coordinates/alpha ABI mismatch')
    source=Path(variant['spirv']);destination=shader_dir/source.name
    if hashlib.sha256(source.read_bytes()).hexdigest()!=variant['spirv_sha256']:
        raise ValueError('Point-sprite SPIR-V identity changed')
    if not destination.exists() or hashlib.sha256(destination.read_bytes()).hexdigest()!=variant['spirv_sha256']:
        shutil.copyfile(source,destination)
    return {'point_sprite_file':destination.name,
            'point_sprite_spirv_sha256':variant['spirv_sha256'],
            'point_sprite_input_sha256':digest,'point_sprite_canonical_sha256':key,
            'point_sprite_abi':1,'point_sprite_texcoord_mask':1,
            'point_sprite_coord_origin':'upper-left'}

def stage_query_counter_variant(compiled,variant,payload,shader_dir,key):
    digest=hashlib.sha256(payload).hexdigest()
    ir=parse_shader(payload)
    if (compiled['stage']!='frag' or variant.get('stage')!='frag' or
        digest!=compiled['sha256'] or digest!=variant.get('sha256') or
        key!=hashlib.sha256(payload[:bytecode_end(payload)]).hexdigest() or
        variant.get('query_counter_abi')!=2 or variant.get('query_counter_banks')!=32 or
        variant.get('fp16_arithmetic_instructions',0)!=0 or
        variant.get('alpha_test_specialization') or
        variant.get('uniform_texture_sampler_mask',0) or variant.get('point_sprite_abi',0) or
        compiled['writes_depth'] or variant.get('writes_depth') or
        compiled.get('original_discard',compiled['has_discard']) or variant.get('has_discard') or
        any(ins['op']==65 for ins in ir['instructions']) or
        variant.get('declarations')!=compiled['declarations'] or
        variant.get('samplers')!=compiled['samplers']):
        raise ValueError('Query counter identity/FP32/coverage/IO/ABI mismatch')
    source=Path(variant['spirv']);destination=shader_dir/source.name
    if hashlib.sha256(source.read_bytes()).hexdigest()!=variant['spirv_sha256']:
        raise ValueError('Query counter SPIR-V identity changed')
    shutil.copyfile(source,destination)
    return {'query_counter_file':destination.name,'query_counter_abi':2,'query_counter_banks':32,
            'query_counter_input_sha256':digest,'query_counter_canonical_sha256':key,
            'query_counter_spirv_sha256':variant['spirv_sha256']}

def stage_rgba_variant(compiled,variant,payload,shader_dir,key):
    digest=hashlib.sha256(payload).hexdigest()
    masks={str(i):m for i,m in color_half_masks(parse_shader(payload),protect_alpha=False).items()}
    if (compiled['stage']!='frag' or variant.get('stage')!='frag' or
        digest!=compiled['sha256'] or digest!=variant.get('sha256') or
        key!=hashlib.sha256(payload[:bytecode_end(payload)]).hexdigest() or
        compiled['writes_depth'] or variant.get('writes_depth') or
        variant.get('color_fp16_abi')!=3 or variant.get('color_fp16_spec_id')!=400 or
        not variant.get('color_fp16_alpha') or not variant.get('color_fp16_alpha_test_guard') or
        not masks or variant.get('color_fp16_masks')!=masks or
        variant.get('declarations')!=compiled['declarations'] or
        variant.get('samplers')!=compiled['samplers'] or
        variant.get('original_discard')!=compiled.get('original_discard',compiled['has_discard']) or
        variant.get('alpha_test_specialization')!=compiled.get('alpha_test_specialization')):
        raise ValueError('RGBA half identity/coordinates/coverage guard/IO/ABI mismatch')
    source=Path(variant['spirv']);destination=shader_dir/source.name
    if hashlib.sha256(source.read_bytes()).hexdigest()!=variant['spirv_sha256']:
        raise ValueError('RGBA half SPIR-V identity changed')
    shutil.copyfile(source,destination)
    return {'rgba_half_file':destination.name,'rgba_half_abi':3,
            'rgba_half_canonical_sha256':key,'rgba_half_spirv_sha256':variant['spirv_sha256'],
            'rgba_half_instructions':variant['fp16_arithmetic_instructions']}

def stage_chain_variant(compiled,variant,payload,shader_dir,key):
    digest=hashlib.sha256(payload).hexdigest()
    masks={str(i):m for i,m in color_half_masks(parse_shader(payload),texture_outputs=True,sfu_outputs=True).items()}
    if (compiled['stage']!='frag' or variant.get('stage')!='frag' or
        digest!=compiled['sha256'] or digest!=variant.get('sha256') or
        key!=hashlib.sha256(payload[:bytecode_end(payload)]).hexdigest() or
        compiled['writes_depth'] or variant.get('writes_depth') or
        variant.get('color_fp16_abi')!=6 or variant.get('color_fp16_spec_id')!=400 or
        variant.get('color_fp16_chain_spec_id')!=401 or not variant.get('color_fp16_texture') or
        not variant.get('color_fp16_sfu') or variant.get('color_fp16_alpha') or
        variant.get('color_fp16_packed_sources') or not masks or variant.get('color_fp16_masks')!=masks or
        variant.get('declarations')!=compiled['declarations'] or variant.get('samplers')!=compiled['samplers'] or
        variant.get('original_discard')!=compiled.get('original_discard',compiled['has_discard']) or
        variant.get('alpha_test_specialization')!=compiled.get('alpha_test_specialization')):
        raise ValueError('Color chain identity/protected dataflow/coverage/IO/ABI mismatch')
    source=Path(variant['spirv']);destination=shader_dir/source.name
    if hashlib.sha256(source.read_bytes()).hexdigest()!=variant['spirv_sha256']:
        raise ValueError('Color chain SPIR-V identity changed')
    shutil.copyfile(source,destination)
    return {'chain_half_file':destination.name,'chain_half_abi':6,
            'chain_half_canonical_sha256':key,'chain_half_spirv_sha256':variant['spirv_sha256'],
            'chain_half_instructions':variant['fp16_arithmetic_instructions']}

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--game-data',type=Path,default=ROOT/'METAL GEAR RISING REVENGEANCE/GameData')
    parser.add_argument('--report',type=Path,default=ROOT/'analysis/graphics-shaders-scalar-alpha/report-fp32-alpha.json')
    parser.add_argument('--uniform-report',type=Path,default=ROOT/'analysis/graphics-shaders-uniform-texture/report-fp32-alpha.json')
    parser.add_argument('--ubo-def-report',type=Path,default=ROOT/'analysis/graphics-shaders-ubo-def-corpus/report-fp32.json')
    parser.add_argument('--point-sprite-report',type=Path,default=ROOT/'analysis/graphics-shaders-point-sprite/report-fp32-alpha.json')
    parser.add_argument('--rgb-half-report',type=Path,help='Explicit opt-in report for selected color-only PS; original FP32 modules remain fallback')
    parser.add_argument('--query-counter-report',type=Path,help='Optional exact FP32 early-tests sample-counter variants')
    parser.add_argument('--rgba-half-report',type=Path,help='Selected normal color variants with coverage guard; alpha callback retains RGB-only variant')
    parser.add_argument('--chain-half-report',type=Path,help='Selected color texture/SFU chains; specialization401 retains original RGB half policy')
    parser.add_argument('--output',type=Path,default=ROOT/'analysis/graphics-game-runtime')
    parser.add_argument('--graphics-library',type=Path,
                        default=ROOT/'analysis/graphics-vulkan-aarch64/mgr_game_graphics.so',
                        help='Exact native graphics library to stage; preserves independent build provenance')
    args=parser.parse_args();out=require_private_output(args.output);out.mkdir(parents=True,exist_ok=True)
    report=json.loads(args.report.read_text())
    if report['errors']:parser.error('Compile report contains failed shaders')
    by_name={entry['name']:entry for entry in report['entries']}
    uniform_variants={}
    ubo_variants={}
    point_variants={}
    rgb_variants={}
    counter_variants={}
    rgba_variants={}
    chain_variants={}
    if args.chain_half_report:
        chain_report=json.loads(args.chain_half_report.read_text())
        if chain_report.get('errors',0):parser.error('Color chain report contains errors')
        chain_variants={entry['sha256']:entry for entry in chain_report['entries']}
    if args.rgba_half_report:
        rgba_report=json.loads(args.rgba_half_report.read_text())
        if rgba_report.get('errors',0):parser.error('RGBA half report contains errors')
        rgba_variants={entry['sha256']:entry for entry in rgba_report['entries']}
    if args.query_counter_report:
        counter_report=json.loads(args.query_counter_report.read_text())
        if counter_report.get('errors',0):parser.error('Query counter report contains errors')
        counter_variants={entry['sha256']:entry for entry in counter_report['entries']}
    if args.rgb_half_report:
        rgb_report=json.loads(args.rgb_half_report.read_text())
        if rgb_report.get('errors',0):parser.error('RGB half report contains errors')
        rgb_variants={entry['sha256']:entry for entry in rgb_report['entries']}
    if args.point_sprite_report.exists():
        point_report=json.loads(args.point_sprite_report.read_text())
        if point_report['errors']:parser.error('Point-sprite compile report contains errors')
        point_variants={entry['sha256']:entry for entry in point_report['entries']
                        if entry.get('point_sprite_abi')==1}
    if args.ubo_def_report.exists():
        try:
            ubo_report=json.loads(args.ubo_def_report.read_text())
            if ubo_report['errors']:raise ValueError('DEF UBO compile report contains errors')
            ubo_variants={entry['sha256']:entry for entry in ubo_report['entries']}
        except (OSError,ValueError,KeyError,TypeError) as exc:
            print('Warning: ignoring optional DEF UBO report: '+str(exc),file=sys.stderr)
    if args.uniform_report.exists():
        uniform_report=json.loads(args.uniform_report.read_text())
        if uniform_report['errors']:parser.error('Uniform-texture compile report contains errors')
        uniform_variants={entry['sha256']:entry for entry in uniform_report['entries']
                          if entry.get('uniform_texture_sampler_mask',0)}
    shader_dir=out/'shaders';shader_dir.mkdir(exist_ok=True);manifest={}
    for archive in sorted(args.game_data.glob('shader*.dat')):
        data=archive.read_bytes()
        for entry in dat_entries(data):
            name=archive.name+':'+entry['name'];compiled=by_name[name]
            payload=data[entry['offset']:entry['offset']+entry['size']]
            if hashlib.sha256(payload).hexdigest()!=compiled['sha256']:raise ValueError('Input shader identity changed: '+name)
            canonical=payload[:bytecode_end(payload)];key=hashlib.sha256(canonical).hexdigest()
            # Our compiler initializes color registers and exports the complete
            # vec4 at main's end. No early return is supported by this emitter.
            color0_output = compiled['stage']=='frag' and any(
                op['role']=='destination' and op['register_type']=='color_out'
                and op['register_index']==0
                for ins in parse_shader(payload)['instructions']
                for op in ins['operands'])
            source=Path(compiled['spirv']);destination=shader_dir/source.name
            if hashlib.sha256(source.read_bytes()).hexdigest()!=compiled['spirv_sha256']:raise ValueError('SPIR-V identity changed: '+name)
            if not destination.exists() or hashlib.sha256(destination.read_bytes()).hexdigest()!=compiled['spirv_sha256']:
                shutil.copyfile(source,destination)
            inputs=[{'usage':SEMANTICS[d['semantic']],'index':d['semantic_index'],'location':d['register_index']}
                    for d in compiled['declarations'] if d['register_type']=='input' and compiled['stage']=='vert']
            mask=sum(1<<s['binding'] for s in compiled['samplers'])
            manifest[key]={'name':name,'file':destination.name,'stage':compiled['stage'],'inputs':inputs,
                           'spirv_sha256':compiled['spirv_sha256'],
                           'register_lowering':compiled.get('register_lowering','legacy-arrays'),
                           'sampler_dimensions':{str(s['binding']):s['dimension'] for s in compiled['samplers']},
                           'sampler_mask':mask,'discard':compiled.get('original_discard',compiled['has_discard']),
                           'writes_depth':compiled['writes_depth'],'missing_color0':compiled.get('alpha_test_missing_color0',False),
                           'color0_output':color0_output}
            if variant := rgb_variants.get(compiled['sha256']):
                ir=parse_shader(payload)
                # Encoded-depth outputs are not identifiable from SM3: the
                # opt-in report must select an actually observed color pass.
                expected={str(i):m for i,m in color_half_masks(ir).items()}
                if (compiled['stage']!='frag' or variant.get('stage')!='frag' or
                    compiled['writes_depth'] or variant.get('writes_depth') or
                    variant.get('color_fp16_abi')!=2 or variant.get('color_fp16_spec_id')!=400 or not expected or
                    variant.get('color_fp16_masks')!=expected or
                    variant.get('declarations')!=compiled['declarations'] or
                    variant.get('samplers')!=compiled['samplers'] or
                    variant.get('original_discard')!=compiled.get('original_discard',compiled['has_discard']) or
                    variant.get('alpha_test_specialization')!=compiled.get('alpha_test_specialization')):
                    raise ValueError('RGB half identity/dataflow/IO/coverage mismatch: '+name)
                src=Path(variant['spirv']);dst=shader_dir/src.name
                if hashlib.sha256(src.read_bytes()).hexdigest()!=variant['spirv_sha256']:
                    raise ValueError('RGB half SPIR-V identity mismatch: '+name)
                shutil.copyfile(src,dst)
                manifest[key].update(rgb_half_file=dst.name,rgb_half_abi=2,
                    rgb_half_canonical_sha256=key,
                    rgb_half_spirv_sha256=variant['spirv_sha256'],
                    rgb_half_instructions=variant['fp16_arithmetic_instructions'])
            point_variant=point_variants.get(compiled['sha256'])
            if variant := counter_variants.get(compiled['sha256']):
                manifest[key].update(stage_query_counter_variant(compiled,variant,payload,shader_dir,key))
            if variant := rgba_variants.get(compiled['sha256']):
                manifest[key].update(stage_rgba_variant(compiled,variant,payload,shader_dir,key))
            if variant := chain_variants.get(compiled['sha256']):
                manifest[key].update(stage_chain_variant(compiled,variant,payload,shader_dir,key))
            if point_variant:
                manifest[key].update(stage_point_sprite_variant(compiled,point_variant,payload,shader_dir,key))
            ubo_variant=ubo_variants.get(compiled['sha256'])
            if ubo_variant:
                try:manifest[key].update(stage_ubo_variant(compiled,ubo_variant,payload,shader_dir,key))
                except (OSError,ValueError,KeyError,TypeError) as exc:
                    print('Warning: optional DEF UBO variant ignored for '+name+': '+str(exc),file=sys.stderr)
            variant=uniform_variants.get(compiled['sha256'])
            if variant:
                if (compiled['sha256']==SHADOW_RECEIVER_INPUT and
                    not variant.get('float32_signed_zero_inf_nan_preserve',False)):
                    raise ValueError('Recompile shadow uniform variant with the required FP32 float controls')
                if compiled['stage']!='frag' or variant['uniform_texture_sampler_mask'] & ~mask:
                    raise ValueError('Uniform-texture variant disagrees with original stage/samplers: '+name)
                variant_source=Path(variant['spirv']);variant_destination=shader_dir/variant_source.name
                if hashlib.sha256(variant_source.read_bytes()).hexdigest()!=variant['spirv_sha256']:
                    raise ValueError('Uniform-texture SPIR-V identity changed: '+name)
                if not variant_destination.exists() or hashlib.sha256(variant_destination.read_bytes()).hexdigest()!=variant['spirv_sha256']:
                    shutil.copyfile(variant_source,variant_destination)
                manifest[key].update(uniform_texture_file=variant_destination.name,
                                     uniform_texture_spirv_sha256=variant['spirv_sha256'],
                                     uniform_texture_sampler_mask=variant['uniform_texture_sampler_mask'],
                                     uniform_float32_preserve_special=variant.get('float32_signed_zero_inf_nan_preserve',False),
                                     uniform_texture_spec_abi=1)
    (shader_dir/'manifest.json').write_text(json.dumps(manifest,separators=(',',':'))+'\n')
    paths={'d3d9.dll':ROOT/'analysis/graphics-game-d3d9/d3d9.dll',
           'd3dx9_43.dll':ROOT/'analysis/graphics-game-d3dx/d3dx9_43.dll',
           'mgr_game_graphics.so':args.graphics_library.resolve()}
    for name,path in paths.items():shutil.copyfile(path,out/name)
    receipt={'output':str(out),'canonical_shaders':len(manifest),
             'query_counter_variants':sum('query_counter_file' in v for v in manifest.values()),
             'rgba_half_variants':sum('rgba_half_file' in v for v in manifest.values()),
             'chain_half_variants':sum('chain_half_file' in v for v in manifest.values()),
             'rgb_half_variants':sum('rgb_half_file' in v for v in manifest.values()),
             'uniform_texture_variants':sum('uniform_texture_file' in v for v in manifest.values()),
             'ubo_def_variants':sum('ubo_override_file' in v for v in manifest.values()),
             'point_sprite_variants':sum('point_sprite_file' in v for v in manifest.values()),
             'uniform_fp32_preserve_variants':sum(v.get('uniform_float32_preserve_special',False) for v in manifest.values()),
             'shader_manifest_sha256':hashlib.sha256((shader_dir/'manifest.json').read_bytes()).hexdigest(),
             'bridge_files':{name:hashlib.sha256((out/name).read_bytes()).hexdigest() for name in paths}}
    (out/'stage-receipt.json').write_text(json.dumps(receipt,indent=2)+'\n')
    print(json.dumps(receipt,indent=2))
if __name__=='__main__':main()
