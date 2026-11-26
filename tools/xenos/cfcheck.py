# Checks captured Xenos shaders (runtime\build\shaders) decode: control flow ends and stays in bounds.
# Usage: python tools\xenos\cfcheck.py runtime\build\shaders   (format reference: Xenia ucode.h, BSD licence)
import struct,glob,os,sys
NAMES={0:'nop',1:'exec',2:'exece',3:'cexec',4:'cexece',5:'cexecp',6:'cexecpe',7:'loop',8:'endloop',9:'call',10:'ret',11:'jmp',12:'alloc',13:'cexecpc',14:'cexecpce',15:'mark'}
ENDS={2,4,6,14}
def cfs(w):
    i=0
    while i+2 < len(w):
        a=w[i]|((w[i+1]&0xFFFF)<<32); b=(w[i+1]>>16)|(w[i+2]<<16)
        yield a; yield b; i+=3
ok=bad=0; ops={}
for f in sorted(glob.glob(sys.argv[1]+'/*.bin')):
    b=open(f,'rb').read(); w=struct.unpack('>%dI'%(len(b)//4),b); n=len(w)//3
    maxi=0; ended=False; cfcount=0
    for c in cfs(w):
        op=(c>>44)&0xF; ops[NAMES[op]]=ops.get(NAMES[op],0)+1; cfcount+=1
        if op in (1,2,3,4,5,6,13,14):
            addr=c&0xFFF; cnt=(c>>12)&7
            maxi=max(maxi,addr+cnt)
        if op in ENDS: ended=True; break
    good = ended and maxi*3 <= len(w)
    ok+=good; bad+= (not good)
    if not good: print('BAD',os.path.basename(f),'ended',ended,'maxinstr',maxi,'dwords',len(w))
print('valid',ok,'bad',bad); print('control-flow opcodes seen:',ops)
