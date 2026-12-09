#!/usr/bin/env python3
"""Compare private queued shadow/water state; no device or GPU execution."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import struct


def floats(draw, stage, register):
    return [None if x is None else struct.unpack('<f', struct.pack('<I', x))[0]
            for x in draw[stage]['register_bits'].get(str(register), [])]


def summarize(path):
    data = json.loads(path.read_text())
    receivers = [d for d in data['draws'] if 'newshadowreceiver' in d['ps']]
    water = [d for d in data['draws'] if 'modelshaderwtr' in d['ps']]
    groups = []
    previous = -1
    for receiver in receivers:
        casters = [d for d in data['draws'] if previous < d['op'] < receiver['op']
                   and 'shadowcaster' in d['ps']]
        checks = []
        for caster in casters:
            matched = {}
            for register in [28, 29, 31, 34]:
                a = caster['vertex_constants']['register_bits'][str(register)]
                b = receiver['fragment_constants']['register_bits'][str(register)]
                matched[str(register)] = all(x is None or y is None or x == y
                                             for x, y in zip(a, b))
            matched['184.x'] = (caster['vertex_constants']['register_bits']['184'][0] ==
                                receiver['fragment_constants']['register_bits']['184'][0])
            checks.append(dict(op=caster['op'], matched=matched))
        groups.append(dict(op=receiver['op'], caster_matches=checks,
                           depth_scale=floats(receiver, 'fragment_constants', 193),
                           pcf=floats(receiver, 'fragment_constants', 185),
                           cast_texture_size=floats(receiver, 'fragment_constants', 189),
                           shadow_zero=receiver['shadow_zero'],
                           shadow_unit=receiver['shadow_unit'],
                           stencil_reference=receiver['stencil_reference']))
        previous = receiver['op']
    camera = None
    if receivers:
        r = receivers[0]
        camera = dict(origin=[floats(r, 'fragment_constants', i)[3] for i in [12, 13, 14]],
                      forward=[-floats(r, 'fragment_constants', i)[2] for i in [12, 13, 14]])
    return dict(path=str(path), sha256=hashlib.sha256(path.read_bytes()).hexdigest(),
                pid=data['pid'], start_ticks=data['start_ticks'], frame=data['frame'],
                partial_queue=True, op_count=data['op_count'], camera=camera,
                receivers=groups, water=[dict(op=d['op'], shader=d['ps'], count=d['draw_count'],
                  textures=d['textures'], pipeline=d['pipeline'],
                  parameters={str(i):floats(d, 'fragment_constants', i)
                              for i in [40, 42, 43, 44, 45, 46, 48, 49, 193, 194]})
                    for d in water])


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('states', nargs='+', type=Path)
    p.add_argument('--output', required=True, type=Path)
    args = p.parse_args()
    states = [summarize(path) for path in args.states]
    comparisons = []
    for a, b in zip(states, states[1:]):
        av, bv = a['camera']['forward'], b['camera']['forward']
        cosine = sum(x*y for x, y in zip(av, bv))/math.sqrt(sum(x*x for x in av)*sum(x*x for x in bv))
        comparisons.append(dict(a=a['path'], b=b['path'],
            camera_rotation_degrees=math.degrees(math.acos(max(-1, min(1, cosine)))),
            camera_translation=math.dist(a['camera']['origin'], b['camera']['origin'])))
    args.output.write_text(json.dumps(dict(states=states, comparisons=comparisons), indent=2)+'\n')
    print(json.dumps(dict(states=len(states), comparisons=comparisons)))


if __name__ == '__main__':
    main()
