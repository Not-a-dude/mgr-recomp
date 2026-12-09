#!/usr/bin/env python3
"""Emit a private full-resolution near/far receiver, never compile/deploy it.

Original highp receiver expressions are retained. Shader-local discard becomes
a cascade miss, not a fragment kill. Near coverage wins even when its PCF result
is lit; only a near miss evaluates FAR. Both misses write the exact clear RGBA.
"""
import argparse,copy,hashlib,json,re,struct
from pathlib import Path

PS_SHA='ae90640cc7572efaf3207cb265993a1b1abb8775343d1deb8d7d96aa73706fb4'
VS_SHA='b21e92e18d35d60f193f989aeedf816fda1288b7d691c92f7cb5b624a3686f1d'
FAR_REGISTERS=(10,11,12,13,14,15,28,29,31,34,184,185,189,193)

def sha(data):return hashlib.sha256(data).hexdigest()

def function_body(source,name):
    token='vec4 '+name+'(vec4 mgr_depth) {'
    begin=source.index(token)+len(token);level=1;end=begin
    while level:
        if source[end]=='{':level+=1
        elif source[end]=='}':level-=1
        end+=1
    return source[begin:end-1]

def cascade_function(body,name,far):
    assert body.count('return oc0;')==1
    assert body.count('discard;')==8
    used={int(x)for x in re.findall(r'get_c\((\d+)\)',body)}
    assert used<=set(range(4))|set(FAR_REGISTERS)|set(range(208,214)),used
    body=body.replace('discard;','return false;')
    body=body.replace('return oc0;','mgr_color=oc0; return true;')
    if far:
        body=re.sub(r'\bget_c\(', 'mgr_far_c(',body)
        body=body.replace('mgr_projected_ray_a','mgr_far_projected_ray_a')
        body=body.replace('mgr_projected_ray_b','mgr_far_projected_ray_b')
        assert body.count('texture(s11,')==4
        body=body.replace('texture(s11,','texture(s12,')
    return 'bool '+name+'(vec4 mgr_depth,out vec4 mgr_color) {\n'+body+'}\n'

def fragment_source(source,diagnostic=False):
    assert sha(source.encode())==PS_SHA,'Unexpected protected projection source'
    header=source[:source.index('vec4 mgr_selected(')]
    header=header.replace('layout(set=2,binding=11) uniform sampler2D s11;',
        'layout(set=2,binding=11) uniform sampler2D s11;\n'
        'layout(set=2,binding=12) uniform sampler2D s12;')
    header=header.replace('layout(location=0) out vec4 out_c0;',
        'layout(location=4) in vec4 mgr_far_projected_ray_a;\n'
        'layout(location=5) in vec2 mgr_far_projected_ray_b;\n'
        'layout(location=0) out vec4 out_c0;')
    if diagnostic:header+='layout(location=1) out vec4 mgr_out_coverage;\n'
    header+='layout(constant_id=307) const uint mgr_fused_shadow_abi=1u;\n'
    far='vec4 mgr_far_c(int n) {\n'
    for offset,original in enumerate(FAR_REGISTERS):
        far+=f'if(n=={original}) return constants.c[{214+offset}];\n'
    for offset in range(6):far+=f'if(n=={208+offset}) return constants.c[{228+offset}];\n'
    far+='return get_c(n);\n}\n'
    functions=''
    for side in ('near','far'):
        for path in ('original','projected'):
            functions+=cascade_function(function_body(source,'mgr_'+path),
                'mgr_'+side+'_'+path,side=='far')
        functions+=f'''bool mgr_{side}(vec4 mgr_depth,out vec4 mgr_color) {{
uint bits=floatBitsToUint(mgr_depth.x);
if (mgr_shadow_clip_policy==2u && mgr_shadow_projection_abi==1u &&
    bits>0x358637bdu && bits<0x3f7fff00u)
    return mgr_{side}_projected(mgr_depth,mgr_color);
return mgr_{side}_original(mgr_depth,mgr_color);
}}
'''
    main='''void main() {
vec4 mgr_depth=texture(s6,link0.xy); // Exactly one screen-depth lookup.
vec4 mgr_color;
vec4 mgr_clear=constants.c[234];
uint mgr_selected_cascade=0u;
if (mgr_fused_shadow_abi!=1u) { out_c0=vec4(1.0,0.0,1.0,1.0); return; }
if (mgr_near(mgr_depth,mgr_color)) {
    out_c0=mgr_color;
    mgr_selected_cascade=1u;
} else if (mgr_far(mgr_depth,mgr_color)) {
    // Original far writes B/A only and MIN-blends against untouched clear.
    out_c0=vec4(mgr_clear.rg,min(mgr_clear.b,mgr_color.b),
                min(mgr_clear.a,mgr_color.a));
    mgr_selected_cascade=2u;
} else out_c0=mgr_clear;
'''
    if diagnostic:main+='mgr_out_coverage=vec4(float(mgr_selected_cascade)/255.0,0.0,0.0,mgr_selected_cascade!=0u ? 1.0 : 0.0);\n'
    return header+far+functions+main+'}\n'

