#!/usr/bin/env python3
"""Add guarded one-fetch PCF policies to the private projected receiver source.

Policy 1 uses a standard 2x2 box PCF; policy 2 weights that same gather to
reproduce the original narrow four nearest taps. The renderer must prove a
1024-square, single-level nearest R32 image and offsets <= half a texel.
No projection, depth, rejection, coverage or stencil calculation is changed.
"""
import argparse
import hashlib
import json
from pathlib import Path


HELPER = '''layout(constant_id=306) const uint mgr_shadow_gather_policy=0u;
float mgr_gather_pcf(vec2 center, vec2 positive, vec2 negative, float receiver) {
    if (mgr_shadow_gather_policy==3u)
        return texture(s11,center).x-receiver>=0.0 ? 0.0 : 1.0;
    // textureGather order: (lowX,highY), (highX,highY),
    // (highX,lowY), (lowX,lowY). Comparison stays FP32, as in SM3.
    vec4 depths=textureGather(s11,center,0);
    vec4 lit=vec4(greaterThanEqual(depths-vec4(receiver),vec4(0.0)));
    if (mgr_shadow_gather_policy==1u)
        return 1.0-dot(lit,vec4(0.25));
    // All four original point taps lie inside this gather footprint when
    // |offset|<=0.5 texel. Count the taps that select each high column/row.
    // Keep the original rounded FP32 tap coordinates. Reassociating these
    // expressions into fract(center)+radius moved three checkerboard pixels.
    vec2 boundary=floor(center*1024.0-0.5)+1.0;
    vec2 high=(step(boundary,positive*1024.0)+
               step(boundary,negative*1024.0))*0.5;
    return 1.0-mix(mix(lit.w,lit.z,high.x),
                   mix(lit.x,lit.y,high.x),high.y);
}
'''


def transform(source):
    assert source.count('layout(constant_id=305)') == 1
    source = source.replace('vec4 mgr_selected(vec4 mgr_depth) {',
                            HELPER+'vec4 mgr_selected(vec4 mgr_depth) {')
    first = 'r2.xyzw = (texture(s11,((r2).xyzw).xy)).xyzw;'
    last = 'r1.x = (((r1).yyyy+(r1).xxxx)).x;'
    # Three complete FP32 paths: selected, original and projected.
    assert source.count(first) == source.count(last) == 3
    cursor = 0
    for _ in range(3):
        begin = source.index(first, cursor)
        end = source.index(last, begin)+len(last)
        original = source[begin:end]
        replacement = '''if (mgr_shadow_gather_policy!=0u) {
vec2 mgr_positive=r2.xy;
vec2 mgr_center=r1.yz;
// Match the original multiply/add order for its negative tap.
vec2 mgr_negative=get_c(185).zz*(get_c(3).yy*get_c(189).xx)+mgr_center;
r1.x=mgr_gather_pcf(mgr_center,mgr_positive,mgr_negative,r1.x);
} else {
'''+original+'\n}'
        source = source[:begin]+replacement+source[end:]
        cursor = begin+len(replacement)
    return source


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args()
    original=args.source.read_text()
    assert hashlib.sha256(original.encode()).hexdigest() == 'ae90640cc7572efaf3207cb265993a1b1abb8775343d1deb8d7d96aa73706fb4', 'Unexpected projection source'
    result=transform(original)
    args.output.mkdir(parents=True,exist_ok=True)
    (args.output/'shadow-gather.frag').write_text(result)
    (args.output/'source-receipt.json').write_text(json.dumps(dict(
        input_source_sha256=hashlib.sha256(original.encode()).hexdigest(),
        source_sha256=hashlib.sha256(result.encode()).hexdigest(),
        spec_id=306,policies={'0':'four original point samples','1':'one gather, box PCF','2':'one gather, narrow point-tap weights','3':'one nearest shadow comparison'},
        coordinates_depth_derivatives='FP32 unchanged',required_image='1024x1024 R32, mip1/layer1/sample1, nearest, no anisotropy',
        max_offset_texels=0.5),indent=2)+'\n')


if __name__=='__main__': main()
