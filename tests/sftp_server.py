#!/usr/bin/env python3
"""Tiny SSH-2/SFTP v3 server for testing Ketch (needs python 'cryptography').
Test fixture only: never expose it. usage: sftp_server.py ROOT PORT KEYFILE [--kbd-only] [--pubkey-only]
                     [--authorized FILE] [--max-tries N]
Login is test/secret, or any key listed in FILE (authorized_keys format). curve25519-sha256, ssh-ed25519, aes128-ctr, hmac-sha2-256."""
import hashlib, hmac, os, socket, stat, struct, sys, threading
from cryptography.hazmat.primitives.asymmetric import ec, ed25519, padding, rsa, x25519
from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature
from cryptography.hazmat.primitives import hashes
import base64
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives import serialization as ser
root = os.path.realpath(sys.argv[1]); port = int(sys.argv[2]); keyfile = sys.argv[3]; KBD = '--kbd-only' in sys.argv
PUBONLY = '--pubkey-only' in sys.argv
def opt(n, d=None): return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d
AUTHFILE = opt('--authorized'); MAXTRIES = int(opt('--max-tries', 99))
if not os.path.exists(keyfile): open(keyfile, 'wb').write(os.urandom(32))
hostkey = ed25519.Ed25519PrivateKey.from_private_bytes(open(keyfile, 'rb').read())
hostpub = hostkey.public_key().public_bytes(ser.Encoding.Raw, ser.PublicFormat.Raw)
def S(b): b = b.encode() if isinstance(b, str) else b; return struct.pack('>I', len(b)) + b
def MP(b):
    b = b.lstrip(b'\0')
    if b and b[0] & 0x80: b = b'\0' + b
    return S(b)
class R:
    def __init__(s, b): s.b = b; s.p = 0
    def u8(s): s.p += 1; return s.b[s.p - 1]
    def u32(s): s.p += 4; return struct.unpack('>I', s.b[s.p - 4:s.p])[0]
    def u64(s): s.p += 8; return struct.unpack('>Q', s.b[s.p - 8:s.p])[0]
    def s(s_):
        n = s_.u32(); s_.p += n; return s_.b[s_.p - n:s_.p]
def authorized(blob):
    if not AUTHFILE or not os.path.exists(AUTHFILE): return False
    return any(l.split() and base64.b64decode(l.split()[1]) == blob for l in open(AUTHFILE))
def verify(blob, alg, sig, data):
    r = R(blob); ty = r.s()
    if ty == b'ssh-ed25519':
        ed25519.Ed25519PublicKey.from_public_bytes(r.s()).verify(sig, data)
    elif ty == b'ecdsa-sha2-nistp256':
        r.s(); q = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), r.s()); g = R(sig)
        a = int.from_bytes(g.s(), 'big'); b = int.from_bytes(g.s(), 'big'); q.verify(encode_dss_signature(a, b), data, ec.ECDSA(hashes.SHA256()))
    elif ty == b'ssh-rsa':
        e = int.from_bytes(r.s(), 'big'); n = int.from_bytes(r.s(), 'big')
        h = {b'ssh-rsa': hashes.SHA1, b'rsa-sha2-256': hashes.SHA256, b'rsa-sha2-512': hashes.SHA512}[alg]()
        rsa.RSAPublicNumbers(e, n).public_key().verify(sig, data, padding.PKCS1v15(), h)
    else: raise ValueError(ty)
