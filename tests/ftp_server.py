#!/usr/bin/env python3
"""Tiny FTP server for testing Ketch. Never expose it: it is a test fixture.
usage: ftp_server.py ROOT PORT [--no-mlsd] [--no-epsv] [--hostile] [--slow] [--no-size]
Login is test/secret. Deleting a file named protected.txt is always refused. --hostile adds path-traversal names to every listing."""
import os, socket, sys, threading, time
root = os.path.realpath(sys.argv[1]); port = int(sys.argv[2])
NO_MLSD = '--no-mlsd' in sys.argv; NO_EPSV = '--no-epsv' in sys.argv; HOSTILE = '--hostile' in sys.argv; SLOW = '--slow' in sys.argv; NO_SIZE = '--no-size' in sys.argv

class C(threading.Thread):
    def __init__(s, c): super().__init__(daemon=True); s.c = c; s.r = c.makefile('rb'); s.cwd = '/'; s.auth = False; s.pasv = None
    def say(s, t): s.c.sendall((t + '\r\n').encode())
    def fs(s, p):
        v = os.path.normpath(os.path.join(s.cwd, p or '.')); return v, root + v
    def data(s):
        d, _ = s.pasv.accept(); s.pasv.close(); s.pasv = None; return d
    def mkpasv(s):
        s.pasv = socket.socket(); s.pasv.bind(('127.0.0.1', 0)); s.pasv.listen(1); return s.pasv.getsockname()[1]
    def rows(s):
        names = sorted(os.listdir(s.fs('')[1])); out = []
        for n in names:
            st = os.lstat(os.path.join(s.fs('')[1], n)); return_dir = os.path.isdir(os.path.join(s.fs('')[1], n))
            yield n, st, return_dir, os.path.islink(os.path.join(s.fs('')[1], n))
    def run(s):
        s.say('220-Welcome\r\n220 test server ready')
        while True:
            l = s.r.readline()
            if not l: return
            l = l.decode('utf8', 'replace').rstrip('\r\n'); v, _, a = l.partition(' '); v = v.upper()
            try: s.do(v, a)
            except (FileNotFoundError, NotADirectoryError): s.say('550 No such file')
            except PermissionError: s.say('550 Permission denied')
            except OSError: s.say('550 Failed')
            if v == 'QUIT': return
    def do(s, v, a):
        if v == 'USER': s.user = a; s.say('331 Need password')
        elif v == 'PASS':
            s.auth = s.user == 'test' and a == 'secret'; s.say('230 OK' if s.auth else '530 Login incorrect')
        elif not s.auth: s.say('530 Log in first')
        elif v == 'FEAT':
            s.say('211-Features:\r\n UTF8\r\n' + ('' if NO_MLSD else ' MLSD\r\n') + '211 End')
        elif v in ('OPTS', 'TYPE', 'NOOP'): s.say('200 OK')
        elif v == 'PWD': s.say('257 "%s" is cwd' % s.cwd.replace('"', '""'))
        elif v == 'CWD':
            n, f = s.fs(a); os.listdir(f); s.cwd = n; s.say('250 OK')
        elif v == 'EPSV' and not NO_EPSV: s.say('229 Entering (|||%d|)' % s.mkpasv())
        elif v == 'PASV':
            p = s.mkpasv(); s.say('227 Entering (9,9,9,9,%d,%d)' % (p // 256, p % 256))  # bogus IP on purpose
        elif v == 'LIST' or (v == 'MLSD' and not NO_MLSD):
            s.say('150 Listing'); d = s.data(); o = []
            for n, st, isd, isl in s.rows():
                t = time.gmtime(st.st_mtime)
                if v == 'MLSD':
                    ty = 'OS.unix=slink:x' if isl else 'dir' if isd else 'file'
                    o.append('type=%s;size=%d;modify=%s; %s' % (ty, st.st_size, time.strftime('%Y%m%d%H%M%S', t), n))
                else:
                    o.append('%srwxr-xr-x 1 u g %d %s %s%s' % ('l' if isl else 'd' if isd else '-', st.st_size, time.strftime('%b %d %Y', t), n, ' -> x' if isl else ''))
            if HOSTILE:
                o.append('type=file;size=5; ../../evil' if v == 'MLSD' else '-rw-r--r-- 1 u g 5 Jan 01 2024 ../../evil')
            d.sendall(('\r\n'.join(o) + ('\r\n' if o else '')).encode()); d.close(); s.say('226 Done')
        elif v == 'RETR':
            _, f = s.fs(a); h = open(f, 'rb'); s.say('150 Sending'); d = s.data()
            try:
                while (b := h.read(65536)):
                    d.sendall(b); time.sleep(.1 if SLOW else 0)
                d.close(); s.say('226 Done')
            except OSError: s.say('426 Aborted')
        elif v == 'STOR':
            _, f = s.fs(a); h = open(f, 'wb'); s.say('150 Receiving'); d = s.data()
            while (b := d.recv(65536)): h.write(b)
            h.close(); d.close(); s.say('226 Done')
        elif v == 'DELE':
            f = s.fs(a)[1]
            if os.path.basename(f) == 'protected.txt': raise PermissionError
            if os.path.isdir(f) and not os.path.islink(f): s.say('550 Is a directory'); return
            os.remove(f); s.say('250 Deleted')
        elif v == 'RMD': os.rmdir(s.fs(a)[1]); s.say('250 Removed')
        elif v in ('SIZE', 'MDTM') and not NO_SIZE:
            f = s.fs(a)[1]
            if not os.path.isfile(f): s.say('550 Not a plain file'); return
            st = os.stat(f)
            s.say('213 %d' % st.st_size if v == 'SIZE' else '213 ' + time.strftime('%Y%m%d%H%M%S', time.gmtime(st.st_mtime)))
        elif v == 'MKD': os.mkdir(s.fs(a)[1]); s.say('257 Created')
        elif v == 'QUIT': s.say('221 Bye')
        else: s.say('502 Not implemented')

l = socket.socket(socket.AF_INET6 if False else socket.AF_INET); l.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
l.bind(('127.0.0.1', port)); l.listen(16); print('ftp ready', flush=True)
while True: C(l.accept()[0]).start()
