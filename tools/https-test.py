#!/usr/bin/env python3
"""make test's HTTPS server (M31a): QEMU runs it for each connection to 10.0.2.100:443 (guestfwd in the Makefile's
QEMU_DEVICES), TLS over stdin and stdout, with tools/tls-test/server.pem (signed by ca.pem, which the image keeps as
/etc/ssl/test-ca.pem: fetch trusts it only through $FETCH_CA). Answers /down with a redirect to
plain HTTP, which fetch must refuse, /git/ with a git repository of one commit, and any other request with a greeting."""
import os, ssl, subprocess, sys, tempfile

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


def git(request):  # git's own server side, on a repository made anew for each connection: fixed dates, so always the same commit
    head, _, body = request.partition(b'\r\n\r\n')
    lines = head.decode().split('\r\n')
    method, target = lines[0].split()[:2]
    fields = {k.lower(): v.strip() for k, v in (line.split(':', 1) for line in lines[1:])}
    while len(body) < int(fields.get('content-length', 0)):
        body += feed(tls.read, 4096)
    path, _, query = target.partition('?')
    with tempfile.TemporaryDirectory() as root:
        env = {'PATH': os.environ['PATH'], 'HOME': root, 'GIT_CONFIG_NOSYSTEM': '1', 'GIT_AUTHOR_DATE': '1700000000 +0000', 'GIT_COMMITTER_DATE': '1700000000 +0000',
               'GIT_PROJECT_ROOT': root, 'GIT_HTTP_EXPORT_ALL': '1', 'REQUEST_METHOD': method, 'PATH_INFO': path[len('/git'):], 'QUERY_STRING': query,
               'CONTENT_TYPE': fields.get('content-type', ''), 'CONTENT_LENGTH': str(len(body)), 'HTTP_CONTENT_ENCODING': fields.get('content-encoding', ''),
               'GIT_PROTOCOL': fields.get('git-protocol', '')}
        subprocess.run('git init -q -b main work && cd work && echo over TLS > file && git add file && git -c user.name=t -c user.email=t@velos commit -q -m first'
                       ' && git clone -q --bare . ../repo.git', shell=True, check=True, cwd=root, env=env, stdout=subprocess.DEVNULL)
        r = subprocess.run(['git', 'http-backend'], input=body, stdout=subprocess.PIPE, env=env).stdout
    head, _, body = r.partition(b'\r\n\r\n')
    status = b'200 OK'
    if head.startswith(b'Status: '):
        status, _, head = head[len(b'Status: '):].partition(b'\r\n')
    return b'HTTP/1.1 %s\r\n%s\r\nContent-Length: %d\r\nConnection: close\r\n\r\n' % (status, head, len(body)) + body


try:
    feed(tls.do_handshake)
    request = b''
    while b'\r\n\r\n' not in request:
        request += feed(tls.read, 4096)
    if request.startswith(b'GET /down '):
        feed(tls.write, b'HTTP/1.0 302 Found\r\nLocation: http://10.0.2.100/\r\n\r\n')
    elif request.split(b' ')[1].startswith(b'/git/'):
        feed(tls.write, git(request))
    else:
        feed(tls.write, b'HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nhello over TLS\n')
    feed(tls.unwrap)
except (EOFError, ssl.SSLError):
    pass
