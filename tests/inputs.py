# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the real source workers with tiny local fixtures and loopback sockets."""
import base64
import hashlib
import math
import os
from pathlib import Path
import re
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time
import wave
from contextlib import contextmanager

probe = Path(sys.argv[1]).resolve()


def check(output, expected):
    got = [tuple(map(float, row.split())) for row in output.splitlines()]
    assert len(got) == len(expected), got
    for row, ref in zip(got, expected):
        assert len(row) == 3 and all(math.isclose(a, b, abs_tol=1e-6) for a, b in zip(row, ref)), row


def files():
    folder = Path('测试 한글')
    folder.mkdir()
    for ext, data, expected in [
        ('cs8', b'\x80\x7f\0\xff', [(-1, 127/128, 48000), (0, -1/128, 48000)]),
        ('cu8', b'\x00\xff', [(-1, 1, 48000)]),
        ('cs16', struct.pack('<hh', -16384, 8192), [(-.5, .25, 48000)]),
        ('cf32', struct.pack('<ff', .5, -.25), [(.5, -.25, 48000)]),
        ('wav', None, [(32767/32768, -32767/32768, 48000)]),
    ]:
        if data:
            (folder / ('IQ sample.' + ext)).write_bytes(data)
        check(subprocess.check_output([probe, 'file', ext], timeout=5), expected)
    (folder / 'IQ sample.cs8').write_bytes(b'X')
    with wave.open(str(folder / 'IQ sample.WAV'), 'wb') as w:
        w.setparams((1, 2, 48000, 0, 'NONE', ''))
        w.writeframes(b'\0\0')
    for ext in ('cs8', 'WAV'):
        result = subprocess.run([probe, 'file', ext], timeout=5, capture_output=True)
        assert result.returncode == 5, result


@contextmanager
def server(mode, expected=(), status=''):
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        listener.listen()
        listener.settimeout(6)
        env = os.environ.copy()
        if mode in ('tls', 'wrong-host'):
            env['SSL_CERT_FILE'] = str(Path('cert.pem').resolve())
        with subprocess.Popen([probe, mode, str(listener.getsockname()[1])],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env) as proc:
            try:
                yield listener
                out, err = proc.communicate(timeout=8)
                assert proc.returncode == 0 and status.encode() in err, (mode, proc.returncode, err)
                check(out, expected)
            finally:
                if proc.poll() is None:
                    proc.kill()


def accept(listener):
    sock, _ = listener.accept()
    sock.settimeout(4)
    return sock


def take(sock, n):
    data = b''
    while len(data) < n:
        chunk = sock.recv(n - len(data))
        assert chunk, 'unexpected EOF'
        data += chunk
    return data


def upgrade(sock, bad=False):
    req = b''
    while not req.endswith(b'\r\n\r\n'):
        req += take(sock, 1)
    key = re.search(rb'Sec-WebSocket-Key: ([^\r]+)', req)[1]
    value = base64.b64encode(hashlib.sha1(key + b'258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest())
    sock.sendall(b'HTTP/1.1 101 Switching Protocols\r\nConnection: keep-alive, Upgrade\r\n'
                 b'Upgrade: WebSocket\r\nSec-WebSocket-Accept: ' + (b'wrong' if bad else value) + b'\r\n\r\n')
    return req.splitlines()[0]


def read_frame(sock, op=1):
    code, n = take(sock, 2)
    assert code == 128 + op and 128 <= n <= 253
    mask = take(sock, 4)
    return bytes(b ^ mask[i % 4] for i, b in enumerate(take(sock, n - 128)))


def frame(payload, opcode=0x82):
    return bytes([opcode, len(payload)]) + payload


def network():
    for mode in ('rtl', 'retry'):
        with server(mode, [(-1, 1, 1024000), (1, -1, 1024000)]) as listener:
            if mode == 'retry':
                accept(listener).close()
            with accept(listener) as s:
                s.sendall(b'RTL0' + bytes(8))
                take(s, 25)
                s.sendall(b'\0\xff\xff')
                time.sleep(.06)
                s.sendall(b'\0')
    with server('kiwi', [(-.5, .25, 12001), (0, -1, 12001)]) as listener, accept(listener) as s:
        assert re.fullmatch(rb'GET /\d+/SND HTTP/1.1', upgrade(s))
        assert read_frame(s).startswith(b'SET auth')
        s.sendall(frame(b'MSG audio_rate=12000 badp=0') + frame(b'MSG sample_rate=12001', 0x81))
        commands = [read_frame(s) for _ in range(6)]
        assert commands[0].startswith(b'SET AR OK') and b'mod=iq' in commands[1]
        data = b'SND' + bytes(range(17)) + struct.pack('>hhhh', -16384, 8192, 0, -32768)
        s.sendall(frame(data[:17], 2) + frame(b'abc', 0x89) + frame(data[17:], 128))
        assert read_frame(s, 10) == b'abc'
    with server('kiwi', status='too_busy') as listener, accept(listener) as s:
        upgrade(s)
        read_frame(s)
        s.sendall(frame(b'MSG too_busy=3'))
    with server('kiwi', status='down') as listener, accept(listener) as s:
        upgrade(s)
        read_frame(s)
        s.sendall(frame(b'MSG down'))
    with server('invalid', status='Invalid WebSocket upgrade') as listener, accept(listener) as s:
        upgrade(s, bad=True)
    with server('oversize', status='too large') as listener, accept(listener) as s:
        upgrade(s)
        s.sendall(frame(b'abc', 2) + b'\x80\x7f' + struct.pack('>Q', 8*1024*1024))


def tls():
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
                    '-subj', '/CN=localhost.invalid', '-addext', 'subjectAltName=IP:127.0.0.1',
                    '-keyout', 'key.pem', '-out', 'cert.pem'], check=True, stderr=subprocess.PIPE)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain('cert.pem', 'key.pem')
    with server('tls', [(.25, -.5, 48000)]) as listener, accept(listener) as s:
        with ctx.wrap_socket(s, server_side=True) as secure:
            upgrade(secure)
            secure.sendall(frame(struct.pack('<hh', 8192, -16384)) + frame(b'', 0x88))
            read_frame(secure, 8)
    for mode in ('wrong-host', 'untrusted'):
        with server(mode, status='TLS handshake failed') as listener, accept(listener) as s:
            try:
                ctx.wrap_socket(s, server_side=True)
            except ssl.SSLError:
                continue
            raise AssertionError(mode + ' was accepted')


start = Path.cwd()
with tempfile.TemporaryDirectory(dir=start) as tmp:
    try:
        os.chdir(tmp)
        {'files': files, 'network': network, 'tls': tls}[sys.argv[2]]()
    finally:
        os.chdir(start)
