import ctypes, sys, random, numpy as np
from PIL import Image
D = r'tama-smart/core'
d = ctypes.CDLL(D + r'\smart_win_cov.dll')
d.sm_init.argtypes=[ctypes.c_char_p,ctypes.c_char_p,ctypes.c_double]; d.sm_run.argtypes=[ctypes.c_uint64]; d.sm_input.argtypes=[ctypes.c_uint]
d.sm_picture.restype=ctypes.c_void_p; d.sm_cov.restype=ctypes.c_void_p; d.sm_peek.argtypes=[ctypes.c_int]; d.sm_shake.argtypes=[ctypes.c_int]
d.sm_init(rb'tama-smart/rom/TamaSmart_English_1.4.bin', None, 48e6)
now=0.0
def step(sec):
    global now
    end=now+sec
    while now<end: now=min(end,now+0.015); d.sm_run(int(now*48e6))
def shot(name):
    p=d.sm_picture(); a=np.ctypeslib.as_array((ctypes.c_uint8*(128*128*3)).from_address(p)).reshape(128,128,3); Image.fromarray(a).save(name)
def tap(mask,hold=0.8,wait=0.6): d.sm_input(mask); step(hold); d.sm_input(0); step(wait)
minutes=float(sys.argv[1]); seed=int(sys.argv[2]) if len(sys.argv)>2 else 1
random.seed(seed)
step(26)
for i in range(12): tap(8)
tap(16,1.0,1.5); tap(8,0.8,2.0)
step(70)   # hatch
tap(16,0.6,1.0)
k=0
while now < 26+minutes*60:
    if d.sm_peek(0x494)==0x9000: tap(16,0.6,1.5)
    r=random.random()
    if r<0.45: tap(random.choice([1,2,4,8]),0.8,random.uniform(0.3,2.0))
    elif r<0.75: tap(16,0.9,random.uniform(0.3,2.0))
    elif r<0.82: d.sm_shake(1); step(1.5); d.sm_shake(0)
    else: step(random.uniform(1,6))
    k+=1
    if k%8==0: print(int(now), hex(d.sm_peek(0x494)), flush=True)
    if k%40==0: shot(f'cov_{seed}_{k//40}.png')
cov=np.ctypeslib.as_array((ctypes.c_uint32*(1<<22)).from_address(d.sm_cov())).copy()
np.save(f'cov_{seed}.npy',cov)
nz=np.count_nonzero(cov); print('emulated',now,'distinct instr addrs',nz,'total exec',int(cov.sum()))
