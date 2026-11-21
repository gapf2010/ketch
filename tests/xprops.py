"""Prints the class and icon sizes of top-level X11 windows, for checking how a
desktop's taskbar will see Ketch."""
import ctypes as c
x = c.CDLL('libX11.so.6'); x.XOpenDisplay.restype = c.c_void_p; d = x.XOpenDisplay(None)
x.XDefaultRootWindow.argtypes = [c.c_void_p]; x.XDefaultRootWindow.restype = c.c_ulong
x.XInternAtom.argtypes = [c.c_void_p, c.c_char_p, c.c_int]; x.XInternAtom.restype = c.c_ulong
x.XQueryTree.argtypes = [c.c_void_p, c.c_ulong] + [c.c_void_p] * 4
x.XGetWindowProperty.argtypes = [c.c_void_p, c.c_ulong, c.c_ulong, c.c_long, c.c_long, c.c_int, c.c_ulong] + [c.c_void_p] * 5
def prop(w, name):
    ty = c.c_ulong(); fmt = c.c_int(); n = c.c_ulong(); rest = c.c_ulong(); data = c.POINTER(c.c_ubyte)()
    x.XGetWindowProperty(d, w, x.XInternAtom(d, name, 0), 0, 1 << 22, 0, 0, c.byref(ty), c.byref(fmt), c.byref(n), c.byref(rest), c.byref(data))
    return fmt.value, n.value, data
root = x.XDefaultRootWindow(d); r = c.c_ulong(); p = c.c_ulong(); kids = c.POINTER(c.c_ulong)(); n = c.c_uint()
x.XQueryTree(d, root, c.byref(r), c.byref(p), c.byref(kids), c.byref(n))
for i in range(n.value):
    w = kids[i]; f, cnt, data = prop(w, b'WM_CLASS')
    if not cnt: continue
    print('WM_CLASS', bytes(data[j] for j in range(cnt)).split(b'\0')[:2])
    f, cnt, data = prop(w, b'_NET_WM_ICON')
    longs = c.cast(data, c.POINTER(c.c_ulong)); j = 0; sizes = []
    while j + 1 < cnt:
        a, b = longs[j], longs[j + 1]; sizes.append((a, b)); j += 2 + a * b
    print('_NET_WM_ICON', sizes)
