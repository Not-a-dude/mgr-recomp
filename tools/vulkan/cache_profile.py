#!/usr/bin/env python3
"""Normalize the saved Turnip report; deliberately performs no device query."""
import argparse
import hashlib
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]

def normalize(raw, msm):
    text = raw.read_text()
    fields = {}
    booleans = {}
    for line in text.splitlines():
        match = re.match(r'\s*([A-Za-z][A-Za-z0-9_]*)\s*=\s*(.+?)\s*$', line)
        if match:
            key, value = match.groups()
            if value in ('true', 'false'):
                old = booleans.get(key)
                if old is not None and old != (value == 'true'):
                    raise ValueError('conflicting device feature: '+key)
                booleans[key] = value == 'true'
            else:
                fields.setdefault(key, value)
    extensions = sorted(set(re.findall(r'^\s*(VK_[A-Za-z0-9_]+)\s*:\s*extension revision', text, re.M)))
    groups = []
    for chunk in re.split(r'Common Format Group\[\d+\]:', text)[1:]:
        before, _, after = chunk.partition('Properties:')
        names = re.findall(r'^\s*(FORMAT_\w+)\s*$', before, re.M)
        features = {}
        current = None
        for line in after.splitlines():
            m = re.match(r'\s*(linearTilingFeatures|optimalTilingFeatures|bufferFeatures):', line)
            if m:
                current=m[1];features[current]=[]
            elif current:
                m=re.match(r'\s*(FORMAT_FEATURE_\w+)\s*$', line)
                if m: features[current].append(m[1])
        if names: groups.append({'formats': names, **features})
    kernel=json.loads(msm.read_text())
    supported=[item for item in kernel if item.get('gpu_id') == 618 and 'gmem_bytes' in item]
    return {'schema':1,'source':'saved vulkaninfo --show-formats + readonly DRM MSM GET_PARAM',
            'snapshot_date':'2026-11-25',
            'raw_sha256':hashlib.sha256(raw.read_bytes()).hexdigest(),
            'kernel_report_sha256':hashlib.sha256(msm.read_bytes()).hexdigest(),
            'identity':{k:fields[k] for k in ('deviceName','apiVersion','driverVersion','vendorID','deviceID','driverName','driverInfo') if k in fields},
            'gmem_bytes': supported[0]['gmem_bytes'] if supported else None,
            'features':booleans,'reported_fields':fields,'extensions':extensions,
            'format_groups':groups,'kernel':kernel,
            'notes':['GMEM bytes are kernel-reported; tile-footprint estimates are heuristic.',
                     'LRZ is driver controlled, not a Vulkan enable feature.',
                     'Heap budget is a historical sample, not an allocation allowance.',
                     'Surface information was not queried; no game or window was launched.']}

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--raw',type=Path,default=ROOT/'analysis/devices/joyeuse-turnip-vulkaninfo.txt')
    parser.add_argument('--msm',type=Path,default=ROOT/'analysis/devices/joyeuse-msm.json')
    parser.add_argument('--output',type=Path,default=ROOT/'analysis/devices/joyeuse-turnip.json')
    args=parser.parse_args();profile=normalize(args.raw,args.msm)
    args.output.write_text(json.dumps(profile,indent=2)+'\n')
    print(json.dumps({'identity':profile['identity'],'gmem_bytes':profile['gmem_bytes'],
                      'features':len(profile['features']),'formats':sum(len(g['formats']) for g in profile['format_groups'])},indent=2))

if __name__=='__main__':main()
