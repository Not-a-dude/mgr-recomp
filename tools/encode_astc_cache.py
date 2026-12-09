#!/usr/bin/env python3
"""Offline encoder for private MGRTEX01 snapshots; never change game archives.

Inventory is read-only except previews/output metadata. Encoding requires an
explicit per-content selection JSON: {sha256: {block: '8x8', perceptual: false}}.
All existing mip levels and cube faces are encoded; no mip regeneration.
"""
import argparse
import hashlib
import io
import json
from pathlib import Path
from private_outputs import require_private_output
import struct
import subprocess
import time
from PIL import Image, ImageDraw

BLOCKS={'4x4','5x4','5x5','6x5','6x6','8x5','8x6','8x8','10x5','10x6','10x8','10x10','12x10','12x12'}
FORMATS={0x31545844:b'DXT1',0x33545844:b'DXT3',0x35545844:b'DXT5'}

def source(data):
    if len(data)<32 or data[:8]!=b'MGRTEX01':raise ValueError('Invalid texture snapshot')
    w,h,mips,faces,fmt,n=struct.unpack_from('<6I',data,8)
    if not 0<w<=16384 or not 0<h<=16384 or not 0<mips<=max(w,h).bit_length() or faces not in (1,6) or fmt not in FORMATS or n!=len(data)-32:raise ValueError('Invalid texture metadata')
    offset=32;levels=[]
    for face in range(faces):
        for mip in range(mips):
            mw,mh=max(1,w>>mip),max(1,h>>mip);size=((mw+3)//4)*((mh+3)//4)*(8 if fmt==0x31545844 else 16)
            if offset+size>len(data):raise ValueError('Truncated mip chain')
            levels.append((face,mip,mw,mh,data[offset:offset+size]));offset+=size
    if offset!=len(data):raise ValueError('Trailing texture data')
    return (w,h,mips,faces,fmt),levels

def decode(w,h,fmt,payload):
    header=bytearray(128);header[:4]=b'DDS ';struct.pack_into('<7I',header,4,124,0x81007,h,w,len(payload),0,1)
    struct.pack_into('<II4s',header,76,32,4,FORMATS[fmt]);struct.pack_into('<I',header,108,0x1000)
    return Image.open(io.BytesIO(header+payload)).convert('RGBA')

def encode(data,job,encoder,work):
    meta,levels=source(data);w,h,mips,faces,fmt=meta;block=job['block']
    if block not in BLOCKS:raise ValueError('Invalid ASTC block')
    # Hold sampled component layout and both UNORM/sRGB view compatibility.
    # Input bytes are unchanged; linear profile is intentional for D3D UNORM.
    opts=['-perceptual'] if job.get('perceptual',False) else []
    if job.get('alpha_weight') is not None:
        weight=float(job['alpha_weight'])
        if not 0<weight<=100:raise ValueError('Invalid alpha weight')
        opts+=['-cw','1','1','1',str(weight)]
    bx,by=map(int,block.split('x'));chain=bytearray();commands=[]
    for face,mip,mw,mh,payload in levels:
        png=work/f'{face}-{mip}.png';astc=work/f'{face}-{mip}.astc';decode(mw,mh,fmt,payload).save(png)
        cmd=[str(encoder),'-cl',str(png),str(astc),block,'-exhaustive','-j','2']+opts
        result=subprocess.run(cmd,capture_output=True,text=True,check=True);commands.append(cmd)
        (work/f'{face}-{mip}.log').write_text(result.stdout+result.stderr)
        encoded=astc.read_bytes();expected=((mw+bx-1)//bx)*((mh+by-1)//by)*16
        if len(encoded)!=16+expected or encoded[:4]!=bytes.fromhex('13aba15c') or encoded[4:7]!=bytes([bx,by,1]) or int.from_bytes(encoded[7:10],'little')!=mw or int.from_bytes(encoded[10:13],'little')!=mh or encoded[13:16]!=b'\1\0\0':raise ValueError('Invalid encoder output')
        chain.extend(encoded[16:])
    # Profile 0 = LDR with unchanged channel order; headers always little endian.
    header=b'MGRASTC1'+struct.pack('<9I',*meta,bx,by,0,len(chain))+hashlib.sha256(chain).digest()
    return header+chain,commands

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--sources',type=Path,required=True);p.add_argument('--output',type=Path,required=True);p.add_argument('--selection',type=Path);p.add_argument('--encoder',type=Path)
    args=p.parse_args();require_private_output(args.output);args.output.mkdir(parents=True,exist_ok=True);rows=[];selection=json.loads(args.selection.read_text()) if args.selection else {}
    if selection and not args.encoder:p.error('--encoder required for selected jobs')
    for path in sorted(args.sources.glob('*.src')):
        data=path.read_bytes();key=hashlib.sha256(data).hexdigest()
        if key!=path.stem:raise ValueError('Source name digest mismatch: '+str(path))
        meta,levels=source(data);w,h,mips,faces,fmt=meta;im=decode(w,h,fmt,levels[0][4]);preview=args.output/(key+'.png');im.thumbnail((192,192));im.save(preview)
        row=dict(key=key,width=w,height=h,mips=mips,faces=faces,format=FORMATS[fmt].decode(),bytes=len(data)-32,alpha=decode(w,h,fmt,levels[0][4]).getextrema()[3]);rows.append(row)
        if key in selection:
            work=args.output/(key+'-work');work.mkdir(exist_ok=True);start=time.monotonic()
            dest=args.output/(key+'.astcpack');receipt=args.output/(key+'.job.json')
            job=dict(settings=selection[key],encoder_sha256=hashlib.sha256(args.encoder.read_bytes()).hexdigest(),quality='exhaustive',tool_version=1)
            reused=False
            if dest.exists() and receipt.exists() and json.loads(receipt.read_text())==job:
                packed=dest.read_bytes()
                if len(packed)>=76 and packed[:8]==b'MGRASTC1' and struct.unpack_from('<I',packed,40)[0]==len(packed)-76 and hashlib.sha256(packed[76:]).digest()==packed[44:76]:reused=True
            if reused:commands=[]
            else:
                packed,commands=encode(data,selection[key],args.encoder.resolve(),work)
                tmp=dest.with_suffix('.tmp');tmp.write_bytes(packed);tmp.replace(dest);receipt.write_text(json.dumps(job,indent=2))
            row.update(astc_bytes=len(packed)-76,seconds=time.monotonic()-start,settings=selection[key],commands=commands,reused=reused,cache_sha256=hashlib.sha256(packed).hexdigest());print(key,row['bytes'],row['astc_bytes'],'reused' if reused else 'encoded',flush=True)
        (args.output/'inventory.json').write_text(json.dumps(rows,indent=2)+'\n')
    missing=set(selection)-{r['key'] for r in rows}
    if missing:raise ValueError('Selected snapshots absent: '+','.join(sorted(missing)))
    for start in range(0,len(rows),60):
        part=rows[start:start+60];sheet=Image.new('RGB',(1000,((len(part)+4)//5)*225),(45,45,45));d=ImageDraw.Draw(sheet)
        for i,r in enumerate(part):
            x=i%5*200;y=i//5*225;im=Image.open(args.output/(r['key']+'.png')).convert('RGBA');sheet.paste(im,(x,y),im)
            d.text((x,y+193),f'{start+i} {r["key"][:12]} {r["format"]}',fill='white');d.text((x,y+207),f'{r["width"]}x{r["height"]} A:{r["alpha"]}',fill='white')
        sheet.save(args.output/f'sheet-{start//60:02d}.jpg')
    print('inventoried',len(rows),'encoded',len(selection))
if __name__=='__main__':main()
