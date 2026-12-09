#!/usr/bin/env python3
"""Prepare private same-pixel opaque-color input variants of executed water PSes.

This is an effect tradeoff: it removes distorted opaque-color lookup while
retaining both depth lookups, their foreground guard, alpha, discard and all
FP32 coordinate/normal/reflection calculations. The caller must use a separate
immutable color input attachment, never feedback from the water output.
The generated modules do not themselves enable render-pass fusion.
"""
import argparse,hashlib,json,re
from pathlib import Path

KEYS={
    '7ef8dd0ebb056c269f4df5d8dde2f0a00582c6a3c798149b6fdf275721e1b713',
    'bce23082b5e2177fd65ed50c79094c82ad00b6428d371329a0df6d31ad0caa72',
}

def sha(data):return hashlib.sha256(data).hexdigest()

def transform(source):
    declaration='layout(set=2,binding=12) uniform sampler2D s12;'
    assert source.count(declaration)==1
    assert source.count('texture(s13,')>=2
    replacement='layout(input_attachment_index=0,set=3,binding=0) uniform subpassInput mgr_opaque_input;'
    result=source.replace(declaration,replacement)
    expression='texture(s12,((r1).xyzw).xy)'
    count=result.count(expression)
    assert count in (3,4),f'Unexpected opaque sampler paths: {count}'
    result=result.replace(expression,'subpassLoad(mgr_opaque_input)')
    assert not re.search(r'\bs12\b',result)
    assert result.count('texture(s13,')==source.count('texture(s13,')
    return result,count

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--water-root',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();args.output.mkdir(parents=True,exist_ok=True)
    rows=json.loads((args.water_root/'report.json').read_text())['entries'];output=[]
    assert {row['sha256']for row in rows}==KEYS
    for row in rows:
        filename=row['sha256']+'-color16-chain-v6-alpha.frag'
        path=args.water_root/'shaders'/filename
        if not path.exists():path=args.water_root/filename
        source=path.read_text();assert sha(source.encode())==row['glsl_sha256']
        result,count=transform(source)
        name=row['sha256']+'-water-input-v1.frag';(args.output/name).write_text(result)
        output.append(dict(input_sha256=row['sha256'],source_sha256=sha(source.encode()),
            glsl=name,glsl_sha256=sha(result.encode()),input_attachment=dict(set=3,binding=0,index=0),
            replaced_sample_paths=count,depth_samples_unchanged=source.count('texture(s13,'),
            color_chain_abi=6,protected_precision='FP32 unchanged',
            effect_tradeoff='same-pixel opaque color instead of distorted refraction',
            renderpass_contract='immutable snapshot input, distinct water color output, single sample'))
    (args.output/'source-receipt.json').write_text(json.dumps(dict(entries=output,runtime_integrated=False),indent=2)+'\n')

if __name__=='__main__':main()
