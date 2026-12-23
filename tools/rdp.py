#!/usr/bin/env python3
"""A small Remote Desktop client for make test-rdp (M55c): TLS, planar bitmaps, keys, pointer, clipboard, resizing.
It checks what Windows' client would reject: lengths, order of the packets, bitmaps outside the desktop."""
import select, socket, ssl, struct, time
from rfb import Rfb

SCAN = {c: (i, s) for row, start in (("1234567890-=", 2), ("qwertyuiop[]", 16), ("asdfghjkl;'`", 30), ("\\zxcvbnm,./", 43), ("\t", 15), ("\n", 28), (" ", 57), ("\b", 14))
        for i, c, s in ((start + k, c, False) for k, c in enumerate(row))}
SCAN |= {b: (SCAN[a][0], True) for a, b in zip("1234567890-=[];'`\\,./abcdefghijklmnopqrstuvwxyz", '!@#$%^&*()_+{}:"~|<>?ABCDEFGHIJKLMNOPQRSTUVWXYZ')}

def ber(n): return b"\x82" + struct.pack(">H", n)

class Rdp:
    def __init__(self, port, w, h, host="127.0.0.1"):
        s = socket.create_connection((host, port), 30)
        s.settimeout(60)
        s.sendall(bytes([3, 0, 0, 19 + 24, 14 + 24, 0xe0, 0, 0, 0, 0, 0]) + b"Cookie: mstshash=tester\r\n"[:24] + struct.pack("<BBHI", 1, 0, 8, 3))
        head = s.recv(4, socket.MSG_WAITALL)
        rest = s.recv(struct.unpack(">H", head[2:])[0] - 4, socket.MSG_WAITALL)
        assert rest[1] == 0xd0 and rest[7] == 2 and struct.unpack("<I", rest[11:15])[0] == 1, "TLS was not chosen: %r" % rest
        ctx = ssl.create_default_context(); ctx.check_hostname = False; ctx.verify_mode = ssl.CERT_NONE
        self.s = ctx.wrap_socket(s)
        self.cert = self.s.getpeercert(True)
        self.buf, self.bytes, self.w, self.h = b"", 0, w, h
        self.rects, self.sizes, self.clip, self.offered, self.disp, self.vc, self.ready = 0, [], None, None, False, {}, False
        self.raw = self.rle = 0
        self.wave, self.sound = None, bytearray()
        self.px = bytearray(w * h * 4)
        core = struct.pack("<IHHHHII", 0x00080004, w, h, 0xca01, 0xaa03, 0x409, 19041) + "tester".encode("utf-16le").ljust(32, b"\0") \
            + struct.pack("<III", 4, 0, 12) + bytes(64) + struct.pack("<HHIHHH", 0xca01, 1, 0, 24, 15, 0x2 | 0x1) + bytes(64) + struct.pack("<BxI", 6, 1)
        net = struct.pack("<I", 4) + b"rdpdr\0\0\0" + bytes(4) + b"cliprdr\0" + bytes(4) + b"drdynvc\0" + bytes(4) + b"rdpsnd\0\0" + bytes(4)
        blocks = b"".join(struct.pack("<HH", t, len(b) + 4) + b for t, b in ((0xc001, core), (0xc002, struct.pack("<II", 0, 0)), (0xc003, net)))
        gcc = b"\0\x08\0\x10\0\x01\xc0\0Duca" + struct.pack(">H", 0x8000 | len(blocks)) + blocks
        gcc = b"\0\x05\0\x14\x7c\0\x01" + struct.pack(">H", 0x8000 | len(gcc)) + gcc
        dom = lambda a, b, c, e: b"\x30\x1a" + b"\2\1" + bytes([a]) + b"\2\1" + bytes([b]) + b"\2\1\0\2\1\1\2\1\0\2\1\1\2\3\0\xff" + bytes([c]) + b"\2\1" + bytes([e])
        body = b"\4\1\1\4\1\1\1\1\xff" + dom(34, 2, 0xff, 2) + dom(1, 1, 0x20, 2) + dom(255, 255, 0xff, 2) + b"\4" + ber(len(gcc)) + gcc
        self.x224(b"\x7f\x65" + ber(len(body)) + body)
        p = self.mcs()
        assert p[:3] == b"\x7f\x66\x82" and struct.unpack(">H", p[3:5])[0] == len(p) - 5, "MCS connect response"
        at = p.index(b"McDn") + 4
        assert struct.unpack(">H", p[at:at + 2])[0] & 0x7fff == len(p) - at - 2, "the server's data length"
        at += 2
        self.ids = None
        while at < len(p):
            t, n = struct.unpack("<HH", p[at:at + 4])
            if t == 0x0c03:
                self.io, count = struct.unpack("<HH", p[at + 4:at + 8])
                self.ids = struct.unpack("<%dH" % count, p[at + 8:at + 8 + 2 * count])
            at += n
        assert at == len(p) and len(self.ids) == 4, "the server's data blocks"
        self.x224(b"\x04\x01\0\x01\0"), self.x224(b"\x28")
        p = self.mcs()
        assert p[:2] == b"\x2e\0" and len(p) == 4
        self.user = struct.unpack(">H", p[2:])[0]
        for c in (self.user + 1001, self.io) + self.ids:
            self.x224(b"\x38" + struct.pack(">HH", self.user, c))
            assert self.mcs() == b"\x3e\0" + struct.pack(">HHH", self.user, c, c), "joining a channel"
        self.send(self.io, struct.pack("<HHIIHHHHH", 0x40, 0, 0, 0x33, 0, 0, 0, 0, 0) + bytes(10))

    def x224(self, b): self.s.sendall(struct.pack(">BxH", 3, len(b) + 7) + b"\x02\xf0\x80" + b)
    def send(self, channel, b): self.x224(b"\x64" + struct.pack(">HHBH", self.user, channel, 0x70, 0x8000 | len(b)) + b)
    def share(self, kind, b):
        self.send(self.io, struct.pack("<HHHIBBHBBH", len(b) + 18, 0x17, self.user + 1001, self.id, 0, 1, len(b) + 18, kind, 0, 0) + b)
    def fast(self, events):
        for e in events:
            self.s.sendall(bytes([1 << 2, 2 + len(e)]) + e)

    def whole(self): # the length of the packet at the start of buf, 0: not all there
        b = self.buf
        if len(b) < 4: return 0
        n = struct.unpack(">H", b[2:4])[0] if b[0] == 3 else (b[1] & 127) << 8 | b[2] if b[1] & 128 else b[1]
        return n if len(b) >= n else 0

    def packet(self):
        while True:
            n = self.whole()
            if n:
                b, self.buf = self.buf[:n], self.buf[n:]
                return b
            part = self.s.recv(65536)
            if not part:
                raise EOFError("the server closed the connection")
            self.bytes += len(part)
            self.buf += part

    def mcs(self):
        p = self.packet()
        assert p[0] == 3 and p[4:7] == b"\x02\xf0\x80", p[:8]
        return p[7:]

    def message(self):
        p = self.packet()
        if p[0] != 3:
            assert self.ready, "a screen update before the client was ready"
            return self.update(p[3 if p[1] & 128 else 2:])
        p = p[7:]
        assert p[0] == 0x68, "MCS %02x" % p[0]
        channel, n = struct.unpack(">H", p[3:5])[0], struct.unpack(">H", p[6:8])[0] & 0x7fff
        p = p[8:]
        assert n == len(p), "MCS data length"
        if channel != self.io:
            return self.on_vc(channel, p)
        if p[:2] == b"\x80\0":
            assert p[4:8] == b"\xff\x03\x10\0" and struct.unpack("<I", p[8:12])[0] == 7, "licence"
            return
        total, kind, _ = struct.unpack("<HHH", p[:6])
        assert total == len(p), "a share PDU of %d says %d" % (len(p), total)
        kind &= 15
        if kind == 1:
            self.demand(p)
        elif kind == 6:
            self.ready = False
        elif kind == 7 and p[14] == 40:
            self.ready = True

    def demand(self, p):
        self.id, name, caps, = struct.unpack("<IHH", p[6:14])
        at = 14 + name
        assert at + caps + 4 == len(p), "the capabilities' length"
        count = struct.unpack("<H", p[at:at + 2])[0]
        at += 4
        for _ in range(count):
            t, n = struct.unpack("<HH", p[at:at + 4])
            assert (t, n) in ((1, 24), (2, 28), (3, 88), (8, 10), (13, 88), (20, 12), (9, 8), (14, 8)), (t, n)
            if t == 2:
                bpp, _, _, _, self.w, self.h = struct.unpack("<6H", p[at + 4:at + 16])
                assert bpp == 32
            at += n
        assert at + 4 == len(p)
        self.sizes.append((self.w, self.h))
        self.px = bytearray(self.w * self.h * 4)
        self.send(self.io, struct.pack("<HHHIHHH", 6 + 4 + 2 + 2 + 2 + 4 + 4, 0x13, self.user + 1001, self.id, 1002, 4, 4) + b"tst\0" + struct.pack("<HH", 0, 0))
        self.share(31, struct.pack("<HH", 1, 1002)), self.share(20, struct.pack("<HHI", 4, 0, 0)), self.share(20, struct.pack("<HHI", 1, 0, 0))
        self.share(39, struct.pack("<HHHH", 0, 0, 3, 50))

    def update(self, p):
        while p:
            code, n = p[0], struct.unpack("<H", p[1:3])[0]
            assert code in (1, 5) and 3 + n <= len(p), "update %d" % code
            if code == 1:
                kind, rects = struct.unpack("<HH", p[3:7])
                assert kind == 1
                at = 7
                for _ in range(rects):
                    x, y, x1, y1, w, h, bpp, flags, size = struct.unpack("<9H", p[at:at + 18])
                    assert x1 < self.w and y1 < self.h and w % 4 == 0 and 0 <= w - (x1 - x + 1) < 4 and h == y1 - y + 1 and bpp == 32 and flags == 0x401, (x, y, x1, y1, w, h, bpp, flags)
                    self.bitmap(x, y, x1 - x + 1, w, h, p[at + 18:at + 18 + size])
                    self.rects += 1
                    at += 18 + size
                assert at == 3 + n, "the bitmaps' length"
            p = p[3 + n:]

    def bitmap(self, x, y, show, w, h, d):
        assert d[0] in (0x20, 0x30)
        planes, at = [], 1
        if d[0] == 0x20:
            assert len(d) == 2 + 3 * w * h
            planes = [d[1 + i * w * h:1 + (i + 1) * w * h] for i in range(3)]
            self.raw += 1
        else:
            for _ in range(3):
                out, above = bytearray(), None
                for j in range(h):
                    row, last = bytearray(), 0
                    while len(row) < w:
                        c = d[at]; at += 1
                        run, raw = c & 15, c >> 4
                        if run == 1: run, raw = 16 + raw, 0
                        elif run == 2: run, raw = 32 + raw, 0
                        if raw: row += d[at:at + raw]; at += raw; last = row[-1]
                        row += bytes([last]) * run
                    assert len(row) == w, "a run past the end of the line"
                    if above is not None:
                        row = bytearray(((-(v >> 1) - 1 if v & 1 else v >> 1) + a) & 255 for v, a in zip(row, above))
                    out += row; above = row
                planes.append(out)
            assert at == len(d), "%d bytes left in a bitmap" % (len(d) - at)
            self.rle += 1
        line = bytearray(show * 4)
        for j in range(h):
            o = j * w
            line[0::4], line[1::4], line[2::4] = planes[2][o:o + show], planes[1][o:o + show], planes[0][o:o + show]
            to = ((y + h - 1 - j) * self.w + x) * 4
            self.px[to:to + show * 4] = line

    # the virtual channels: the clipboard and the display control
    def send_vc(self, channel, b):
        for at in range(0, len(b), 1600):
            self.send(channel, struct.pack("<II", len(b), (at == 0) | (at + 1600 >= len(b)) << 1) + b[at:at + 1600])
    def on_vc(self, channel, p):
        n, flags = struct.unpack("<II", p[:8])
        b = self.vc[channel] = (b"" if flags & 1 else self.vc[channel]) + p[8:]
        if not flags & 2: return
        assert len(b) == n, "a virtual channel's message"
        if channel == self.ids[1]:
            kind, ok, size = struct.unpack("<HHI", b[:8])
            assert size == len(b) - 8
            if kind == 1:
                self.send_vc(channel, struct.pack("<HHIHHHHII", 7, 0, 16, 1, 0, 1, 12, 2, 2) + struct.pack("<HHI", 2, 0, 0)[:0])
                self.send_vc(channel, struct.pack("<HHI", 2, 0, 0))
            elif kind == 2:
                self.send_vc(channel, struct.pack("<HHI", 3, 1, 0))
                assert b[8:] == struct.pack("<IH", 13, 0), b[8:]
                self.send_vc(channel, struct.pack("<HHII", 4, 0, 4, 13))
            elif kind == 4:
                t = self.offered.replace("\n", "\r\n").encode("utf-16le") + b"\0\0"
                self.send_vc(channel, struct.pack("<HHI", 5, 1, len(t)) + t)
            elif kind == 5:
                self.clip = b[8:].decode("utf-16le").rstrip("\0").replace("\r\n", "\n")
        elif channel == self.ids[3]:
            if self.wave is not None: # the rest of a piece of sound
                size, head, self.wave = self.wave[0], self.wave[1], None
                assert b[:4] == bytes(4) and len(b) == size - 8, "a wave of %d bytes instead of %d" % (len(b), size - 8)
                self.sound += head[8:] + b[4:]
                self.send_vc(channel, struct.pack("<BBHHBB", 5, 0, 4, *struct.unpack("<H", head[:2]), head[4], 0))
            elif b[0] == 7:
                size, count = struct.unpack("<H", b[2:4])[0], struct.unpack("<H", b[18:20])[0]
                assert size == len(b) - 4 and count == 1 and struct.unpack("<HHIIHHH", b[24:42]) == (1, 2, 48000, 192000, 4, 16, 0), b
                self.send_vc(channel, struct.pack("<BBHIIIHHBHB", 7, 0, 38, 1, 0, 0, 0, 1, 0, 6, 0) + b[24:42])
            else:
                assert b[0] == 2 and len(b) == 16
                self.wave = struct.unpack("<H", b[2:4])[0], b[4:]
        elif channel == self.ids[2]:
            if b[0] == 0x50: self.send_vc(channel, b"\x50\0\1\0")
            elif b[0] == 0x10:
                assert b[2:] == b"Microsoft::Windows::RDS::DisplayControl\0"
                self.send_vc(channel, b"\x10" + b[1:2] + bytes(4))
            elif b[0] == 0x30:
                assert struct.unpack("<IIIII", b[2:]) == (5, 20, 1, 1920, 1200)
                self.disp = True
    def cut(self, text):
        self.offered = text
        self.send_vc(self.ids[1], struct.pack("<HHI", 2, 0, 6 + 4 + 14) + struct.pack("<IH", 13, 0) + struct.pack("<I", 0xc009) + "Rich T".encode("utf-16le") + b"\0\0")
    def resize(self, w, h):
        self.send_vc(self.ids[2], b"\x30\1" + struct.pack("<IIII", 2, 56, 40, 1) + struct.pack("<IiiIIIIIII", 1, 0, 0, w, h, 0, 0, 0, 100, 100))

    # input
    def key(self, code, extended=False):
        x = 2 if extended else 0
        self.fast([bytes([x, code]), bytes([x | 1, code])])
    def type(self, text):
        for c in text:
            if c in SCAN:
                code, shift = SCAN[c]
                self.fast(([b"\0\x2a"] if shift else []) + [bytes([0, code]), bytes([1, code])] + ([b"\1\x2a"] if shift else []))
            else: # Unicode, as a phone's keyboard sends it
                self.fast([struct.pack("<BH", 0x80, ord(c)), struct.pack("<BH", 0x81, ord(c))])
    def pointer(self, x, y, flags=0x800): self.fast([struct.pack("<BHHH", 0x20, flags, x, y)])
    def click(self, x, y): self.pointer(x, y), self.pointer(x, y, 0x9000), self.pointer(x, y, 0x1000)

    png = Rfb.png
    def run(self, seconds, until=None): # as Rfb's
        end = time.time() + seconds
        while time.time() < end:
            if until and until():
                return True
            if self.whole() or self.s.pending() or select.select([self.s], [], [], 0.25)[0]:
                self.message()
        return bool(until and until())
