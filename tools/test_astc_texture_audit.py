import struct
import unittest
from astc_texture_audit import dds_info,astc_chain_bytes

def dds(width,height,mips=1,fourcc=b'DXT1',caps2=0):
    b=bytearray(128);b[:4]=b'DDS ';struct.pack_into('<I',b,4,124)
    struct.pack_into('<II',b,12,height,width);struct.pack_into('<I',b,28,mips)
    b[84:88]=fourcc;struct.pack_into('<I',b,112,caps2)
    faces=(caps2&0xfc00).bit_count() if caps2&0x200 else 1
    n=sum(((max(1,width>>i)+3)//4)*((max(1,height>>i)+3)//4)*(8 if fourcc==b'DXT1' else 16) for i in range(mips))*faces
    return bytes(b)+bytes(n)

class DdsTests(unittest.TestCase):
    def test_npot_mips_and_tiny_tail_keep_block_rounding(self):
        info=dds_info(dds(7,5,3,b'DXT5'))
        self.assertEqual(info['payload_bytes'],96)
        self.assertEqual(astc_chain_bytes(info,'6x6'),64)
    def test_cube_faces_and_incomplete_data_are_explicit(self):
        data=dds(8,8,4,caps2=0xfe00);info=dds_info(data)
        self.assertEqual(info['faces'],6)
        self.assertEqual(astc_chain_bytes(info,'8x8'),384)
        with self.assertRaisesRegex(ValueError,'Truncated'):dds_info(data[:-1])
    def test_formats_and_invalid_dimensions_are_not_guessed(self):
        for data in [b'DDS ',dds(0,4),dds(4,4,4),dds(4,4,fourcc=b'ABCD')]:
            with self.assertRaises(ValueError):dds_info(data)

if __name__=='__main__':unittest.main()
