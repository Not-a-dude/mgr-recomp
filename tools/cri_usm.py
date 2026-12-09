#!/usr/bin/env python3
"""Bounded offline USM chunk inspection/ADX prefix extraction. No game/device."""
import dataclasses
import struct
from pathlib import Path

@dataclasses.dataclass(frozen=True)
class Chunk:
    offset: int
    size: int
    tag: bytes
    channel: int
    kind: int
    timestamp: int
    timebase: int
    payload_offset: int
    payload_size: int


def chunks(file, max_chunk=64*1024*1024, max_chunks=1000000):
    file.seek(0,2);size=file.tell();offset=0;count=0
    while offset<size:
        if count>=max_chunks:raise ValueError('USM chunk count exceeds bound')
        file.seek(offset);header=file.read(32)
        if len(header)!=32:raise ValueError('Truncated USM chunk header')
        extent=struct.unpack_from('>I',header,4)[0]+8
        payload_start=8+struct.unpack_from('>H',header,8)[0]
        padding=struct.unpack_from('>H',header,10)[0]
        if not 32<=extent<=max_chunk or extent>size-offset:
            raise ValueError('USM chunk extent outside file/bound')
        if payload_start<32 or payload_start>extent or padding>extent-payload_start:
            raise ValueError('USM data offset/padding outside chunk')
        yield Chunk(offset,extent,header[:4],header[12],header[15],
                    struct.unpack_from('>I',header,16)[0],
                    struct.unpack_from('>I',header,20)[0],
                    offset+payload_start,extent-payload_start-padding)
        offset+=extent;count+=1


def adx_prefix(path, channel=0, groups=32, scan_limit=16*1024*1024):
    """Return original ADX header plus complete first groups; never re-encode.

    USM timestamps remain in the receipt; this is not a playback clock/seek API.
    Only explicit @SFA type0 chunks of the requested channel are consumed.
    """
    if channel<0 or channel>255 or not 1<=groups<=2048:raise ValueError('Extraction bound')
    output=bytearray();receipt=[];needed=None
    with Path(path).open('rb') as file:
        for chunk in chunks(file):
            if chunk.offset>scan_limit:raise ValueError('ADX prefix not found within scan bound')
            if chunk.tag!=b'@SFA' or chunk.channel!=channel or chunk.kind!=0:continue
            if chunk.payload_size>1024*1024:raise ValueError('Audio payload exceeds prefix bound')
            file.seek(chunk.payload_offset);payload=file.read(chunk.payload_size)
            if len(payload)!=chunk.payload_size:raise ValueError('Truncated audio payload')
            if needed is None:
                if len(payload)<20 or payload[:2]!=b'\x80\0':raise ValueError('First audio packet lacks ADX header')
                header=struct.unpack_from('>H',payload,2)[0]+4
                channels=payload[7]
                if header>len(payload) or not 1<=channels<=6:raise ValueError('Unsupported split ADX header/channel count')
                needed=header+groups*18*channels
            output.extend(payload[:needed-len(output)])
            receipt.append(dataclasses.asdict(chunk)|{'tag':chunk.tag.decode('ascii')})
            if len(output)==needed:return bytes(output),receipt
    raise ValueError('Insufficient complete ADX groups')
