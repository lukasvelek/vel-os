#!/usr/bin/env python3
"""make test-rdp's checks (M55c). usage: rdp-test.py PORT DIR SSH-COMMAND..."""
import hashlib, socket, struct, subprocess, sys, time
from rdp import Rdp

port, out, ssh = int(sys.argv[1]), sys.argv[2], sys.argv[3:]
def on(cmd): return subprocess.run(ssh + ["dash"], input=cmd, capture_output=True, text=True, timeout=40).stdout
def ok(cond, what):
    print(("PASS " if cond else "FAIL ") + what, flush=True)
    if not cond:
        for name in "vw":
            if name in globals(): globals()[name].png(out + "/failed-%s.png" % name)
        sys.exit(1)
def colours(v): return len(set(v.px[i:i + 4].hex() for i in range(0, len(v.px), 4004)))
def login(v, user, password):
    ok(v.run(60, lambda: v.ready and colours(v) > 4), "the login screen shows")
    before = -1
    while before != v.rects: # keys typed before its window is there, and still, are lost
        before = v.rects
        v.run(2)
    v.type(user + "\n" + password + "\n")

s = socket.create_connection(("127.0.0.1", port), 30) # an old client without TLS
s.sendall(bytes([3, 0, 0, 11, 6, 0xe0, 0, 0, 0, 0, 0]))
ok(s.recv(100)[11:12] == b"\3", "a client that cannot do TLS is refused")

v = Rdp(port, 1152, 864)
login(v, "user", "wrong")
before = v.rects
v.run(4)
v.png(out + "/greeter.png")
ok(v.rects > before + 5, "typing shows on the login screen (%d new bitmaps)" % (v.rects - before))
ok(v.sizes == [(1152, 864)], "the login screen, under TLS, in the client window's size")
ok(on("cat /run/rdp-fingerprint") == hashlib.sha1(v.cert).hexdigest().upper(), "with the certificate Settings shows")
ok(not on("ps").count(" panel"), "a wrong password starts no session")
v.type("user\n")
start, before = time.time(), v.rects
ok(v.run(25, lambda: time.time() - start > 10 and v.rects > before + 60), "logging in (%d new bitmaps)" % (v.rects - before))
v.png(out + "/desktop.png")
ok(v.run(20, lambda: v.px[(25 * v.w + v.w - 5) * 4:][:3] == v.px[(25 * v.w + 300) * 4:][:3]), "the panel is as wide as the window")
v.type("dash\n"); v.run(2)
v.type("echo 'It works: žluťoučký {kůň}' >/tmp/typed; sleep 1234 &\n"); v.run(3)
v.png(out + "/typed.png")
ok(on("cat /tmp/typed") == "It works: žluťoučký {kůň}\n", "keys by scancode, and characters by their number")
v.run(2)
v.cut("z Windows: žluťoučký\n漢字 😀")
v.run(2)
ok(on("cat /tmp/clipboard-1000") == "z Windows: žluťoučký\n漢字 😀", "the client's clipboard arrives, in Unicode")
on("printf 'z VEL OS: kůň\\n漢字 😀' > /tmp/clipboard-1000")
ok(v.run(5, lambda: v.clip == "z VEL OS: kůň\n漢字 😀"), "and VEL OS's goes to the client: %r" % v.clip)
v.click(20, 12)
before = v.rects
ok(v.run(5, lambda: v.rects > before + 10), "a click opens the vel menu")
v.run(1); v.png(out + "/menu.png"); v.key(1); v.run(1)
on("""cat >/tmp/tone.py <<'END'
import glob, math, socket, struct
s = socket.socket(socket.AF_UNIX); s.connect(glob.glob("/run/user/1000/sound-*")[0])
for i in range(47): # a second of 440 Hz
    d = b"".join(struct.pack("<hh", v, v) for v in (int(8000 * math.sin(2 * math.pi * 440 * (i * 1024 + k) / 48000)) for k in range(1024)))
    s.sendall(struct.pack("<II", 0, len(d)) + d)
END
python3 /tmp/tone.py >/tmp/tone.log 2>&1 &""")
def tone(): # how many times the wave crosses zero in a second of it
    left = struct.unpack("<%dh" % (len(v.sound) // 2), v.sound)[0::2]
    loud = [i for i, s in enumerate(left) if abs(s) > 500]
    print("     %d samples came; %s" % (len(left), on("cat /tmp/tone.log")))
    part = left[loud[0]:loud[-1]] if loud else []
    return len(part) / 48000, sum(1 for a, b in zip(part, part[1:]) if (a < 0) != (b < 0)) / max(len(part) / 48000, 0.01) / 2
v.run(12, lambda: len(v.sound) > 170000); v.run(2)
seconds, hertz = tone()
ok(0.9 < seconds < 1.1 and 430 < hertz < 450, "a program's sound is heard at the client: %.2f s of %d Hz" % (seconds, hertz))
ok(v.disp, "the client may ask for another size")
v.resize(1366, 768)
ok(v.run(10, lambda: v.ready and v.sizes[-1] == (1366, 768) and colours(v) > 4), "the desktop follows the window")
v.run(3); v.png(out + "/resized.png")
before = v.bytes; v.run(3)
ok(v.bytes - before < 200000, "a still desktop sends next to nothing (%d bytes in 3 s)" % (v.bytes - before))
ok(v.rle > v.raw, "most bitmaps are compressed (%d of %d)" % (v.rle, v.rle + v.raw))
v.s.close(); time.sleep(2)
ok("sleep" in on("ps"), "programs go on after the connection is gone")
w = Rdp(port, 1024, 768)
login(w, "user", "user")
start = time.time()
ok(w.run(25, lambda: time.time() - start > 8 and colours(w) > 4) and w.sizes[-1] == (1024, 768), "connecting again")
w.png(out + "/again.png")
procs = on("ps")
ok("sleep" in procs, "the same session is back")
w.fast([b"\0\x1d", b"\0\x38", b"\0\x0e"]) # Ctrl+Alt+Backspace
try:
    w.run(12); ok(False, "the connection outlived the session")
except (EOFError, ConnectionError, OSError):
    pass
time.sleep(4)
ok("sleep" not in on("ps"), "logging out ends the connection and every program of the session")
s = socket.create_connection(("127.0.0.1", port), 30); s.sendall(b"\3\0\xff\xff" + b"x" * 9000)
try: s.recv(10)
except OSError: pass
v = Rdp(port, 800, 600)
ok(v.run(20, lambda: v.ready and colours(v) > 4), "nonsense from one client leaves the server running")
