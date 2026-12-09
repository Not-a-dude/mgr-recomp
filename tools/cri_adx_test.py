#!/usr/bin/env python3
"""Invented ADX/USM tests and bounded local FFmpeg PCM oracle; no game/device."""
import argparse
import collections
import ctypes
import hashlib
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from cri_usm import chunks, adx_prefix

ROOT=Path(__file__).resolve().parents[1]
class State(ctypes.Structure):
    _fields_=[('channels',ctypes.c_uint32),('sample_rate',ctypes.c_uint32),
              ('total_frames',ctypes.c_uint32),('header_size',ctypes.c_uint32),
              ('decoded_frames',ctypes.c_uint64),('history',(ctypes.c_int32*2)*6)]

def header(channels=1,frames=32,version=4):
    data=bytearray(32)
    struct.pack_into('>HHBBBBIIHBB',data,0,0x8000,28,3,18,4,channels,48000,frames,500,version,0)
    data[-6:]=b'(c)CRI'
    return bytes(data)

def usm_chunk(payload,tag=b'@SFA',channel=0,kind=0,padding=0):
    data=bytearray(32);data[:4]=tag
    struct.pack_into('>IHH',data,4,24+len(payload)+padding,24,padding)
    data[12]=channel;data[15]=kind
    struct.pack_into('>II',data,16,300,3000)
    return bytes(data)+payload+b'\0'*padding

class Decoder:
    def __init__(self,path):
        self.lib=ctypes.CDLL(str(path))
        self.lib.mgr_adx_open.argtypes=[ctypes.POINTER(State),ctypes.c_void_p,ctypes.c_size_t]
        self.lib.mgr_adx_decode.argtypes=[ctypes.POINTER(State),ctypes.c_void_p,ctypes.c_size_t,ctypes.c_void_p,ctypes.c_size_t,ctypes.POINTER(ctypes.c_size_t)]
    def open(self,data):
        state=State();status=self.lib.mgr_adx_open(ctypes.byref(state),data,len(data))
        return status,state
    def decode(self,state,data,capacity=None):
        capacity=capacity if capacity is not None else len(data)//18*32
        output=(ctypes.c_int16*max(1,capacity))(*([12345]*max(1,capacity)))
        frames=ctypes.c_size_t(999)
        status=self.lib.mgr_adx_decode(ctypes.byref(state),data,len(data),output,capacity,ctypes.byref(frames))
        return status,frames.value,bytes(output),list(output)

