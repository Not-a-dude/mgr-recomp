import hashlib
import struct
import unittest
from encode_astc_cache import source, decode

class SourceTests(unittest.TestCase):
    def fixture(self,faces=1):
        # 7x5, 3 mips, DXT5: 4 + 1 + 1 source blocks per face.
        block=bytes([255,255,0,0,0,0,0,0])+struct.pack('<HHI',65535,0,0)
        payload=block*6*faces
        return b'MGRTEX01'+struct.pack('<6I',7,5,3,faces,0x35545844,len(payload))+payload
    def test_cube_mips_and_decode(self):
        meta,levels=source(self.fixture(6));self.assertEqual(len(levels),18)
        self.assertEqual(levels[-1][:4],(5,2,1,1))
        self.assertEqual(decode(7,5,meta[-1],levels[0][-1]).getpixel((0,0)),(255,255,255,255))
    def test_rejects_truncation_and_trailing(self):
        for b in [self.fixture()[:-1],self.fixture()+b'\0']:
            with self.assertRaises(ValueError):source(b)
    def test_rejects_unsupported_and_impossible_mips(self):
        for at,value in [(16,15),(20,2),(24,21)]:
            b=bytearray(self.fixture());struct.pack_into('<I',b,at,value)
            with self.assertRaises(ValueError):source(b)
    def test_metadata_in_content_identity(self):
        b=self.fixture();c=bytearray(b);struct.pack_into('<I',c,8,6)
        self.assertNotEqual(hashlib.sha256(b).digest(),hashlib.sha256(c).digest())
if __name__=='__main__':unittest.main()