class Conn(threading.Thread):
    def __init__(s, c):
        super().__init__(daemon=True); s.c = c; s.rseq = s.wseq = 0; s.enc = s.dec = None; s.mac_w = s.mac_r = None
        s.rb = b''; s.win = 0; s.maxp = 32768; s.chan = 0; s.h = {}; s.nh = 0; s.buf = b''; s.pending = []
    def rd(s, n):
        while len(s.rb) < n:
            d = s.c.recv(1 << 18)
            if not d: raise EOFError
            s.rb += d
        o = s.rb[:n]; s.rb = s.rb[n:]; return o
    def recv(s):
        bs = 16 if s.dec else 8; h = s.rd(bs)
        if s.dec: h = s.dec.update(h)
        n = struct.unpack('>I', h[:4])[0]; rest = s.rd(n + 4 - bs)
        if s.dec: rest = s.dec.update(rest)
        p = h + rest
        if s.mac_r:
            m = s.rd(32)
            if not hmac.compare_digest(m, hmac.new(s.mac_r, struct.pack('>I', s.rseq) + p, hashlib.sha256).digest()): raise EOFError
        s.rseq = (s.rseq + 1) & 0xffffffff; return p[5:5 + n - 1 - p[4]]
    def send(s, pl):
        bs = 16 if s.enc else 8; pad = bs - ((5 + len(pl)) % bs)
        if pad < 4: pad += bs
        p = struct.pack('>IB', 1 + len(pl) + pad, pad) + pl + os.urandom(pad)
        m = hmac.new(s.mac_w, struct.pack('>I', s.wseq) + p, hashlib.sha256).digest() if s.mac_w else b''
        s.c.sendall((s.enc.update(p) if s.enc else p) + m); s.wseq = (s.wseq + 1) & 0xffffffff
    def kex(s, vc, vs):
        names = [b'curve25519-sha256', b'ssh-ed25519', b'aes128-ctr', b'aes128-ctr', b'hmac-sha2-256', b'hmac-sha2-256', b'none', b'none', b'', b'']
        ks = b'\x14' + os.urandom(16) + b''.join(S(n) for n in names) + b'\0' + b'\0' * 4
        s.send(ks); kc = s.recv(); assert kc[0] == 20
        e = R(s.recv()[1:]).s(); me = x25519.X25519PrivateKey.generate(); f = me.public_key().public_bytes(ser.Encoding.Raw, ser.PublicFormat.Raw)
        secret = me.exchange(x25519.X25519PublicKey.from_public_bytes(e)); K = MP(secret)
        hk = S('ssh-ed25519') + S(hostpub)
        H = s.sid = hashlib.sha256(S(vc) + S(vs) + S(kc) + S(ks) + S(hk) + S(e) + S(f) + K).digest()
        s.send(b'\x1f' + S(hk) + S(f) + S(S('ssh-ed25519') + S(hostkey.sign(H)))); s.send(b'\x15'); assert s.recv()[0] == 21
        d = lambda c, n: hashlib.sha256(K + H + c + H).digest()[:n]
        s.enc = Cipher(algorithms.AES(d(b'D', 16)), modes.CTR(d(b'B', 16))).encryptor()
        s.dec = Cipher(algorithms.AES(d(b'C', 16)), modes.CTR(d(b'A', 16))).decryptor()
        s.mac_r, s.mac_w = d(b'E', 32), d(b'F', 32)
    def auth(s):
        names = 'publickey' if PUBONLY else 'keyboard-interactive' if KBD else 'publickey,password,keyboard-interactive'
        fails = 0
        def fail():
            nonlocal fails
            fails += 1
            if fails > MAXTRIES: raise EOFError
            s.send(b'\x33' + S(names) + b'\0')
        while True:
            p = R(s.recv()); t = p.u8()
            if t == 5: s.send(b'\x06' + S(p.s())); continue
            assert t == 50; u = p.s(); p.s(); m = p.s(); ok = False
            if m == b'none': s.send(b'\x33' + S(names) + b'\0'); continue
            if m == b'password' and not KBD and not PUBONLY:
                p.u8(); ok = u == b'test' and p.s() == b'secret'
            elif m == b'keyboard-interactive' and not PUBONLY:
                s.send(b'\x3c' + S('') + S('') + S('') + struct.pack('>I', 1) + S('Password: ') + b'\0')
                r = R(s.recv()); assert r.u8() == 61; r.u32(); ok = u == b'test' and r.s() == b'secret'
            elif m == b'publickey':
                signed = p.u8(); alg = p.s(); blob = p.s()
                if u == b'test' and authorized(blob):
                    if not signed:
                        s.send(b'\x3c' + S(alg) + S(blob)); continue
                    g = R(p.s()); salg = g.s(); sig = g.s()
                    data = S(s.sid) + b'\x32' + S(u) + S('ssh-connection') + S('publickey') + b'\x01' + S(alg) + S(blob)
                    try: verify(blob, salg, sig, data); ok = True
                    except Exception as e: print('bad signature', repr(e), file=sys.stderr, flush=True)
            if ok: s.send(b'\x34'); return
            fail()
    def out(s, b):
        while b:
            while s.win == 0:
                p = s.recv()
                if p[0] == 93: s.win += struct.unpack('>I', p[5:9])[0]
                else: s.pending.append(p)
            n = min(len(b), s.win, s.maxp); s.send(b'\x5e' + struct.pack('>I', s.chan) + S(b[:n])); s.win -= n; b = b[n:]
    def rep(s, b): s.out(S(b))
    def status(s, i, c): s.rep(b'\x65' + struct.pack('>II', i, c) + S('') + S(''))
    def path(s, p):
        p = os.path.normpath('/' + p.decode()); return p, root + p
    def attrs(s, st):
        return struct.pack('>IQIIIII', 1 | 2 | 4 | 8, st.st_size, st.st_uid, st.st_gid, st.st_mode, int(st.st_atime), int(st.st_mtime))
    def sftp(s, m):
        r = R(m); t = r.u8()
        if t == 1: return s.rep(b'\x02' + struct.pack('>I', 3))
        i = r.u32()
        try:
            if t == 16:
                v, _ = s.path(r.s()); s.rep(b'\x68' + struct.pack('>I', i) + struct.pack('>I', 1) + S(v) + S(v) + struct.pack('>I', 0))
            elif t == 11:
                _, f = s.path(r.s()); s.nh += 1; h = b'%d' % s.nh; s.h[h] = ['dir', f, os.listdir(f) + ['.', '..']]; s.rep(b'\x66' + struct.pack('>I', i) + S(h))
            elif t == 12:
                d = s.h[r.s()]
                if not d[2]: return s.status(i, 1)
                b, d[2] = d[2][:16], d[2][16:]; o = b'\x68' + struct.pack('>II', i, len(b))
                for n in b:
                    o += S(n) + S('-rw-r--r-- x ' + n) + s.attrs(os.lstat(os.path.join(d[1], n)))
                s.rep(o)
            elif t == 3:
                _, f = s.path(r.s()); fl = r.u32(); mode = 'r+b' if fl & 2 else 'rb'
                if fl & 2 and (fl & 16 or not os.path.exists(f)): mode = 'w+b'
                s.nh += 1; h = b'%d' % s.nh; s.h[h] = ['file', open(f, mode)]; s.rep(b'\x66' + struct.pack('>I', i) + S(h))
            elif t == 5:
                d = s.h[r.s()]; o = r.u64(); n = r.u32(); d[1].seek(o); b = d[1].read(n)
                if not b: return s.status(i, 1)
                s.rep(b'\x67' + struct.pack('>I', i) + S(b))
            elif t == 6:
                d = s.h[r.s()]; o = r.u64(); d[1].seek(o); d[1].write(r.s()); s.status(i, 0)
            elif t == 4:
                d = s.h.pop(r.s())
                if d[0] == 'file': d[1].close()
                s.status(i, 0)
            elif t in (17, 7):
                _, f = s.path(r.s()); st = os.stat(f) if t == 17 else os.lstat(f); s.rep(b'\x69' + struct.pack('>I', i) + s.attrs(st))
            elif t == 13:
                _, f = s.path(r.s()); os.remove(f); s.status(i, 0)
            elif t == 15:
                _, f = s.path(r.s()); os.rmdir(f); s.status(i, 0)
            elif t == 14:
                _, f = s.path(r.s()); os.mkdir(f); s.status(i, 0)
            else: s.status(i, 8)
        except FileNotFoundError: s.status(i, 2)
        except PermissionError: s.status(i, 3)
        except OSError: s.status(i, 4)
    def run(s):
        try:
            s.c.sendall(b'SSH-2.0-KetchTest_1\r\n'); l = b''
            while not l.endswith(b'\n'): l += s.rd(1)
            s.kex(l.rstrip(b'\r\n'), b'SSH-2.0-KetchTest_1'); s.auth()
            while True:
                p = s.pending.pop(0) if s.pending else s.recv(); r = R(p); t = r.u8()
                if t == 90:
                    r.s(); s.chan = r.u32(); s.win = r.u32(); s.maxp = min(r.u32(), 32768)
                    s.send(b'\x5b' + struct.pack('>IIII', s.chan, 0, 1 << 24, 32768))
                elif t == 98:
                    r.u32(); r.s(); w = r.u8()
                    if w: s.send(b'\x63' + struct.pack('>I', s.chan))
                elif t == 93: r.u32(); s.win += r.u32()
                elif t == 94:
                    r.u32(); d = r.s(); s.send(b'\x5d' + struct.pack('>II', s.chan, len(d))); s.buf += d
                    while len(s.buf) >= 4 and len(s.buf) >= 4 + struct.unpack('>I', s.buf[:4])[0]:
                        n = struct.unpack('>I', s.buf[:4])[0]; m = s.buf[4:4 + n]; s.buf = s.buf[4 + n:]; s.sftp(m)
                elif t in (97, 1): return
        except (EOFError, OSError) as e: print("conn end", repr(e), file=sys.stderr, flush=True)
        finally: s.c.close()
l = socket.socket(); l.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); l.bind(('127.0.0.1', port)); l.listen(16); print('sftp ready', flush=True)
while True: Conn(l.accept()[0]).start()
