"""covmenu.py <minutes> <seed> <out>: coverage of the menus: a random walk through them with taps, swipes and the button, with time spent looking at each screen."""
import ctypes, random, sys
import numpy as np
from PIL import Image
d=ctypes.CDLL(r'tama-smart/core/smart_win_cov.dll')
d.sm_init.argtypes=[ctypes.c_char_p,ctypes.c_char_p,ctypes.c_double]; d.sm_run.argtypes=[ctypes.c_uint64]; d.sm_input.argtypes=[ctypes.c_uint]; d.sm_peek.argtypes=[ctypes.c_int]; d.sm_cov.restype=ctypes.c_void_p; d.sm_picture.restype=ctypes.c_void_p
d.sm_init(rb'tama-smart/rom/TamaSmart_English_1.4.bin',None,48e6)
minutes=float(sys.argv[1]); r=random.Random(int(sys.argv[2])); out=sys.argv[3]
now=0.0
def step(sec):
    global now
    end=now+sec
    while now<end: now=min(end,now+0.015); d.sm_run(int(now*48e6))
def tap(m,hold=.3,wait=.6): d.sm_input(m); step(hold); d.sm_input(0); step(wait)
def swipe(a,b): d.sm_input(a); step(.08); d.sm_input(b); step(.08); d.sm_input(0); step(1.0)
st=lambda:d.sm_peek(0x494)&0xffff
step(26)
for _ in range(12): tap(8,.8,.6)
tap(16,1.0,1.5); tap(8,.8,2.0); step(70); tap(16,.6,1.0); step(25); print("after setup %04x"%st(),flush=True)
seen={}; n=0; t0=now
SW=[(8,4),(4,8),(1,2),(2,1),(4,2),(2,4),(8,1),(1,8)]
while now<t0+minutes*60:
    s=st(); seen[s]=seen.get(s,0)+1; n+=1
    if s==0x9000: tap(16,.3,3); continue
    x=r.random()
    if s<0x1400 and s!=0x1400 and x<.6: tap(16,.3,2.0)        # the room: mostly go to the menu
    elif x<.40: tap(r.choice([1,2,4,8]),.3,r.uniform(.8,2.5))
    elif x<.70: swipe(*r.choice(SW)); step(r.uniform(.5,2))
    elif x<.80: tap(16,.3,r.uniform(.8,2))
    else: step(r.uniform(1,5))
cov=np.ctypeslib.as_array((ctypes.c_uint32*(1<<22)).from_address(d.sm_cov())).copy()
np.save(out,cov); print('steps',n,'distinct',np.count_nonzero(cov),'exec',int(cov.sum()))
print(sorted(((v,'%04x'%k) for k,v in seen.items()),reverse=True)[:24])


