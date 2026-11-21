#!/usr/bin/env python3
"""SSH key login scenarios. usage: key_test.py KEY_TEST_BINARY WORKDIR"""
import base64, os, shutil, socket, struct, subprocess, sys, threading, time
from cryptography.hazmat.primitives import serialization as ser
here = os.path.dirname(os.path.abspath(__file__)); BIN, W = sys.argv[1], os.path.abspath(sys.argv[2])
H = W + '/home'; SSH = H + '/.ssh'; ROOT = W + '/root'; AUTH = W + '/auth'
fails = 0
def fresh():
    shutil.rmtree(H, ignore_errors=True); os.makedirs(SSH); os.chmod(SSH, 0o700); open(AUTH, 'w').close()
def gen(ty, name, pw=None, d=None):
    p = (d or SSH) + '/' + name; subprocess.run(['python3', here + '/genkey.py', ty, p] + ([pw] if pw else []), check=True); os.chmod(p, 0o600); return p
def allow(p): open(AUTH, 'a').write(open(p + '.pub').read())
def login(user='test', pw='', answers=(), agent=None, key=None, pws=None, ftp=False):
    env = dict(os.environ, HOME=H); env.pop('SSH_AUTH_SOCK', None)
    if agent: env['SSH_AUTH_SOCK'] = agent
    if key: env['KEY'] = key
    if pws: env['PWS'] = pws
    if ftp: env['FTP'] = '1'
    o = subprocess.run([BIN, str(PORT), user, pw] + list(answers), env=env, capture_output=True, text=True, timeout=60).stdout
    return next((l for l in o.splitlines() if l.startswith('RESULT')), 'NO RESULT ' + o)
def check(name, out, want, prompts=None, pwasks=None):
    global fails
    good = out.split()[1] == want and (prompts is None or ' prompts=%d ' % prompts in out + ' ') and (pwasks is None or ' pwasks=%d ' % pwasks in out + ' ')
    fails += not good; print('ok  ' if good else 'FAIL', name, '' if good else '-> ' + out, flush=True)

class Agent(threading.Thread):
    def __init__(s, path, keyfile):
        super().__init__(daemon=True); s.k = ser.load_ssh_private_key(open(keyfile, 'rb').read(), None)
        s.blob = s.k.public_key().public_bytes(ser.Encoding.OpenSSH, ser.PublicFormat.OpenSSH).split()[1]; s.blob = base64.b64decode(s.blob)
        s.l = socket.socket(socket.AF_UNIX); s.l.bind(path); s.l.listen(4)
    def run(s):
        S = lambda b: struct.pack('>I', len(b)) + b
        while True:
            c, _ = s.l.accept()
            try:
                while True:
                    h = c.recv(4)
                    if len(h) < 4: break
                    n = struct.unpack('>I', h)[0]; m = b''
                    while len(m) < n: m += c.recv(n - len(m))
                    if m[0] == 11: c.sendall(S(b'\x0c' + struct.pack('>I', 1) + S(s.blob) + S(b'agent-key')))
                    elif m[0] == 13:
                        o = 1; bl = struct.unpack('>I', m[o:o + 4])[0]; o += 4 + bl; dl = struct.unpack('>I', m[o:o + 4])[0]; d = m[o + 4:o + 4 + dl]
                        c.sendall(S(b'\x0e' + S(S(b'ssh-ed25519') + S(s.k.sign(d)))))
                    else: c.sendall(S(b'\x05'))
            except OSError: pass
            c.close()

def server(*a):
    global PORT, SRV
    if SRV: SRV.kill(); SRV.wait()
    PORT += 1; SRV = subprocess.Popen(['python3', here + '/sftp_server.py', ROOT, str(PORT), W + '/hostkey', '--authorized', AUTH] + list(a), stdout=subprocess.PIPE, stderr=sys.stderr)
    SRV.stdout.readline()
