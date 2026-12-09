#!/usr/bin/env python3
"""Emit a private, exact-input shadow clip policy; no launch or deployment."""
import argparse,hashlib,json,re
from pathlib import Path
from catalog_graphics_assets import dat_entries
from sm3_to_spirv import Emitter,parse_shader,SHADOW_RECEIVER_INPUT

def source_for(ir):
    assert ir['sha256']==SHADOW_RECEIVER_INPUT and ir['stage']=='frag'
    source=Emitter(ir).emit()
    lines=source.splitlines();result=[];kills=0;inserted=False
    for line in lines:
        if line=='void main() {':
            result+=['layout(constant_id=302) const uint mgr_shadow_clip_policy=0u;',line,'bool mgr_shadow_rejected=false;']
            continue
        match=re.fullmatch(r'if \((any\(lessThan\(.+\)\))\) discard;',line)
        if match:
            # Policy1 retains the first three (view/plane) early exits and
            # combines only the four map-bound tests. Policy2 combines all7.
            condition='mgr_shadow_clip_policy==0u'+(' || mgr_shadow_clip_policy==1u'if kills<3 else '')
            result+=['if ('+condition+') {',line,'} else {','mgr_shadow_rejected = mgr_shadow_rejected || '+match[1]+';','}']
            kills+=1;continue
        if 'texture(s11,'in line and not inserted:
            assert kills==7
            result+=['if (mgr_shadow_clip_policy!=0u && mgr_shadow_rejected) discard;'];inserted=True
        result.append(line)
    assert kills==7 and inserted
    source='\n'.join(result)+'\n'
    # The four post-sampling edge margins are saturated to[0,1]. Their old
    # 1-(s+fract(-s)) staircase is1 at zero and0 elsewhere, apart from tiny
    # FP32 rounding residue. This affects only the final UNORM shadow factor;
    # projected UVs, depth, discard predicates and stencil remain untouched.
    start=source.index('r1.y = (fract(')
    end=source.index('out_c0=',start)
    old=source[start:end]
    replacement='''if (mgr_shadow_clip_policy==2u) {
// PCF is exactly one minus an integer multiple of1/4. Any edge term
// equal to1 therefore saturates the result to1; otherwise retain PCF.
oc0.z=any(equal(r0,vec4(0.0))) ? 1.0 : r1.x;
} else {
'''+old+'}\n'
    source=source[:start]+replacement+source[end:]
    return source

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--shader-dat',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();data=args.shader_dat.read_bytes()
    assert hashlib.sha256(data).hexdigest()=='69ff94fae3a74e40b932a41b8bfb6405187274047bfd9a7d14d8ce82ded99e6a'
    payload=None
    for entry in dat_entries(data):
        if entry['name']=='modelshadernewshadowreceiver.pso':payload=data[entry['offset']:entry['offset']+entry['size']];break
    assert payload is not None
    source=source_for(parse_shader(payload));args.output.mkdir(parents=True,exist_ok=True)
    path=args.output/'shadow-clip.frag';path.write_text(source)
    (args.output/'source-receipt.json').write_text(json.dumps(dict(input_sha256=SHADOW_RECEIVER_INPUT,
        source_sha256=hashlib.sha256(source.encode()).hexdigest(),policies={'0':'original7kills','1':'early3+combined4','2':'combined7+color-edge-step'},
        precision='FP32 throughout; original coordinate/depth arithmetic, samples and reject predicates retained'),indent=2)+'\n')
    print(path)

if __name__=='__main__':main()
