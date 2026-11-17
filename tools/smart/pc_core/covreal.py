"""Coverage with the real pet's save: Tama Work, both jobs, the park, then a random walk through everything: covreal.py <dll> <out.npy or -> <seed> <walk seconds>"""
import ctypes, random, sys
import numpy as np
d=ctypes.CDLL(sys.argv[1]); cov=sys.argv[2]!='-'
d.sm_init.argtypes=[ctypes.c_char_p,ctypes.c_char_p,ctypes.c_double]; d.sm_run.argtypes=[ctypes.c_uint64]; d.sm_input.argtypes=[ctypes.c_uint]; d.sm_peek.argtypes=[ctypes.c_int]
if cov: d.sm_cov.restype=ctypes.c_void_p
else: d.sm_tr_info.argtypes=[ctypes.POINTER(ctypes.c_uint64)]
d.sm_init(rb'tama-smart/rom/TamaSmart_English_1.4.bin',b'tama-smart/rom/grown_pet_flash.bin',48e6)
r=random.Random(int(sys.argv[3])); now=0.0
def step(sec):
    global now
    end=now+sec
    while now<end: now=min(end,now+0.015); d.sm_run(int(now*48e6))
def tap(m,hold=.3,wait=2): d.sm_input(m); step(hold); d.sm_input(0); step(wait)
def swipe(a,b): d.sm_input(a); step(.08); d.sm_input(b); step(.08); d.sm_input(0); step(1.5)
st=lambda:d.sm_peek(0x494)&0xffff
def icons():
    for _ in range(14):
        if st()==0x1400: return True
        tap(16,.3,2.5)
    return False
def work():
    if not icons(): return False
    swipe(1,2); tap(8,.3,2.5)
    if st()!=0x3400: print('no work menu, at %04x'%st(),flush=True); return False
    return True
step(11); tap(4,.4,5); tap(16,.3,6)
for round_ in range(3):
    if work():
        tap(8,.3,3); step(25)        # Tama Work: arrive, look at the list
        for z in (4,8):
            if st()==0x3450:
                tap(z,.3,.2); t=now
                while now<t+40: step(3); tap(r.choice([1,2,4,8]),.15,.1)
                step(5)
    if work(): tap(4,.3,3); step(20)  # the park
    for icon,dw in ((4,8),(8,6),(2,6),(1,6)):
        if icons(): tap(icon,.3,dw); swipe(8,4); step(4); tap(r.choice([4,8]),.3,dw)
t0=now; same=0; prev=None; SW=[(8,4),(4,8),(1,2),(2,1),(4,2),(2,4),(8,1),(1,8)]; seen={}
while now<t0+float(sys.argv[4]):
    s=st(); seen[s]=seen.get(s,0)+1; same=same+1 if s==prev else 0; prev=s
    if s==0x9000: tap(16,.3,3); continue
    if same>7: tap(16,.3,2); same=0; continue
    x=r.random()
    if x<.5: tap(r.choice([1,2,4,8]),.3,r.uniform(1,2))
    elif x<.8: swipe(*r.choice(SW))
    else: tap(16,.3,1.2)
if cov:
    c=np.ctypeslib.as_array((ctypes.c_uint32*(1<<22)).from_address(d.sm_cov())).copy(); np.save(sys.argv[2],c); print('distinct',np.count_nonzero(c),'exec',int(c.sum()))
else:
    o=(ctypes.c_uint64*5)(); e=d.sm_tr_info(o); print('real-pet replay: entries %d calls %d verified %d MISMATCHES %d skipped %d'%(e,o[0],o[1],o[2],o[3]))
print(len(seen),'walk states', sorted('%04x'%k for k in seen)[:50])