def vertex_source(source):
    assert sha(source.encode())==VS_SHA,'Unexpected protected projection VS'
    source=source.replace('layout(location=3) out vec2 mgr_projected_ray_b;',
        'layout(location=3) out vec2 mgr_projected_ray_b;\n'
        'layout(location=4) out vec4 mgr_far_projected_ray_a;\n'
        'layout(location=5) out vec2 mgr_far_projected_ray_b;')
    extra=''
    for index in range(6):
        lane='mgr_far_projected_ray_a.'+'xyzw'[index]if index<4 else'mgr_far_projected_ray_b.'+'xy'[index-4]
        extra+=f'{lane}=mgr_shadow_projection_abi==1u ? dot(mgr_view_ray,get_c({228+index}).xyz) : 0.0;\n'
    end=source.rfind('}')
    return source[:end]+extra+source[end:]

def reference_source(source):
    assert sha(source.encode())==PS_SHA
    source=source.replace('layout(location=0) out vec4 out_c0;',
        'layout(location=0) out vec4 out_c0;\n'
        'layout(location=1) out vec4 mgr_out_coverage;\n'
        'layout(constant_id=309) const uint mgr_reference_cascade=1u;')
    assert source.count('void main() {')==1
    return source.replace('void main() {','void main() {\n'
        'mgr_out_coverage=vec4(float(mgr_reference_cascade)/255.0,0.0,0.0,1.0);')

def write_pairs(cases,path):
    # Retain original captured matrices, but vary NEAR and FAR independently.
    assert len(cases)>=17
    near=cases[0];far=cases[1];pairs=[]
    def add(name,n,f,screen=None,clear=(1,1,1,1),near_map=None,far_map=None):
        pairs.append(dict(name=name,screen=screen or n['screen'],
            near=dict(vc=n['vc'],pc=n['pc'],map=near_map or n['map']),
            far=dict(vc=f['vc'],pc=f['pc'],map=far_map or f['map']),clear=list(clear)))
    for test in cases:
        add(test['name']+'-as-near',test,far,screen=test['screen'])
        add(test['name']+'-as-far',near,test,screen=test['screen'])
    for n in (cases[0],cases[2]):
        for f in(cases[1],cases[3]):add(n['name']+'-'+f['name'],n,f)
    for clear in ((0,.25,.5,0),(1,0,0,1),(.25,.5,.75,.5)):
        add('nonwhite-clear-'+str(len(pairs)),near,far,clear=clear)
    for nm,fm in(('flat-zero.bin','flat-one.bin'),('flat-one.bin','flat-zero.bin'),('checker.bin','flat-one.bin')):
        add('priority-'+nm+'-'+fm,near,far,near_map=nm,far_map=fm)
    path.write_text(json.dumps(pairs,indent=2)+'\n')
    # Procedural texture data, not original game payload. Stream one row.
    for name,kind in(('flat-zero.bin',0),('flat-one.bin',1),('checker.bin',2)):
        with(path.parent/name).open('wb')as stream:
            for y in range(1024):
                stream.write(b''.join(struct.pack('<f',float(kind if kind<2 else(x+y)%2))for x in range(1024)))

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fragment',type=Path,required=True)
    parser.add_argument('--vertex',type=Path,required=True)
    parser.add_argument('--cases',type=Path)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();args.output.mkdir(parents=True,exist_ok=True)
    ps=args.fragment.read_text();vs=args.vertex.read_text()
    outputs={'fused-shadow.frag':fragment_source(ps),
        'fused-shadow-coverage.frag':fragment_source(ps,True),
        'fused-shadow.vert':vertex_source(vs),
        'reference-coverage.frag':reference_source(ps)}
    for name,source in outputs.items():(args.output/name).write_text(source)
    if args.cases:write_pairs(json.loads(args.cases.read_text()),args.output/'pairs.json')
    (args.output/'source-receipt.json').write_text(json.dumps(dict(
        fragment_source_sha256=PS_SHA,vertex_source_sha256=VS_SHA,
        output_sha256={name:sha(source.encode())for name,source in outputs.items()},
        abi=1,spec_id=307,far_sampler=12,far_registers=list(FAR_REGISTERS),
        far_register_base=214,far_projection_base=228,clear_register=234,
        precision='Original FP32 projection/depth/UV/coverage expressions retained',
        screen_depth_fetches=1,near_priority='Coverage, including lit NEAR results',
        compiled=False,deployed=False),indent=2)+'\n')
    print(str(args.output))

if __name__=='__main__':main()
