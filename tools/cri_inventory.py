#!/usr/bin/env python3
"""Bounded installed CRI media inventory; metadata/headers only, no execution."""
import argparse
import collections
import hashlib
import json
from pathlib import Path
import struct
from catalog_graphics_assets import utf_table, cpk_directory
from cri_usm import chunks, adx_prefix

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--game-data',type=Path,default=Path(__file__).resolve().parents[1]/'METAL GEAR RISING REVENGEANCE/GameData')
    parser.add_argument('--output',type=Path,default=Path('analysis/cri-native-20261129/format-inventory.json'))
    args=parser.parse_args();base=args.game_data;result={'usm':[],'sound_cpks':[],
        'scope':'Loose-file extension census; first64KiB USM metadata and bounded first ADX group per stream; sound CPK TOCs plus first3WEM headers. No full video-file hash or decoding.'}
    result['loose_extensions']=dict(collections.Counter(p.suffix.lower() for p in base.rglob('*') if p.is_file()))
    for path in sorted(base.rglob('*.usm')):
        with path.open('rb') as f: prefix=f.read(65536)
        metadata=[];offset=0;tags=collections.Counter()
        while offset+32<=len(prefix):
            head=prefix[offset:offset+32];extent=struct.unpack_from('>I',head,4)[0]+8
            if extent<32:break
            start=offset+8+struct.unpack_from('>H',head,8)[0]
            end=offset+extent-struct.unpack_from('>H',head,10)[0]
            tags[head[:4].decode('ascii','replace')]+=1
            if start<=end<=len(prefix) and prefix[start:start+4]==b'@UTF':
                metadata.append({'tag':head[:4].decode('ascii'),'kind':head[15],'channel':head[12],'rows':utf_table(prefix[start:end])})
            offset+=extent
        row={'path':str(path.relative_to(base)),'file_size':path.stat().st_size,
             'first64KiB_sha256':hashlib.sha256(prefix).hexdigest(),
             'first64KiB_chunk_tags':dict(tags),'metadata':metadata,'adx_headers':[]}
        audio_channels=sorted({m['channel'] for m in metadata if m['tag']=='@SFA' and any('sampling_rate'in r for r in m['rows'])})
        for channel in audio_channels:
            data,receipts=adx_prefix(path,channel=channel,groups=1)
            size=struct.unpack_from('>H',data,2)[0]+4
            row['adx_headers'].append({'stream_channel':channel,'header_sha256':hashlib.sha256(data[:size]).hexdigest(),
                'encoding':data[4],'block_size':data[5],'sample_bits':data[6],'channels':data[7],
                'sample_rate':struct.unpack_from('>I',data,8)[0],
                'total_samples':struct.unpack_from('>I',data,12)[0],'cutoff':struct.unpack_from('>H',data,16)[0],
                'version':data[18],'revision':data[19],'header_size':size,'first_payload_offset':receipts[0]['payload_offset']})
        result['usm'].append(row)
    for path in sorted((base/'sound').glob('*.cpk')):
        head,rows=cpk_directory(path)
        samples=[]
        with path.open('rb') as file:
            for row in rows[:3]:
                file.seek(row['absolute_offset']);data=file.read(min(row['FileSize'],512))
                sample={'name':row['FileName'],'absolute_offset':row['absolute_offset'],'bytes_read':len(data),'header_sha256':hashlib.sha256(data).hexdigest(),'magic':data[:12].hex()}
                if data[:4]==b'RIFF' and data[8:12]==b'WAVE':
                    pos=12
                    while pos+8<=len(data):
                        size=struct.unpack_from('<I',data,pos+4)[0]
                        if data[pos:pos+4]==b'fmt ' and size>=16 and pos+24<=len(data):
                            fmt,channels,rate=struct.unpack_from('<HHI',data,pos+8);sample.update(wave_format=fmt,channels=channels,sample_rate=rate);break
                        pos+=8+size+(size&1)
                samples.append(sample)
        result['sound_cpks'].append({'path':str(path.relative_to(base)),'size':path.stat().st_size,
            'entries':len(rows),'extensions':dict(collections.Counter(Path(r['FileName']).suffix.lower() for r in rows)),
            'first_entries':rows[:3],'header_samples':samples})
    args.output.parent.mkdir(parents=True,exist_ok=True);args.output.write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps({'usm':len(result['usm']),'adx_stream_headers':sum(len(r['adx_headers']) for r in result['usm']),
                      'sound_cpk_entries':sum(r['entries'] for r in result['sound_cpks']),'output':str(args.output)}))
if __name__=='__main__':main()
