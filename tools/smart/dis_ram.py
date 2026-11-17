import struct,sys
sys.path.insert(0,'tama-smart/tools')
import unsp_dis as D
r=open('tama-smart/core/ram.bin','rb').read(); w=struct.unpack('<%dH'%(len(r)//2),r)
i=int(sys.argv[1],16); n=int(sys.argv[2])
for _ in range(n):
    ln,t=D.dis(w[i:i+3],i); print('%06x  %-14s %s'%(i,' '.join('%04x'%x for x in w[i:i+ln]),t)); i+=ln
