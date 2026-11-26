"""Find the register save/restore helpers XenonRecomp needs, in a DECRYPTED,
DECOMPRESSED image (e.g. `XexTool -b default.bin default.xex`, or the image XenonRecomp dumps).
Patterns are the ones documented in the XenonRecomp README; double-check each hit in a disassembler.
Usage: python find_recomp_addrs.py default.bin [base=0x82000000]"""
import sys
img=open(sys.argv[1],'rb').read(); base=int(sys.argv[2],16) if len(sys.argv)>2 else 0x82000000
pats={'restgprlr_14':'e9c1ff68','savegprlr_14':'f9c1ff68','restfpr_14':'c9ccff70','savefpr_14':'d9ccff70',
      'restvmx_14':'3960fee07dcb60ce','savevmx_14':'3960fee07dcb61ce','restvmx_64':'3960fc00100b60cb','savevmx_64':'3960fc00100b61cb'}
for k,h in pats.items():
    b=bytes.fromhex(h); hits=[]; i=img.find(b)
    while i!=-1 and len(hits)<4:
        if i%4==0: hits.append(hex(base+i))
        i=img.find(b,i+4)
    print(f"{k}_address = {hits[0] if hits else '??'}   # all hits: {hits}")
print("# setjmp/longjmp: locate via references from the CRT (search for _setjmp/longjmp usage in IDA/Ghidra with the XEX loader).")
