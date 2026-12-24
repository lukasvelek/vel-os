#!/usr/bin/env python3
"""A small VNC client for make test-vnc (M55b): raw, ZRLE and Tight JPEG, keys, pointer, clipboard, resizing."""
import socket, struct, time, zlib

KEYS = {"\n": 0xff0d, "\t": 0xff09, "\b": 0xff08}

class Rfb:
    def __init__(self, port, encodings, host="127.0.0.1"):
        self.s = socket.create_connection((host, port), 30)
        self.s.settimeout(60)
        assert self.get(12) == b"RFB 003.008\n"
        self.s.sendall(b"RFB 003.008\n")
        types = self.get(self.get(1)[0])
        assert types == b"\x01", types
        self.s.sendall(b"\x01")
        assert self.get(4) == b"\0\0\0\0"
        self.s.sendall(b"\x01")
        self.w, self.h = struct.unpack(">HH", self.get(4))
        self.get(16)
        self.name = self.get(struct.unpack(">I", self.get(4))[0])
        self.px = bytearray(self.w * self.h * 4)
        self.z = zlib.decompressobj()
        self.clip, self.seen, self.bytes, self.sizes = None, set(), 0, []
        self.s.sendall(struct.pack(">BxH", 2, len(encodings)) + b"".join(struct.pack(">i", e) for e in encodings))
        self.ask(False)

    def get(self, n):
        out = bytearray()
        while len(out) < n:
            part = self.s.recv(n - len(out))
            if not part:
                raise EOFError("the server closed the connection")
            out += part
        self.bytes = getattr(self, "bytes", 0) + n
        return bytes(out)

    def ask(self, incremental=True):
        self.s.sendall(struct.pack(">BBHHHH", 3, incremental, 0, 0, self.w, self.h))

    def key(self, sym, down):
        self.s.sendall(struct.pack(">BBxxI", 4, down, sym))

    def type(self, text):
        for c in text:
            sym = KEYS.get(c, ord(c) if ord(c) < 256 else 0x01000000 + ord(c))
            self.key(sym, 1), self.key(sym, 0)

    def pointer(self, x, y, mask=0):
        self.s.sendall(struct.pack(">BBHH", 5, mask, x, y))

    def click(self, x, y):
        self.pointer(x, y), self.pointer(x, y, 1), self.pointer(x, y)

    def cut(self, text):
        b = text.encode("latin-1")
        self.s.sendall(struct.pack(">BxxxI", 6, len(b)) + b)

    def resize(self, w, h):
        self.s.sendall(struct.pack(">BxHHBxIHHHHI", 251, w, h, 1, 1, 0, 0, w, h, 0))

    def message(self):
        kind = self.get(1)[0]
        if kind == 3:
            self.get(3)
            self.clip = self.get(struct.unpack(">I", self.get(4))[0]).decode("latin-1")
            return
        assert kind == 0, "message type %d" % kind
        self.get(1)
        for _ in range(struct.unpack(">H", self.get(2))[0]):
            x, y, w, h, enc = struct.unpack(">HHHHi", self.get(12))
            self.seen.add(enc)
            if enc == -308:
                self.get(self.get(4)[0] * 16)
                self.sizes.append((x, y, w, h))
                if (w, h) != (self.w, self.h):
                    self.w, self.h, self.px = w, h, bytearray(w * h * 4)
                continue
            assert x + w <= self.w and y + h <= self.h, "a rectangle outside the picture"
            if enc == 0:
                self.blit(x, y, w, h, self.get(w * h * 4))
            elif enc == 16:
                self.zrle(x, y, w, h, self.z.decompress(self.get(struct.unpack(">I", self.get(4))[0])))
            elif enc == 7:
                assert self.get(1)[0] == 0x90
                n = shift = 0
                for i in range(3):
                    b = self.get(1)[0]
                    n |= (b if i == 2 else b & 127) << shift
                    shift += 7
                    if not b & 128:
                        break
                data = self.get(n)
                assert data[:2] == b"\xff\xd8" and data[-2:] == b"\xff\xd9", "not a JPEG file"
                self.jpeg = data
            else:
                raise AssertionError("encoding %d" % enc)
        self.ask()

    def blit(self, x, y, w, h, data):
        for j in range(h):
            at = ((y + j) * self.w + x) * 4
            self.px[at:at + w * 4] = data[j * w * 4:(j + 1) * w * 4]

    def zrle(self, x, y, w, h, d):
        at = 0
        for ty in range(0, h, 64):
            for tx in range(0, w, 64):
                tw, th = min(64, w - tx), min(64, h - ty)
                kind = d[at]; at += 1
                n = tw * th
                if kind == 0:
                    out = b"".join(d[at + 3 * i:at + 3 * i + 3] + b"\0" for i in range(n)); at += 3 * n
                elif kind == 1:
                    out = (d[at:at + 3] + b"\0") * n; at += 3
                elif kind <= 16:
                    pal = [d[at + 3 * i:at + 3 * i + 3] + b"\0" for i in range(kind)]; at += 3 * kind
                    bits = 1 if kind == 2 else 2 if kind <= 4 else 4
                    rows = []
                    for _ in range(th):
                        row = d[at:at + (tw * bits + 7) // 8]; at += len(row)
                        rows += [pal[row[i * bits // 8] >> (8 - bits - i * bits % 8) & (1 << bits) - 1] for i in range(tw)]
                    out = b"".join(rows)
                else:
                    assert kind == 128, "ZRLE tile type %d" % kind
                    parts, have = [], 0
                    while have < n:
                        c = d[at:at + 3] + b"\0"; at += 3
                        run = 1
                        while d[at] == 255:
                            run += 255; at += 1
                        run += d[at]; at += 1
                        parts.append(c * run); have += run
                    assert have == n
                    out = b"".join(parts)
                self.blit(x + tx, y + ty, tw, th, out)
        assert at == len(d), "%d bytes left in a ZRLE rectangle" % (len(d) - at)

    def run(self, seconds, until=None):
        """handles messages for that long, or until until() is true (checked after each and once a quarter second)"""
        end = time.time() + seconds
        while time.time() < end:
            if until and until():
                return True
            self.s.settimeout(0.25)
            try:
                first = self.s.recv(1, socket.MSG_PEEK)
            except TimeoutError:
                continue
            finally:
                self.s.settimeout(60)
            if not first:
                raise EOFError("the server closed the connection")
            self.message()
        return bool(until and until())

    def png(self, path):
        rows = b"".join(b"\0" + b"".join(bytes((self.px[i + 2], self.px[i + 1], self.px[i])) for i in
                        range(y * self.w * 4, (y + 1) * self.w * 4, 4)) for y in range(self.h))
        chunk = lambda t, b: struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b))
        with open(path, "wb") as f:
            f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", self.w, self.h, 8, 2, 0, 0, 0))
                    + chunk(b"IDAT", zlib.compress(rows, 1)) + chunk(b"IEND", b""))