shutil.rmtree(W, ignore_errors=True); os.makedirs(ROOT); PORT = 2300; SRV = None
try:
    server('--pubkey-only')
    fresh(); p = gen('ssh-ed25519', 'id_ed25519'); allow(p); check('ed25519 default key', login(), 'ok', 0)
    fresh(); p = gen('ecdsa-sha2-nistp256', 'id_ecdsa'); allow(p); check('ecdsa default key', login(), 'ok', 0)
    fresh(); p = gen('ssh-rsa', 'id_rsa'); allow(p); check('rsa default key', login(), 'ok', 0)
    fresh(); p = gen('ssh-ed25519', 'id_ed25519'); allow(p); os.remove(p + '.pub'); check('key without .pub file', login(), 'ok', 0)
    fresh(); p = gen('ssh-ed25519', 'id_ed25519', 'hunter2'); allow(p); check('encrypted OpenSSH key', login(answers=['hunter2']), 'ok', 1)
    os.remove(p + '.pub'); check('encrypted, no .pub', login(answers=['hunter2']), 'ok', 1)
    fresh(); p = gen('ecdsa-sha2-nistp256', 'id_ecdsa', 'hunter2'); allow(p); check('encrypted PEM key', login(answers=['hunter2']), 'ok', 1)
    fresh(); p = gen('ssh-ed25519', 'id_ed25519', 'hunter2'); allow(p)
    o = login(answers=['bad', 'hunter2']); check('wrong then right passphrase', o, 'ok', 2); check('retry flagged', o.replace('retries=1', 'x ok'), 'fail') if 'retries=1' not in o else None
    check('three wrong passphrases', login(answers=['a', 'b', 'c', 'hunter2']), 'fail', 3)
    check('cancelled prompt', login(), 'fail', 1)
    fresh(); p = gen('ssh-ed25519', 'id_ed25519', 'hunter2'); check('rejected key: no prompt', login(), 'fail', 0)
    fresh(); p = gen('ssh-ed25519', 'id_ed25519'); allow(p); os.chmod(p, 0o644); check('world-readable key ignored', login(), 'fail', 0)
    fresh(); os.makedirs(H + '/keys'); p = gen('ssh-ed25519', 'work', d=H + '/keys'); allow(p)
    open(SSH + '/config', 'w').write('Host other\n  IdentityFile ~/nothing\nHost 127.*\n  IdentityFile ~/keys/work\n'); check('IdentityFile in config', login(), 'ok', 0)
    open(SSH + '/config', 'w').write('Host other\n  IdentityFile ~/keys/work\n'); check('other host block not applied', login(), 'fail')
    fresh(); p = gen('ssh-ed25519', 'id_ed25519'); allow(p); open(SSH + '/config', 'w').write('Host *\n  IdentityFile ~/.ssh/other\n'); check('IdentityFile replaces defaults', login(), 'fail')
    fresh(); p = gen('ssh-ed25519', 'id_ed25519'); allow(p); open(SSH + '/config', 'w').write('Host *\n  User test\n'); check('User from config', login(user=''), 'ok', 0)
    fresh(); os.makedirs(W + '/ag', exist_ok=True); ak = gen('ssh-ed25519', 'agentkey', d=W + '/ag'); allow(ak); sock = W + '/ag/sock' + str(time.time()); Agent(sock, ak).start()
    check('ssh-agent, no key files', login(agent=sock), 'ok', 0)
    open(SSH + '/config', 'w').write('IdentitiesOnly yes\n'); check('IdentitiesOnly skips agent', login(agent=sock), 'fail')
    server()
    fresh(); gen('ssh-ed25519', 'id_ed25519'); check('rejected key falls back to password', login(pw='secret'), 'ok', 0)
    fresh(); check('no keys, password', login(pw='secret'), 'ok', 0)
    check('no keys, no password', login(), 'fail'); print('   ', login())
    server('--pubkey-only', '--max-tries', '1')
    fresh(); [gen('ssh-ed25519', n) for n in ('id_ed25519',)]; gen('ecdsa-sha2-nistp256', 'id_ecdsa'); gen('ssh-rsa', 'id_rsa'); o = login(); check('MaxAuthTries disconnect', o, 'fail'); print('   ', o)
    # a key saved for the host, and passwords asked for only when needed
    server()
    fresh(); os.makedirs(H + '/keys'); k = gen('ssh-ed25519', 'work', d=H + '/keys'); allow(k); gen('ssh-ed25519', 'id_ed25519')
    check('saved key: no prompts at all', login(key=k, pws='secret'), 'ok', 0, 0)
    fresh(); os.makedirs(H + '/keys'); k = gen('ssh-ed25519', 'work', 'hunter2', d=H + '/keys'); allow(k)
    check('saved encrypted key: passphrase only', login(key=k, answers=['hunter2'], pws='secret'), 'ok', 1, 0)
    fresh(); os.makedirs(H + '/keys'); k = gen('ssh-ed25519', 'work', d=H + '/keys'); d = gen('ssh-ed25519', 'id_ed25519'); allow(d)
    check('saved key rejected: defaults not used, asks password', login(key=k, pws='secret'), 'ok', 0, 1)
    fresh(); check('saved key missing: asks password', login(key=H + '/nope', pws='secret'), 'ok', 0, 1)
    fresh(); check('password server, no keys: asks once', login(pws='secret'), 'ok', 0, 1)
    check('wrong then right password', login(pws='bad,secret'), 'ok', 0, 2)
    check('three wrong passwords', login(pws='a,b,c,secret'), 'fail', 0, 3)
    check('password prompt cancelled', login(), 'fail', 0, 1)
    check('typed password right: no prompt', login(pw='secret'), 'ok', 0, 0)
    check('typed password wrong: asks', login(pw='bad', pws='secret'), 'ok', 0, 1)
    fresh(); p = gen('ssh-ed25519', 'id_ed25519'); allow(p); check('automatic key works: no password', login(pws='secret'), 'ok', 0, 0)
    server('--kbd-only'); fresh(); check('keyboard-interactive asks', login(pws='secret'), 'ok', 0, 1)
    server('--pubkey-only'); fresh(); check('key-only server: never asks password', login(pws='secret'), 'fail', 0, 0)
    fresh(); os.makedirs(W + '/ag2', exist_ok=True); ak = gen('ssh-ed25519', 'k%d' % time.time(), d=W + '/ag2'); allow(ak); sock = W + '/ag2/s' + str(time.time()); Agent(sock, ak).start()
    os.makedirs(H + '/keys'); fake = H + '/keys/locked'; open(fake, 'w').write('-----BEGIN ENCRYPTED PRIVATE KEY-----\n'); os.chmod(fake, 0o600); shutil.copy(ak + '.pub', fake + '.pub')
    check('saved key unlocked in agent: no passphrase', login(key=fake, agent=sock), 'ok', 0, 0)
    other = gen('ssh-ed25519', 'other', d=H + '/keys'); server(); check('other agent key not offered for saved key', login(key=other, agent=sock, pws='secret'), 'ok', 0, 1)
    server('--max-tries', '1'); fresh(); o = login(pws='a,b,c'); check('server drops after failed passwords', o, 'fail'); print('   ', o)
    SRV.kill(); SRV.wait(); PORT += 1; SRV = subprocess.Popen(['python3', here + '/ftp_server.py', ROOT, str(PORT)], stdout=subprocess.PIPE); SRV.stdout.readline()
    check('ftp asks for password', login(ftp=True, pws='secret'), 'ok', 0, 1)
    check('ftp wrong then right', login(ftp=True, pws='bad,secret'), 'ok', 0, 2)
    check('ftp three wrong', login(ftp=True, pws='a,b,c'), 'fail', 0, 3)
    check('ftp cancelled', login(ftp=True), 'fail', 0, 1)
    check('ftp typed password: no prompt', login(ftp=True, pw='secret'), 'ok', 0, 0)
    check('ftp anonymous never asks', login(user='', ftp=True, pws='secret'), 'fail', 0, 0)
finally:
    if SRV: SRV.kill()
print('\nALL PASSED' if not fails else '\n%d FAILED' % fails); sys.exit(fails != 0)
