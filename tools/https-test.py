#!/usr/bin/env python3
"""make test's HTTPS server (M31a): QEMU runs it for each connection to 10.0.2.100:443 (guestfwd in the Makefile's
QEMU_DEVICES), TLS over stdin and stdout, with tools/tls-test/server.pem (signed by ca.pem, which the image keeps as
/etc/ssl/test-ca.pem: fetch trusts it only through $FETCH_CA). Answers /down with a redirect to
plain HTTP, which fetch must refuse, and any other request with a greeting."""
import os, ssl, sys

here = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'tls-test')
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(os.path.join(here, 'server.pem'), os.path.join(here, 'server.key'))
inc, out = ssl.MemoryBIO(), ssl.MemoryBIO()
tls = ctx.wrap_bio(inc, out, server_side=True)
rd, wr = sys.stdin.fileno(), sys.stdout.fileno()


def flush():
    data = out.read()
    while data:
        data = data[os.write(wr, data):]


def feed(call, *args):  # run a TLS call, supplying input bytes until it stops wanting them
    while True:
        try:
            r = call(*args)
            flush()
            return r
        except ssl.SSLWantReadError:
            flush()
            data = os.read(rd, 4096)
            if not data:
                raise EOFError
            inc.write(data)


try:
    feed(tls.do_handshake)
    request = b''
    while b'\r\n\r\n' not in request:
        request += feed(tls.read, 4096)
    if request.startswith(b'GET /down '):
        feed(tls.write, b'HTTP/1.0 302 Found\r\nLocation: http://10.0.2.100/\r\n\r\n')
    else:
        feed(tls.write, b'HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nhello over TLS\n')
    feed(tls.unwrap)
except (EOFError, ssl.SSLError):
    pass
