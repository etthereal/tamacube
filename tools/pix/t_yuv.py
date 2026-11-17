"""The scaler's colour conversion in the C machine: the tables (pix_yuv_tab.h, made by gen_yuv.py) against the float32
arithmetic done step by step (pix_test_yuv_exact) and against numpy float32 itself (pixhw's formula), for every Y, Cb, Cr.
usage: t_yuv.py [DLL]"""
import sys, ctypes
import numpy as np
import pixc

d = pixc.load_dll(sys.argv[1] if len(sys.argv) > 1 else None)
d.pix_test_yuv.argtypes = [ctypes.c_void_p]; d.pix_test_yuv_exact.argtypes = [ctypes.c_void_p]
fast = np.zeros(1 << 24, np.uint16); exact = np.zeros(1 << 24, np.uint16)
d.pix_test_yuv(fast.ctypes.data); d.pix_test_yuv_exact(exact.ctypes.data)
y = np.arange(256, dtype=np.float32)[:, None, None]
cb = np.arange(256, dtype=np.float32)[None, :, None] - 128
cr = np.arange(256, dtype=np.float32)[None, None, :] - 128
r = np.clip(y + np.float32(1.402) * cr, 0, 255).astype(np.uint16)
g = np.clip(y - np.float32(0.344) * cb - np.float32(0.714) * cr, 0, 255).astype(np.uint16)
b = np.clip(y + np.float32(1.772) * cb, 0, 255).astype(np.uint16)
ref = ((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3)).astype(np.uint16).reshape(-1)
print('tables against the step-by-step arithmetic: %d of %d differ' % ((fast != exact).sum(), fast.size))
print('tables against numpy float32:               %d of %d differ' % ((fast != ref).sum(), fast.size))
sys.exit(1 if (fast != exact).any() or (fast != ref).any() else 0)
