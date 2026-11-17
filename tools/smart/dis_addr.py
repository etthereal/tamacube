"""disassemble at a CPU word address: >= 0x9000 from the flash image (flash word = addr - 0x9000), below from the harness RAM dump (core/ram.bin)"""
import struct,sys
sys.path.insert(0,'tama-smart/tools')
import unsp_dis as D
fl=struct.unpack('<8388608H',open('tama-smart/rom/TamaSmart_English_1.4.bin','rb').read())
try: ram=struct.unpack('<36864H',open('tama-smart/core/ram.bin','rb').read())
except Exception: ram=[0]*0x9000
def word(a): return fl[a-0x9000] if a>=0x9000 and a-0x9000<len(fl) else (ram[a] if a<0x9000 else 0xffff)
a=int(sys.argv[1],16); n=int(sys.argv[2])
for _ in range(n):
    ws=[word(a+k) for k in range(3)]
    ln,t=D.dis(ws,a); print('%06x  %-14s %s'%(a,' '.join('%04x'%x for x in ws[:ln]),t)); a+=ln
