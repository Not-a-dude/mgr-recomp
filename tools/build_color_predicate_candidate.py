#!/usr/bin/env python3
"""Small bounded shader-only candidate; no game launch or runtime deployment."""
import hashlib
import json
from pathlib import Path
import resource
import subprocess
import sys

from catalog_graphics_assets import dat_entries
from sm3_to_spirv import Emitter, compile_shader, parse_shader
from test_sm3_to_spirv import ShaderCompilerTests

ROOT=Path(__file__).resolve().parents[1]
OUT=ROOT/'analysis/query-counter-20261129/predicates'

def main():
    # Each compiler is short lived; cap this script and its children even when
    # the desktop has too little spare RAM to admit a full backend build.
    resource.setrlimit(resource.RLIMIT_AS,(192*1024**2,192*1024**2))
    OUT.mkdir(exist_ok=True)
    old=json.loads((OUT.parent/'chain-report.json').read_text())['entries']
    selected={r['sha256']:r for r in old}
    data=(ROOT/'METAL GEAR RISING REVENGEANCE/GameData/shader.dat').read_bytes()
    rows=[]
    for entry in dat_entries(data):
        payload=data[entry['offset']:entry['offset']+entry['size']]
        digest=hashlib.sha256(payload).hexdigest()
        if digest not in selected or any(r['sha256']==digest for r in rows):continue
        row=compile_shader(payload,OUT/'shaders',color_fp16=True,alpha_test=True,
                           color_fp16_texture=True,color_fp16_sfu=True,fold_color_predicates=True)
        row['name']=selected[digest]['name'];rows.append(row)
    (OUT/'report.json').write_text(json.dumps(dict(entries=rows,errors=0),indent=2)+'\n')
    pairs=[]
    previous=json.loads((OUT.parent/'chain-audit.json').read_text())['pairs']
    for row in rows:
        if not row['color_predicate_folds']:continue
        control=next(p for p in previous if p['label'].endswith(':chain-v6') and row['sha256'] in p['ps'])
        for enabled in (False,True):
            pairs.append(dict(control,label=row['name']+':predicates-'+str(int(enabled)),
                ps='$HOME/mgr-aot/query-counter-20261129/tests/predicates/'+Path(row['spirv']).name,
                specializations=[dict(id=400,value=1),dict(id=401,value=1),dict(id=402,value=int(enabled))]))
    (OUT/'audit.json').write_text(json.dumps(dict(pairs=pairs),indent=2)+'\n')

    # Exhaust all half encodings in a real multi-tile fragment fixture. Any
    # difference discards, so the existing exact-stencil test must fail.
    ir=parse_shader(ShaderCompilerTests.predicate_fixture())
    bodies=[];header=None
    for folded in (False,True):
        source=Emitter(ir,alpha_test=True,color_fp16=True,color_fp16_sfu=True,
                       fold_color_predicates=folded).emit()
        prologue,body=source.split('void main() {\n',1)
        if header is None:header=prologue
        body=body.rsplit('}',1)[0]
        body=body.replace('out_c0=','return ')
        bodies.append('vec4 '+('folded' if folded else 'original')+'() {\n'+body+'}\n')
    injection='''
if(n==3) return vec4(unpackHalf2x16((uint(gl_FragCoord.x)+1600u*uint(gl_FragCoord.y))&65535u).x);
if(n==4) return vec4(1.0);
if(n==7) return vec4(0.25,0.5,0.75,1.0);
if(n==8) return vec4(0.5,0.5,0.5,1.0);
'''
    header=header.replace('vec4 get_c(int n) {','vec4 get_c(int n) {\n'+injection)
    fixture=header+''.join(bodies)+'''void main() {
vec4 a=original(),b=folded();
if(any(notEqual(a,b))) discard;
out_c0=a;
}
'''
    fixture_path=OUT/'pattern.frag';fixture_path.write_text(fixture)
    subprocess.run(['glslangValidator','-V','--target-env','vulkan1.1','-Od','-S','frag',
                    str(fixture_path),'-o',str(OUT/'pattern.frag.spv')],check=True,capture_output=True)
    subprocess.run(['spirv-val','--target-env','vulkan1.1',str(OUT/'pattern.frag.spv')],check=True)
    print(json.dumps({r['name']:r['color_predicate_folds'] for r in rows}))
    print(json.dumps(dict(self_peak_kib=resource.getrusage(resource.RUSAGE_SELF).ru_maxrss,
                          child_peak_kib=resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss,
                          address_space_limit_mib=192)))

if __name__=='__main__':main()
