#!/usr/bin/env python3
"""Writes an SSH key pair with the system libssh (ctypes), for tests only.
usage: genkey.py TYPE(ssh-ed25519|ssh-rsa|ecdsa-sha2-nistp256) PATH [PASSPHRASE]"""
import ctypes, sys
L = ctypes.CDLL('libssh.so.4')
L.ssh_key_type_from_name.argtypes = [ctypes.c_char_p]; L.ssh_key_type_from_name.restype = ctypes.c_int
L.ssh_pki_generate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.POINTER(ctypes.c_void_p)]
L.ssh_pki_export_privkey_file.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_char_p]
L.ssh_pki_export_pubkey_file.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
ty, path = sys.argv[1], sys.argv[2]; pw = sys.argv[3].encode() if len(sys.argv) > 3 else None
k = ctypes.c_void_p(); bits = {'ssh-rsa': 2048, 'ecdsa-sha2-nistp256': 256}.get(ty, 0)
assert L.ssh_pki_generate(L.ssh_key_type_from_name(ty.encode()), bits, ctypes.byref(k)) == 0
assert L.ssh_pki_export_privkey_file(k, pw, None, None, path.encode()) == 0
assert L.ssh_pki_export_pubkey_file(k, (path + '.pub').encode()) == 0
