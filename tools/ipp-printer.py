#!/usr/bin/env python3
"""make test's printer (M43): an IPP Everywhere printer, as small as will do, at 10.0.2.101:631 (the Makefile's
guestfwd runs this for each connection, with the connection on stdin and stdout). It answers Print-Job (keeps the
document as SPOOL/job-N.pdf), Get-Jobs and Get-Printer-Attributes. A job is "processing" for its first 3 seconds and
"completed" after, so lpstat sees it until it is done.

Usage: ipp-printer.py SPOOL"""
import os, struct, sys, time

spool = sys.argv[1]
os.makedirs(spool, exist_ok=True)
inp, out = sys.stdin.buffer, sys.stdout.buffer

def reply_http(body):
    out.write(b'HTTP/1.1 200 OK\r\nContent-Type: application/ipp\r\nContent-Length: %d\r\nConnection: close\r\n\r\n' % len(body))
    out.write(body)
    out.flush()

# the HTTP request: headers, then Content-Length bytes
length = 0
while True:
    line = inp.readline()
    if not line or line in (b'\r\n', b'\n'):
        break
    k, _, v = line.decode('latin-1').partition(':')
    if k.strip().lower() == 'content-length':
        length = int(v.strip())
data = inp.read(length)
if len(data) < 8:
    sys.exit(0)

version, op, request_id = data[0:2], struct.unpack('>H', data[2:4])[0], struct.unpack('>I', data[4:8])[0]
attrs, i, name = {}, 8, ''
while i < len(data):
    tag = data[i]
    i += 1
    if tag == 0x03:
        break
    if tag < 0x10:
        continue
    nl = struct.unpack('>H', data[i:i + 2])[0]
    i += 2
    if nl:
        name = data[i:i + nl].decode()
    i += nl
    vl = struct.unpack('>H', data[i:i + 2])[0]
    i += 2
    attrs.setdefault(name, data[i:i + vl])
    i += vl
document = data[i:]

def attr(tag, name, value):
    if isinstance(value, int):
        value = struct.pack('>i', value)
    elif isinstance(value, str):
        value = value.encode()
    return bytes([tag]) + struct.pack('>H', len(name)) + name.encode() + struct.pack('>H', len(value)) + value

def response(status, groups):
    body = b'\x02\x00' + struct.pack('>HI', status, request_id) + b'\x01'
    body += attr(0x47, 'attributes-charset', 'utf-8') + attr(0x48, 'attributes-natural-language', 'en')
    for tag, items in groups:
        body += bytes([tag]) + b''.join(items)
    return body + b'\x03'

def jobs():
    found = []
    for f in sorted(os.listdir(spool)):
        if f.startswith('job-') and f.endswith('.name'):
            n = int(f[4:-5])
            with open(os.path.join(spool, f)) as fh:
                found.append((n, fh.read(), os.path.getmtime(os.path.join(spool, f))))
    return found

def job_attrs(n, job_name, at):
    state = 5 if time.time() - at < 3 else 9  # processing, then completed
    return [attr(0x21, 'job-id', n), attr(0x45, 'job-uri', 'ipp://10.0.2.101:631/jobs/%d' % n),
            attr(0x23, 'job-state', state), attr(0x42, 'job-name', job_name)]

if op == 0x0002:  # Print-Job
    if attrs.get('document-format', b'application/pdf') != b'application/pdf' or not document.startswith(b'%PDF-'):
        reply_http(response(0x040A, []))  # client-error-document-format-not-supported
        sys.exit(0)
    n = max([j[0] for j in jobs()] + [0]) + 1
    with open(os.path.join(spool, 'job-%d.pdf' % n), 'wb') as f:
        f.write(document)
    with open(os.path.join(spool, 'job-%d.name' % n), 'w') as f:
        f.write(attrs.get('job-name', b'untitled').decode())
    reply_http(response(0, [(0x02, job_attrs(n, attrs.get('job-name', b'untitled').decode(), time.time()))]))
elif op == 0x000A:  # Get-Jobs
    which = attrs.get('which-jobs', b'not-completed')
    groups = []
    for n, job_name, at in jobs():
        a = job_attrs(n, job_name, at)
        if which == b'completed' or which == b'all' or (which == b'not-completed' and time.time() - at < 3):
            groups.append((0x02, a))
    reply_http(response(0, groups))
elif op == 0x000B:  # Get-Printer-Attributes
    reply_http(response(0, [(0x04, [attr(0x42, 'printer-name', 'make test'), attr(0x23, 'printer-state', 3),
                                    attr(0x49, 'document-format-supported', 'application/pdf')])]))
else:
    reply_http(response(0x0501, []))  # server-error-operation-not-supported
