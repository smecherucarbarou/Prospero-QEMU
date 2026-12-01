from pathlib import Path
import struct
import tempfile
import unittest
from ps5lab.exfat_reader import ExfatReader,rotate_checksum
from ps5lab.firmware import FirmwareFormatError
from ps5lab.firmware_components import SafeOutput,extract_nested,inspect_component


def filesystem(fragmented=False,name='hello.bin'):
    sector=512;heap=25;payload=b'A'*400 if not fragmented else b'A'*512+b'B'*200
    last=4 if not fragmented else 6
    data=bytearray((heap+last-1)*sector)
    h=bytearray(512);h[:11]=b'\xeb\x76\x90EXFAT   '
    struct.pack_into('<QQ6IHHBBBBB',h,64,0,64,24,1,heap,16,3,123,0x100,0,9,0,1,128,255)
    h[510:512]=b'\x55\xaa';data[:512]=h
    checksum=rotate_checksum(data[:11*sector],32,(106,107,112))
    data[11*sector:12*sector]=struct.pack('<I',checksum)*(sector//4)
    data[12*sector:24*sector]=data[:12*sector]
    for cluster,next_cluster in ((2,0xffffffff),(3,0xffffffff),(4,6 if fragmented else 0xffffffff),(6,0xffffffff)):
        struct.pack_into('<I',data,24*sector+cluster*4,next_cluster)
    allocated=(2,3,4,6) if fragmented else (2,3,4)
    for c in allocated:data[heap*sector+(c-2)//8]|=1<<((c-2)%8)
    directory=bytearray(512);directory[0]=0x81
    struct.pack_into('<I',directory,20,2);struct.pack_into('<Q',directory,24,2)
    primary=bytearray(32);primary[0]=0x85;primary[1]=2;struct.pack_into('<H',primary,4,0x20)
    stream=bytearray(32);stream[0]=0xc0;stream[1]=1 if fragmented else 3;stream[3]=len(name)
    struct.pack_into('<Q',stream,8,len(payload));struct.pack_into('<I',stream,20,4);struct.pack_into('<Q',stream,24,len(payload))
    filename=bytearray(32);filename[0]=0xc1;filename[2:2+len(name)*2]=name.encode('utf-16le')
    entry=primary+stream+filename;struct.pack_into('<H',entry,2,rotate_checksum(entry,16,(2,3)))
    directory[32:128]=entry;data[(heap+1)*sector:(heap+2)*sector]=directory
    data[(heap+2)*sector:(heap+2)*sector+min(512,len(payload))]=payload[:512]
    if fragmented:data[(heap+4)*sector:(heap+4)*sector+len(payload)-512]=payload[512:]
    return data,payload


class ExfatReaderTests(unittest.TestCase):
    def setUp(self):self.temp=tempfile.TemporaryDirectory();self.root=Path(self.temp.name)
    def tearDown(self):self.temp.cleanup()
    def write(self,data):
        p=self.root/'volume';p.write_bytes(data);return p

    def test_trimmed_free_tail_and_fragmented_allocated_bytes_are_preserved(self):
        for fragmented in (False,True):
            data,expected=filesystem(fragmented);reader=ExfatReader(self.write(data));files=reader.files()
            self.assertTrue(reader.metadata['unrepresented_tail'])
            self.assertEqual(reader.metadata['allocated_clusters_outside_image'],[])
            self.assertEqual(b''.join(reader.read_extents(files[0]['extents'],files[0]['bytes'])),expected)
            self.assertEqual(len(files[0]['extents']),2 if fragmented else 1)

    def test_boot_checksum_corruption_rejected(self):
        data,_=filesystem();data[120]^=1
        with self.assertRaisesRegex(FirmwareFormatError,'boot checksum'):ExfatReader(self.write(data))

    def test_bitmap_cannot_claim_an_absent_tail_cluster(self):
        data,_=filesystem();data[25*512+1]|=0x80
        with self.assertRaisesRegex(FirmwareFormatError,'absent'):ExfatReader(self.write(data))

    def test_directory_entry_checksum_corruption_rejected(self):
        data,_=filesystem();data[26*512+32+4]^=1;reader=ExfatReader(self.write(data))
        with self.assertRaisesRegex(FirmwareFormatError,'entry checksum'):reader.files()

    def test_cyclic_fat_chain_and_unsafe_names_rejected(self):
        data,_=filesystem(True);struct.pack_into('<I',data,24*512+6*4,4);reader=ExfatReader(self.write(data))
        with self.assertRaisesRegex(FirmwareFormatError,'Cyclic'):reader.files()
        data,_=filesystem(name='../x');reader=ExfatReader(self.write(data))
        with self.assertRaisesRegex(FirmwareFormatError,'Unsafe'):reader.files()

    def test_nested_extraction_records_real_extents_without_mounting(self):
        data,payload=filesystem(True);root=self.root/'out';root.mkdir();p=root/'image';p.write_bytes(data)
        record=dict(path='image',bytes=len(data),analysis=inspect_component(p));records=[record]
        extract_nested(SafeOutput(root),record,records)
        self.assertEqual((root/records[1]['path']).read_bytes(),payload)
        self.assertTrue(records[1]['entry_set_checksum_verified'])
        self.assertEqual(p.read_bytes(),data)
