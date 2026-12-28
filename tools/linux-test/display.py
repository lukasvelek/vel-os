# make test-linux (M50c): as a Wayland and a PulseAudio program, straight on their sockets: /bin/linux and /bin/pulsed answer.
# Run by `linux python3 /test/display.py` in a window server
import mmap, os, socket, struct, subprocess, sys, time

bad = 0
def check(what, ok):
    global bad
    bad += not ok
    print("linux: display:", what, "ok" if ok else "FAILED")

class Wayland:
    def __init__(self):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.settimeout(20)
        self.s.connect(os.path.join(os.environ["XDG_RUNTIME_DIR"], os.environ["WAYLAND_DISPLAY"]))
        self.data, self.last, self.seen = b"", 1, []

    def new(self):
        self.last += 1
        return self.last

    def send(self, obj, op, *args, fd=None):
        body = b""
        for a in args:
            if isinstance(a, str):
                a = a.encode() + b"\0"
                body += struct.pack("<I", len(a)) + a + bytes(-len(a) % 4)
            else:
                body += struct.pack("<I", a & 0xFFFFFFFF)
        msg = struct.pack("<II", obj, (8 + len(body)) << 16 | op) + body
        if fd is None:
            self.s.sendall(msg)
        else:
            socket.send_fds(self.s, [msg], [fd])

    def until(self, obj, op): # the arguments of the first such event, now or later; the others stay in seen
        while True:
            for i, (o, p, args) in enumerate(self.seen):
                if (o, p) == (obj, op):
                    del self.seen[i]
                    return args
            while len(self.data) < 8 or len(self.data) < struct.unpack_from("<I", self.data, 4)[0] >> 16:
                got = self.s.recv(4096)
                if not got:
                    raise EOFError("the display server hung up")
                self.data += got
            o, x = struct.unpack_from("<II", self.data)
            if o == 1 and x & 0xFFFF == 0:
                raise RuntimeError(self.data[:x >> 16])
            self.seen.append((o, x & 0xFFFF, self.data[8:x >> 16]))
            self.data = self.data[x >> 16:]

    def sync(self):
        cb = self.new()
        self.send(1, 0, cb)
        self.until(cb, 0)

def window():
    w = Wayland()
    registry = w.new()
    w.send(1, 1, registry)
    w.sync()
    ids = {}
    for o, op, args in w.seen:
        name, n = struct.unpack_from("<II", args)
        interface = args[8:8 + n - 1].decode()
        if (o, op) == (registry, 0) and interface in ("wl_compositor", "wl_shm", "xdg_wm_base"):
            ids[interface] = w.new()
            w.send(registry, 0, name, interface, 1, ids[interface])
    w.seen = []
    surface, xdg, top, pool, buffer, frame = (w.new() for _ in range(6))
    w.send(ids["wl_compositor"], 0, surface)
    w.send(ids["xdg_wm_base"], 2, xdg, surface)
    w.send(xdg, 1, top)
    w.send(top, 2, "display.py")
    w.send(surface, 6)
    w.send(xdg, 4, struct.unpack("<I", w.until(xdg, 0))[0])
    fd = os.memfd_create("buffer")
    os.truncate(fd, 200 * 100 * 4)
    mmap.mmap(fd, 200 * 100 * 4)[:] = b"\x20\x40\x60\xff" * 20000
    w.send(ids["wl_shm"], 0, pool, 200 * 100 * 4, fd=fd)
    w.send(pool, 0, buffer, 0, 200, 100, 800, 0)
    def draw(callback):
        w.send(surface, 1, buffer, 0, 0)
        w.send(surface, 2, 0, 0, 200, 100)
        w.send(surface, 3, callback)
        w.send(surface, 6)
    draw(frame)
    w.until(frame, 0)
    w.until(buffer, 0)
    check("a window with one frame", True)
    return w, fd, draw

w, fd, draw = window()
os.truncate(fd, 0) # a program that takes its memory away hurts only itself
draw(w.new())
try:
    w.sync()
except (EOFError, ConnectionError, RuntimeError):
    pass
window()
check("the server outlives a buffer that shrank", True)

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(20)
s.connect(os.environ["PULSE_SERVER"].removeprefix("unix:"))
def command(what, tag, more=b""):
    body = b"L" + struct.pack(">I", what) + b"L" + struct.pack(">I", tag) + more
    s.sendall(struct.pack(">IIIII", len(body), 0xFFFFFFFF, 0, 0, 0) + body)
    head = s.recv(20, socket.MSG_WAITALL)
    return s.recv(struct.unpack_from(">I", head)[0], socket.MSG_WAITALL)
auth = command(8, 1, b"L" + struct.pack(">I", 32) + b"x" + struct.pack(">I", 256) + bytes(256))
info = command(20, 2)
check("the sound server says who it is", auth[:10] == b"L\0\0\0\x02L\0\0\0\x01" and b"tpulsed\0" in info)

# how much a program may send, as libpulse counts it: what was asked for less what it sent, which may be more than that (ALSA's plugin)
REQUEST, UNDERFLOWED = 61, 63
def u32(*v): return b"".join(b"L" + struct.pack(">I", x) for x in v)
def stream(target, prebuf, minreq): # 16-bit mono at 44.1 kHz; its channel, and the bytes asked for
    r = command(3, 3, b"ttest\0a" + struct.pack(">BBI", 3, 1, 44100) + b"m\1\0" + u32(0xFFFFFFFF) + b"N" + u32(0xFFFFFFFF) + b"0"
                + u32(target, prebuf, minreq, 0) + b"v\1" + struct.pack(">I", 65536))
    return struct.unpack_from(">I", r, 11)[0], struct.unpack_from(">I", r, 21)[0]
def play(channel, n):
    s.sendall(struct.pack(">IIIII", n, channel, 0, 0, 0) + bytes(n))
def played(): # the bytes asked for until the stream ran dry; None if it never does
    asked = 0
    try:
        while True:
            n = struct.unpack(">I", s.recv(20, socket.MSG_WAITALL)[:4])[0]
            p = s.recv(n, socket.MSG_WAITALL)
            what = struct.unpack_from(">I", p, 1)[0]
            if what == UNDERFLOWED:
                return asked
            if what == REQUEST:
                asked += struct.unpack_from(">I", p, 16)[0]
    except TimeoutError:
        return None
soundd = subprocess.Popen(["/bin/soundd"]) # the test boot starts none
for _ in range(100):
    if os.path.exists(os.environ.get("SOUND_SOCKET", "/tmp/sound")):
        break
    time.sleep(0.1)
channel, asked = stream(35280, 8820, 8820)
play(channel, 35280)
play(channel, 35280)
more = played()
check("a program that sent more than it was asked for is asked again", more is not None and asked + more - 70560 > 0)
command(4, 4, u32(channel))
channel, _ = stream(44100, 44100, 4410)
command(43, 5, u32(channel)) # play at once what comes
play(channel, 8820)
check("a short sound plays without filling the buffer", played() is not None)
soundd.kill()
soundd.wait()
print("linux: display:", bad, "failed")
sys.exit(bad != 0)