class Tests(unittest.TestCase):
    decoder=None
    def test_literal_predictor_nibbles_and_floor(self):
        status,state=self.decoder.open(header());self.assertEqual(status,0)
        # First two residuals +1/-1; then zero. Exact integer predictor floor.
        status,frames,raw,samples=self.decoder.decode(state,b'\0\x10\x1f'+b'\0'*15)
        self.assertEqual((status,frames),(0,32));self.assertEqual(samples[:4],[16,12,8,4])
        status,state=self.decoder.open(header())
        _,_,_,samples=self.decoder.decode(state,b'\0\1\xf0'+b'\0'*15)
        self.assertEqual(samples[:3],[-1,-2,-3])
    def test_clipping_and_zero_scale(self):
        _,state=self.decoder.open(header(frames=64))
        _,_,_,samples=self.decoder.decode(state,b'\x7f\xff'+b'\x77'*16)
        self.assertTrue(all(v==32767 for v in samples))
        _,state=self.decoder.open(header())
        _,_,_,samples=self.decoder.decode(state,b'\0\0'+b'\xff'*16)
        self.assertEqual(set(samples),{0})
    def test_channel_interleaving_and_split_calls(self):
        _,state=self.decoder.open(header(channels=2,frames=64));_,other=self.decoder.open(header(channels=2,frames=64))
        group=b'\0\1\x10'+b'\0'*15 + b'\0\2\xf0'+b'\0'*15
        status,frames,raw,samples=self.decoder.decode(state,group*2)
        self.assertEqual((status,frames),(0,64));self.assertEqual(samples[:4],[1,-2,1,-4])
        a=self.decoder.decode(other,group)[2];b=self.decoder.decode(other,group)[2]
        self.assertEqual(raw,a+b);self.assertEqual(bytes(state),bytes(other))
    def test_tail_trim_and_end_marker(self):
        _,state=self.decoder.open(header(frames=1))
        status,frames,_,samples=self.decoder.decode(state,b'\0\1'+b'\x11'*16)
        self.assertEqual((status,frames,samples[0]),(0,1,1));self.assertEqual(samples[1],12345)
        before=bytes(state);status,frames,_,_=self.decoder.decode(state,b'\x80\x01\0\0')
        self.assertEqual((status,frames),(1,0));self.assertEqual(bytes(state),before)
    def test_invalid_header_and_unsupported_profile(self):
        for data,expected in [(b'',-3),(b'\0'*32,-1),(header()[:-1],-3)]:
            self.assertEqual(self.decoder.open(data)[0],expected)
        for offset,value in [(4,4),(5,17),(6,8),(18,5),(19,8)]:
            data=bytearray(header());data[offset]=value
            self.assertEqual(self.decoder.open(bytes(data))[0],-2)
        for channels in (0,7):self.assertEqual(self.decoder.open(header(channels=channels))[0],-1)
        data=bytearray(header());struct.pack_into('>I',data,8,44100)
        self.assertEqual(self.decoder.open(bytes(data))[0],-2)
    def test_invalid_block_no_partial_commit(self):
        _,state=self.decoder.open(header(channels=2,frames=64));before=bytes(state)
        for data,capacity,status in [(b'\0'*35,128,-3),(b'\0'*36,1,-4),
                                     (b'\0'*18+b'\x80\0'+b'\0'*16,128,-5),
                                     (b'\0'*(36*2049),2049*64,-2)]:
            actual,frames,_,samples=self.decoder.decode(state,data,capacity)
            self.assertEqual((actual,frames),(status,0));self.assertEqual(bytes(state),before)
            self.assertEqual(set(samples),{12345})
    def test_usm_chunk_bounds_and_fields(self):
        c=list(chunks(io.BytesIO(usm_chunk(b'abcd',channel=3,padding=7))))
        self.assertEqual((c[0].channel,c[0].timestamp,c[0].timebase,c[0].payload_size),(3,300,3000,4))
        for data in [b'\0'*31,usm_chunk(b'abc')[:-1]]:
            with self.assertRaises(ValueError):list(chunks(io.BytesIO(data)))
        bad=bytearray(usm_chunk(b'abc'));struct.pack_into('>H',bad,10,0xffff)
        with self.assertRaises(ValueError):list(chunks(io.BytesIO(bad)))
    def test_usm_audio_channel_filter_and_header(self):
        with tempfile.TemporaryDirectory() as temp:
            p=Path(temp)/'synthetic.usm';payload=header()+b'\0'*18
            p.write_bytes(usm_chunk(b'metadata',kind=1)+usm_chunk(payload,channel=1)+usm_chunk(payload,channel=0))
            data,receipts=adx_prefix(p,channel=0,groups=1)
            self.assertEqual(data,payload);self.assertEqual(len(receipts),1)
            with self.assertRaises(ValueError):adx_prefix(p,channel=2,groups=1)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,default=ROOT/'analysis/cri-native-20261129')
    parser.add_argument('--game-data',type=Path,default=ROOT/'METAL GEAR RISING REVENGEANCE/GameData')
    parser.add_argument('--real-compare',action='store_true')
    args=parser.parse_args();args.output.mkdir(parents=True,exist_ok=True)
    library=args.output/'libmgr_cri_adx.so'
    command=['cc','-std=c99','-O2','-Wall','-Wextra','-Werror','-fPIC','-shared',str(ROOT/'runtime/cri/adx.c'),'-o',str(library)]
    subprocess.run(command,check=True);Tests.decoder=Decoder(library)
    result=unittest.TextTestRunner(verbosity=2).run(unittest.defaultTestLoader.loadTestsFromTestCase(Tests))
    if not result.wasSuccessful():raise SystemExit(1)
    report={'synthetic_tests':result.testsRun,'synthetic_failures':len(result.failures)+len(result.errors),'build_command':command,'real_cases':[],
            'source_hashes':{str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in [ROOT/'runtime/cri/adx.c',ROOT/'runtime/cri/adx.h',Path(__file__),ROOT/'tools/cri_usm.py']}}
    if args.real_compare:
        for name in ['movie/ev0030.usm','movie/ev0040.usm','movie/evd000.usm','movie/_dummyEvent.usm']:
            source=args.game_data/name
            for channel in ((0,) if '_dummyEvent' in name else (0,1)):
                data,receipts=adx_prefix(source,channel=channel,groups=100)
                label=Path(name).stem+f'-ch{channel}'
                adx=args.output/(label+'.adx');adx.write_bytes(data)
                status,state=Tests.decoder.open(data)
                if status:raise RuntimeError(f'{label} header rejected {status}')
                status,frames,raw,_=Tests.decoder.decode(state,data[state.header_size:])
                if status:raise RuntimeError(f'{label} decode failed {status}')
                raw=raw[:frames*state.channels*2]
                reference=subprocess.run(['ffmpeg','-v','error','-threads','1','-i',str(adx),'-map','0:a:0','-c:a','pcm_s16le','-f','s16le','-'],capture_output=True,check=True)
                direct=None if '_dummyEvent' in name else subprocess.run(['ffmpeg','-v','error','-threads','1','-i',str(source),
                                       '-map',f'0:a:{channel}','-t',f'{frames/state.sample_rate:.12f}',
                                       '-af',f'atrim=end_sample={frames}',
                                       '-c:a','pcm_s16le','-f','s16le','-'],capture_output=True,check=True)
                # C output is native endian. Normalize oracle for host byte order.
                if os.sys.byteorder!='little':raw=struct.pack('<'+'h'*(len(raw)//2),*struct.unpack('='+ 'h'*(len(raw)//2),raw))
                case={'source':str(source),'stream_channel':channel,'source_prefix_sha256':hashlib.sha256(data).hexdigest(),'groups':100,
                      'channels':state.channels,'frames':frames,'rate':state.sample_rate,'native_pcm_bytes':len(raw),'ffmpeg_pcm_bytes':len(reference.stdout),
                      'native_pcm_sha256':hashlib.sha256(raw).hexdigest(),'ffmpeg_pcm_sha256':hashlib.sha256(reference.stdout).hexdigest(),
                      'bit_identical':raw==reference.stdout,
                      'original_usm_pcm_bytes':len(direct.stdout) if direct else None,
                      'original_usm_pcm_sha256':hashlib.sha256(direct.stdout).hexdigest() if direct else None,
                      'original_usm_pcm_bit_identical':raw==direct.stdout if direct else None,
                      'original_usm_reference_limitation':None if direct else 'Legacy USM metadata omits audio_codec; FFmpeg USM demuxer reports unknown audio, so compare original ADX packets after bounded extraction.',
                      'ffmpeg_stderr':reference.stderr.decode(),'usm_chunks':receipts}
                report['real_cases'].append(case)
                if not case['bit_identical'] or (direct and not case['original_usm_pcm_bit_identical']):raise RuntimeError('PCM differs '+label)
    (args.output/'adx-verification.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps({'tests':result.testsRun,'real_cases':len(report['real_cases']),'all_bit_identical':all(x['bit_identical'] for x in report['real_cases'])}))
if __name__=='__main__':main()
