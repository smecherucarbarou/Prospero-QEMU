"""Serialized gaps remain absent even when adjacent file bytes exist."""
import unittest
from ps5lab.capture_projection import CaptureProjection
from ps5lab.early_paging import CaptureMissing


def regions():
    return [dict(physical=0x1000,offset=0,size=4,evidence='first anchor'),
            dict(physical=0x2000,offset=4,size=4,evidence='second anchor')]


class CaptureProjectionTests(unittest.TestCase):
    def test_projection_and_exact_bounds(self):
        p=CaptureProjection(b'ABCDEFGH',regions())
        self.assertEqual(p.read(0x1001,3),b'BCD');self.assertEqual(p.read(0x2000,4),b'EFGH')
        self.assertEqual(p.offset(0x2002,2),6)

    def test_missing_gap_is_not_zero_or_adjacent_bytes(self):
        p=CaptureProjection(b'ABCDEFGH',regions())
        for address,size in ((0x1004,1),(0x1003,2),(0x9b000,4096)):
            with self.subTest(address=address),self.assertRaises(CaptureMissing):p.read(address,size)

    def test_physical_and_serialized_overlap_rejected(self):
        for key,value in (('physical',0x1002),('offset',2)):
            r=regions();r[1][key]=value
            with self.subTest(key=key),self.assertRaises(ValueError):CaptureProjection(b'ABCDEFGH',r)

    def test_invalid_projection_coordinates_rejected(self):
        for key,value in (('physical',-1),('offset',-1),('offset',6),('size',0),('size',True),('physical',1.0)):
            r=regions();r[1][key]=value
            with self.subTest(key=key,value=value),self.assertRaises(ValueError):CaptureProjection(b'ABCDEFGH',r)

    def test_evidence_is_required(self):
        r=regions();r[0]['evidence']=''
        with self.assertRaises(ValueError):CaptureProjection(b'ABCDEFGH',r)

    def test_caller_cannot_mutate_projection_metadata(self):
        r=regions();p=CaptureProjection(b'ABCDEFGH',r);r[0]['physical']=0
        self.assertEqual(p.read(0x1000,1),b'A')

    def test_invalid_reads_rejected(self):
        p=CaptureProjection(b'ABCDEFGH',regions())
        for address,size in ((-1,1),(True,1),(0x1000,True),(0x1000,0),(0x1000,1.0)):
            with self.subTest(address=address,size=size),self.assertRaises(ValueError):p.read(address,size)


if __name__=='__main__':unittest.main()
