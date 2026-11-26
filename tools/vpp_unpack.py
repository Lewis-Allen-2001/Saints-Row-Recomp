"""Unpack Saints Row (Xbox 360) .vpp_xbox2 packfiles (VPP v3, big-endian).
Usage: python vpp_unpack.py <file.vpp_xbox2> <out_dir>"""
import struct, sys, os, zlib
p,out=sys.argv[1],sys.argv[2]
d=open(p,'rb').read()
magic,ver=struct.unpack('>II',d[:8]); assert magic==0x51890ACE and ver==3,(hex(magic),ver)
al=lambda x:(x+0x7FF)&~0x7FF
n,fsize,dsize,nsize,datasize,csize=struct.unpack('>IIIIII',d[0x154:0x16C])
diro=0x800; namo=al(diro+dsize); data=al(namo+nsize)
names=d[namo:namo+nsize]; compressed=csize!=0xFFFFFFFF
def inflate(b,want):
    # streams are sync-flushed without a final block, so feed exactly the stored bytes and stop
    return zlib.decompressobj().decompress(b)[:want]
cpos=data
os.makedirs(out,exist_ok=True); bad=0
for i in range(n):
    no,_,off,h,sz,cs,_=struct.unpack('>7I',d[diro+i*28:diro+i*28+28])
    name=names[no:names.index(b'\0',no)].decode('latin1')
    name=os.path.basename(name.replace('\\','/'))
    if compressed:
        try: chunk=inflate(d[cpos:cpos+cs],sz)
        except Exception: chunk=b''
        if len(chunk)!=sz: bad+=1
        cpos=al(cpos+cs)
    else: chunk=d[data+off:data+off+sz]
    open(os.path.join(out,name),'wb').write(chunk)
print(f"{os.path.basename(p)}: {n} files{' (compressed pack)' if compressed else ''}{f', {bad} not decompressed' if bad else ''}")
