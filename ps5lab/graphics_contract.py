"""Documented bochs-display transport and independently defined test glyphs."""
from dataclasses import dataclass
import struct
import zlib

MAGIC=b"P5GFX001"
MAILBOX_BYTES=64
FORMAT_BGRX8888_LE=1
BAR_COLORS=(0x000000,0xFFFFFF,0xFF0000,0x00FF00,0x0000FF,0xFFFF00,0x00FFFF,0xFF00FF)
GLYPHS={
" ":[0]*7,"A":[14,17,17,31,17,17,17],"B":[30,17,17,30,17,17,30],
"C":[14,17,16,16,16,17,14],"D":[30,17,17,17,17,17,30],"E":[31,16,16,30,16,16,31],
"F":[31,16,16,30,16,16,16],"G":[14,17,16,23,17,17,15],"H":[17,17,17,31,17,17,17],
"I":[31,4,4,4,4,4,31],"J":[7,2,2,2,18,18,12],"K":[17,18,20,24,20,18,17],
"L":[16,16,16,16,16,16,31],"M":[17,27,21,21,17,17,17],"N":[17,25,21,19,17,17,17],
"O":[14,17,17,17,17,17,14],"P":[30,17,17,30,16,16,16],"Q":[14,17,17,17,21,18,13],
"R":[30,17,17,30,20,18,17],"S":[15,16,16,14,1,1,30],"T":[31,4,4,4,4,4,4],
"U":[17,17,17,17,17,17,14],"V":[17,17,17,17,17,10,4],"W":[17,17,17,21,21,21,10],
"X":[17,17,10,4,10,17,17],"Y":[17,17,10,4,4,4,4],"Z":[31,1,2,4,8,16,31],
"0":[14,17,19,21,25,17,14],"1":[4,12,4,4,4,4,14],"2":[14,17,1,2,4,8,31],
"3":[30,1,1,14,1,1,30],"4":[2,6,10,18,31,2,2],"5":[31,16,16,30,1,1,30],
"6":[14,16,16,30,17,17,14],"7":[31,1,2,4,8,8,8],"8":[14,17,17,14,17,17,14],
"9":[14,17,17,15,1,1,14],"-":[0,0,0,31,0,0,0],"/":[1,2,2,4,8,8,16],
">":[16,8,4,2,4,8,16],".":[0,0,0,0,0,12,12],":":[0,12,12,0,12,12,0]}

@dataclass(frozen=True)
class GraphicsMode:
    width:int=640
    height:int=480
    virtual_width:int=656
    bpp:int=32
    def __post_init__(self):
        if any(type(v) is not int for v in (self.width,self.height,self.virtual_width,self.bpp)):
            raise ValueError("Graphics dimensions/format must be integers")
        if not 512<=self.width<=1600 or self.width%8 or not 384<=self.height<=1200:
            raise ValueError("Resolution outside bounded graphics test layout")
        if not self.width<=self.virtual_width<=self.width+256 or self.bpp!=32:
            raise ValueError("Only bounded little-endian BGRX8888 is supported")
        if self.frame_bytes>16*1024*1024:raise ValueError("Framebuffer exceeds device VRAM")
    @property
    def stride(self):return self.virtual_width*4
    @property
    def frame_bytes(self):return self.stride*self.height

def descriptor(data):
    if len(data)!=64 or data[:8]!=MAGIC:raise ValueError("Graphics mailbox magic/size mismatch")
    names=("version","sequence","ack","width","height","stride","format","framebuffer_phys",
           "mmio_phys","frame_bytes","pci_config_address","error","checksum","bpp")
    d=dict(zip(names,struct.unpack_from("<14I",data,8)))
    if d["version"]!=1:raise ValueError("Unknown graphics mailbox version")
    return d

def bgrx_to_rgb(raw,mode):
    if len(raw)!=mode.frame_bytes:raise ValueError("Framebuffer readback length differs from stride*height")
    result=bytearray()
    for y in range(mode.height):
        row=raw[y*mode.stride:y*mode.stride+mode.width*4]
        rgb=bytearray(mode.width*3);rgb[0::3]=row[2::4];rgb[1::3]=row[1::4];rgb[2::3]=row[0::4]
        result+=rgb
    return bytes(result)

def fnv1a(data):
    value=2166136261
    for byte in data:value=((value^byte)*16777619)&0xFFFFFFFF
    return value

def read_ppm(path):
    data=path.read_bytes();cursor=0;tokens=[]
    while len(tokens)<4:
        while cursor<len(data) and data[cursor] in b" \t\r\n":cursor+=1
        if cursor<len(data) and data[cursor]==35:
            end=data.find(b"\n",cursor)
            if end<0:raise ValueError("Truncated PPM comment")
            cursor=end+1;continue
        start=cursor
        while cursor<len(data) and data[cursor] not in b" \t\r\n":cursor+=1
        if cursor==start:raise ValueError("Truncated PPM header")
        tokens.append(data[start:cursor])
    if tokens[0]!=b"P6" or tokens[3]!=b"255" or cursor==len(data):raise ValueError("Unsupported PPM format")
    cursor+=2 if data[cursor:cursor+2]==b"\r\n" else 1
    width,height=int(tokens[1]),int(tokens[2]);pixels=data[cursor:]
    if not 1<=width<=4096 or not 1<=height<=4096 or len(pixels)!=width*height*3:raise ValueError("PPM pixel bounds mismatch")
    return width,height,pixels

def write_png(path,width,height,rgb):
    """Lossless PNG evidence from actual QMP RGB bytes, no imaging dependency."""
    if not 1<=width<=4096 or not 1<=height<=4096 or len(rgb)!=width*height*3:
        raise ValueError("PNG pixel bounds mismatch")
    def chunk(kind,data):
        return struct.pack(">I",len(data))+kind+data+struct.pack(">I",zlib.crc32(kind+data)&0xFFFFFFFF)
    rows=b"".join(b"\0"+rgb[y*width*3:(y+1)*width*3] for y in range(height))
    path.write_bytes(b"\x89PNG\r\n\x1a\n"+chunk(b"IHDR",struct.pack(">IIBBBBB",width,height,8,2,0,0,0))
                     +chunk(b"IDAT",zlib.compress(rows))+chunk(b"IEND",b""))
