#!/usr/bin/env python3
"""Measure private DDS -> ASTC candidates; never modify game assets or deploy.

Unknown shader role is intentional: PSNR does not prove that a normal map,
font, lookup table or alpha mask can tolerate the same block size as albedo.
"""
import argparse
import hashlib
import io
import json
import math
from pathlib import Path
import struct
import subprocess
import time
from PIL import Image, ImageChops, ImageStat


def dds_info(data):
    if len(data)<128 or data[:4]!=b'DDS ' or struct.unpack_from('<I',data,4)[0]!=124:
        raise ValueError('Not a complete DDS header')
    height,width=struct.unpack_from('<II',data,12)
    mips=struct.unpack_from('<I',data,28)[0] or 1
    fourcc=data[84:88].decode('ascii',errors='replace')
    if not width or not height or max(width,height)>16384 or mips>max(width,height).bit_length():
        raise ValueError('Invalid DDS dimensions/mip count')
    if fourcc not in ('DXT1','DXT2','DXT3','DXT4','DXT5'):
        raise ValueError('Audit supports explicit BC1/2/3 DDS, not guessed formats')
    caps2=struct.unpack_from('<I',data,112)[0]
    if caps2 & 0x200000:raise ValueError('Volume DDS is outside this audit')
    faces=(caps2 & 0xfc00).bit_count() if caps2 & 0x200 else 1
    if not faces:raise ValueError('Cubemap DDS lacks face flags')
    block_bytes=8 if fourcc=='DXT1' else 16
    payload=sum(((max(1,width>>i)+3)//4)*((max(1,height>>i)+3)//4)*block_bytes
                for i in range(mips))*faces
    if 128+payload>len(data):raise ValueError('Truncated DDS mip/face chain')
    return dict(width=width,height=height,mips=mips,faces=faces,fourcc=fourcc,
                payload_bytes=payload,dds_bytes=128+payload)


def astc_chain_bytes(info,block):
    w,h=map(int,block.split('x'))
    return sum(((max(1,info['width']>>i)+w-1)//w)*
               ((max(1,info['height']>>i)+h-1)//h)*16
               for i in range(info['mips']))*info['faces']


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dds',type=Path,required=True)
    parser.add_argument('--encoder',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--blocks',nargs='+',default=['4x4','6x6','8x8'])
    parser.add_argument('--quality',choices=['-fast','-medium','-thorough'],default='-medium')
    parser.add_argument('--role',choices=['unknown','albedo','normal','mask','ui','lut'],default='unknown')
    args=parser.parse_args()
    allowed={'4x4','5x4','5x5','6x5','6x6','8x5','8x6','8x8','10x5','10x6','10x8','10x10','12x10','12x12'}
    if any(b not in allowed for b in args.blocks):parser.error('Invalid ASTC footprint')
    data=args.dds.read_bytes();info=dds_info(data)
    if info['width']*info['height']>4096*4096:parser.error('Select a bounded <=4096x4096 audit image')
    args.output.mkdir(parents=True,exist_ok=True)
    reference=Image.open(io.BytesIO(data[:info['dds_bytes']])).convert('RGBA')
    png=args.output/'reference.png';reference.save(png)
    result=dict(source=str(args.dds.resolve()),source_sha256=hashlib.sha256(data[:info['dds_bytes']]).hexdigest(),
                dds=info,role=args.role,encoder=str(args.encoder.resolve()),
                encoder_sha256=hashlib.sha256(args.encoder.read_bytes()).hexdigest(),
                profile='LDR linear; sampler sRGB role is not inferred',
                scope='quality measures only first face base mip; chain sizes are calculated, not encoded',
                deployed=False,rows=[])
    for block in args.blocks:
        encoded=args.output/(block+'.astc');decoded=args.output/(block+'.png')
        command=[str(args.encoder.resolve()),'-cl',str(png.resolve()),str(encoded.resolve()),block,args.quality,'-j','1']
        start=time.monotonic()
        c=subprocess.run(command,capture_output=True,text=True,check=True)
        subprocess.run([str(args.encoder.resolve()),'-dl',str(encoded.resolve()),str(decoded.resolve())],
                       capture_output=True,text=True,check=True)
        image=Image.open(decoded).convert('RGBA');diff=ImageChops.difference(reference,image)
        sums=ImageStat.Stat(diff).sum2;pixels=reference.width*reference.height
        mse=sum(sums[:3])/(3*pixels);alpha_mse=sums[3]/pixels
        row=dict(block=block,base_payload_bytes=encoded.stat().st_size-16,
                 calculated_full_chain_bytes=astc_chain_bytes(info,block),
                 chain_size_ratio=astc_chain_bytes(info,block)/info['payload_bytes'],
                 rgb_psnr_db=10*math.log10(255*255/mse) if mse else None,
                 rgb_max_error=max(x[1] for x in diff.getextrema()[:3]),
                 alpha_rmse=math.sqrt(alpha_mse),alpha_max_error=diff.getextrema()[3][1],
                 encode_and_decode_seconds=time.monotonic()-start,
                 astc_sha256=hashlib.sha256(encoded.read_bytes()).hexdigest())
        result['rows'].append(row);(args.output/'report.json').write_text(json.dumps(result,indent=2)+'\n')
        (args.output/(block+'.encoder.log')).write_text(c.stdout+c.stderr)
        print(json.dumps(row),flush=True)


if __name__=='__main__':main()
