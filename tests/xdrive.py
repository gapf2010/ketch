"""Sends real X11 input through XTEST (ctypes only), imported by the GUI test."""
import ctypes, subprocess, time
x = ctypes.CDLL('libX11.so.6'); t = ctypes.CDLL('libXtst.so.6')
x.XOpenDisplay.restype = ctypes.c_void_p; d = x.XOpenDisplay(None)
x.XStringToKeysym.argtypes = [ctypes.c_char_p]; x.XStringToKeysym.restype = ctypes.c_ulong
x.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
x.XFlush.argtypes = [ctypes.c_void_p]
t.XTestFakeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_ulong]
t.XTestFakeButtonEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
t.XTestFakeKeyEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
def move(a, b, w=.08): t.XTestFakeMotionEvent(d, -1, a, b, 0); x.XFlush(d); time.sleep(w)
def btn(n, down): t.XTestFakeButtonEvent(d, n, down, 0); x.XFlush(d); time.sleep(.08)
def click(a, b, n=1): move(a, b); btn(n, 1); btn(n, 0); time.sleep(.15)
def dbl(a, b): move(a, b); btn(1, 1); btn(1, 0); btn(1, 1); btn(1, 0); time.sleep(.3)
def key(sym, shift=False):
    kc = x.XKeysymToKeycode(d, x.XStringToKeysym(sym.encode())); sh = x.XKeysymToKeycode(d, x.XStringToKeysym(b'Shift_L'))
    if shift: t.XTestFakeKeyEvent(d, sh, 1, 0)
    t.XTestFakeKeyEvent(d, kc, 1, 0); t.XTestFakeKeyEvent(d, kc, 0, 0)
    if shift: t.XTestFakeKeyEvent(d, sh, 0, 0)
    x.XFlush(d); time.sleep(.03)
NAMES = {'.': 'period', ':': 'colon', '/': 'slash', ' ': 'space', '_': 'underscore'}
def typ(s):
    for c in s: key(NAMES.get(c, c), c in ':_' or c.isupper())
def mod_click(a, b, mod):
    kc = x.XKeysymToKeycode(d, x.XStringToKeysym(mod)); t.XTestFakeKeyEvent(d, kc, 1, 0); x.XFlush(d); click(a, b); t.XTestFakeKeyEvent(d, kc, 0, 0); x.XFlush(d); time.sleep(.1)
def drag(a, b, c, e):
    move(a, b, .2); btn(1, 1)
    for i in range(1, 13): move(a + (c - a) * i // 12, b + (e - b) * i // 12, .06)
    time.sleep(.4); btn(1, 0); time.sleep(.6)
def shot(p): subprocess.run(['import', '-window', 'root', p], check=True)
