#!/usr/bin/env python3
"""Bounded CPU inspection of raw private RenderDoc shadow readbacks."""
import argparse
import array
import hashlib
import json
import math
import os
from pathlib import Path
from PIL import Image


def inspect(root):
    result = {}
    for name in ['screen-depth', 'near-map', 'far-map']:
        raw = (root/(name+'.bin')).read_bytes()
        values = array.array('f'); values.frombytes(raw)
        size = (1600, 720) if name == 'screen-depth' else (1024, 1024)
        assert len(values) == size[0]*size[1]
        result[name] = dict(bytes=len(raw), minimum=min(values), maximum=max(values),
                           zero=sum(x == 0 for x in values), one=sum(x == 1 for x in values),
                           finite=sum(math.isfinite(x) for x in values),
                           sha256=hashlib.sha256(raw).hexdigest())
        def intensity(x):
            if not math.isfinite(x):
                return 0
            if name == 'screen-depth':
                x = math.log1p(max(0, 0.1+9999.90039*x))/math.log1p(300)
            return round(max(0, min(1, x))*255)
        image = Image.frombytes('L', size, bytes(intensity(x) for x in values))
        image.save(root/(name+'.png'))
    for name in ['near-mask', 'combined-mask']:
        raw = (root/(name+'.bin')).read_bytes()
        assert len(raw) == 1600*720*4
        image = Image.frombytes('RGBA', (1600, 720), raw, 'raw', 'BGRA')
        image.getchannel('B').save(root/(name+'.png'))
        channels = {}
        for channel in ['R', 'G', 'B', 'A']:
            histogram = image.getchannel(channel).histogram()
            channels[channel] = dict(minimum=next(i for i,n in enumerate(histogram) if n),
                maximum=max(i for i,n in enumerate(histogram) if n),
                nonwhite=sum(histogram[:255]), zero=histogram[0], white=histogram[255],
                histogram=histogram)
        result[name] = channels
    (root/'pixel-stats.json').write_text(json.dumps(result, indent=2)+'\n')
    print(json.dumps(dict(root=str(root), depths={k:v for k,v in result.items() if 'mask' not in k},
          masks={k:{c:{s:n for s,n in v.items() if s != 'histogram'} for c,v in channels.items()}
                 for k,channels in result.items() if 'mask' in k})))


def main():
    p = argparse.ArgumentParser(description=__doc__);p.add_argument('roots', nargs='+', type=Path)
    args = p.parse_args()
    os.sched_setaffinity(0, {0,1});os.nice(15)
    for root in args.roots:
        inspect(root)


if __name__ == '__main__':
    main()
