#!/usr/bin/env python3
"""Invented shader fixture for exact-zero partial evaluation. No game input.

The production hash pin is overridden only in this isolated generator process
for invented bytes, then restored. Never stage this fixture as a game shader.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import sm3_to_spirv as compiler
from build_sm3_smoke import instruction, reg, shader


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=Path(__file__).resolve().parents[2] / 'analysis/graphics-shadow-zero-smoke')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    vs = []
    for semantic, typ, index in [(0x80000000, 1, 0), (0x80000005, 1, 1),
                                  (0x80000000, 6, 0), (0x80000005, 6, 1)]:
        vs += instruction(31, semantic, reg(typ, index, True))
    vs += instruction(1, reg(6, 0, True), reg(1, 0))
    vs += instruction(1, reg(6, 1, True), reg(1, 1))
    ps = instruction(31, 0x80000005, reg(1, 0, True))
    ps += instruction(31, 0x90000000, reg(10, 0, True))
    ps += instruction(66, reg(0, 0, True), reg(1, 0), reg(10, 0))
    # Actual remaining shadow bounds kills: c184.z<0 and c184.y>0.
    z184 = (reg(2, 184) & ~(0xff << 16)) | (0xaa << 16)
    minus_y184 = (reg(2, 184) & ~(0xff << 16)) | (0x55 << 16) | (1 << 24)
    x184 = reg(2, 184) & ~(0xff << 16)
    w184 = (reg(2, 184) & ~(0xff << 16)) | (0xff << 16)
    ps += instruction(1, reg(0, 5, True), z184)
    ps += instruction(65, reg(0, 5, True))
    ps += instruction(1, reg(0, 5, True), minus_y184)
    ps += instruction(65, reg(0, 5, True))
    # Actual arithmetic at an all+0 gate hit: dot(0,1)=0, rcp(0)=Inf,
    # Inf*0=NaN. Preserve the original expression and make its comparison affect
    # finite output; compare ordinary/candidate pixels, never assert NaN bits.
    ps += instruction(9, reg(0, 1, True), reg(2, 10), reg(2, 60))
    ps += instruction(6, reg(0, 1, True), reg(0, 1))
    ps += instruction(5, reg(0, 1, True), reg(0, 1), reg(2, 11))
    for index in (28, 29, 31, 34):
        ps += instruction(2, reg(0, 1, True), reg(0, 1), reg(2, index))
    ps += instruction(65, reg(0, 1, True))
    ps += instruction(88, reg(0, 4, True), reg(0, 1), reg(2, 71), reg(2, 72))
    ps += instruction(1, reg(0, 3, True), reg(2, 10))
    for index in (11, 28, 29, 31, 34):
        ps += instruction(2, reg(0, 3, True), reg(0, 3), reg(2, index))
    # TEX.R multiplies the base vector; swizzle xxxx on temporary r0.
    tex_r = (reg(0, 0) & ~(0xff << 16))
    ps += instruction(5, reg(8, 0, True), reg(2, 70), tex_r)
    ps += instruction(2, reg(8, 0, True), reg(8, 0), reg(0, 3))
    ps += instruction(2, reg(8, 0, True), reg(8, 0), reg(0, 4))
    # Spec301 may substitute only Y/Z; X=Inf and finite W must retain their
    # ordinary UBO bits and original arithmetic influence on actual pixels.
    ps += instruction(5, reg(0, 6, True), x184, reg(2, 11))
    ps += instruction(88, reg(0, 7, True), reg(0, 6), reg(2, 71), reg(2, 72))
    ps += instruction(2, reg(8, 0, True), reg(8, 0), reg(0, 7))
    ps += instruction(2, reg(8, 0, True), reg(8, 0), w184)
    vertex = shader(0xfffe0300, vs)
    fragment = shader(0xffff0300, ps)
    (args.output / 'shadow.vso').write_bytes(vertex)
    (args.output / 'shadow.pso').write_bytes(fragment)
    ordinary = compiler.compile_shader(fragment, args.output, alpha_test=True)
    production_pin = compiler.SHADOW_RECEIVER_INPUT
    try:
        compiler.SHADOW_RECEIVER_INPUT = hashlib.sha256(fragment).hexdigest()
        candidate = compiler.compile_shader(fragment, args.output, alpha_test=True, uniform_textures=True)
    finally:
        compiler.SHADOW_RECEIVER_INPUT = production_pin
    vertex_info = compiler.compile_shader(vertex, args.output)
    for source, destination in [(ordinary['spirv'], 'ordinary.frag.spv'),
                                (candidate['spirv'], 'candidate.frag.spv'),
                                (vertex_info['spirv'], 'shadow.vert.spv')]:
        shutil.copyfile(source, args.output / destination)
    # Diagnostic control: the same optimized candidate, but SpecId301 renamed
    # to unused302, keeping its false default so runtime can select300 only.
    words=list(struct.unpack('<'+'I'*(len((args.output/'candidate.frag.spv').read_bytes())//4),
                             (args.output/'candidate.frag.spv').read_bytes()))
    renamed=0;offset=5
    while offset<len(words):
        count=words[offset]>>16
        if not count: raise ValueError('Malformed candidate SPIR-V')
        if words[offset]&65535==71 and count==4 and words[offset+2]==1 and words[offset+3]==301:
            words[offset+3]=302;renamed+=1
        offset+=count
    if renamed!=1: raise ValueError('Expected one surviving unit-bounds SpecId301')
    control=args.output/'candidate.bounds-off.frag.spv'
    control.write_bytes(struct.pack('<'+'I'*len(words),*words))
    subprocess.run(['spirv-val','--target-env','vulkan1.1',str(control)],check=True)
    manifest = {'synthetic': True, 'game_input': False, 'production_pin': production_pin,
                'compiler_pin_override_only_in_generator_process': True,
                'ordinary': ordinary, 'candidate': candidate, 'vertex': vertex_info,
                'purpose': 'runtime Spec300/301 hit/miss/snapshots and partialc184 X/W preservation; actual GPU pixel/query/stencil equivalence; no NaN bit oracle'}
    (args.output / 'fixture.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(args.output / 'fixture.json')


if __name__ == '__main__':
    main()
