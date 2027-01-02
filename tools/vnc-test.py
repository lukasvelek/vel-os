#!/usr/bin/env python3
"""make test-vnc's checks (M55b), through an SSH tunnel. usage: vnc-test.py PORT DIR SSH-COMMAND..."""
import subprocess, sys, time
sys.path.insert(0, sys.path[0])
from rfb import Rfb

port, out, ssh = int(sys.argv[1]), sys.argv[2], sys.argv[3:]
def on(cmd): return subprocess.run(ssh + ["dash"], input=cmd, capture_output=True, text=True, timeout=40).stdout # sh has no quotes
def ok(cond, what):
    print(("PASS " if cond else "FAIL ") + what, flush=True)
    if not cond: sys.exit(1)

ALL = [16, 7, -308, -26]
def login(v, user, password):
    ok(v.run(60, lambda: len(set(v.px[i:i + 4].hex() for i in range(0, len(v.px), 4004))) > 4), "the login screen shows")
    before = -1
    while before != v.bytes: # keys typed before its window is there, and still, are lost
        before = v.bytes
        v.run(2)
    v.type(user + "\n" + password + "\n")

v = Rfb(port, [0, -308])
ok(v.name == b"VEL OS", "a VNC client connects through the tunnel")
login(v, "user", "wrong")
v.run(4)
v.png(out + "/greeter.png")
ok(not on("ps").count(" panel") and 0 in v.seen, "a wrong password starts no session; the login screen came raw")
v.type("user\n")
start = time.time()
ok(v.run(25, lambda: v.sizes[-1][2:] == (v.w, v.h) and time.time() - start > 8), "logging in")
v.png(out + "/desktop.png")
def panels(procs): # the panel's own children (an update check) carry its name too: only those wm started
    lines = [l.split() for l in procs.split("\n") if l.strip()]
    return {l[0] for l in lines if l[4] == "panel" and not any(m[0] == l[1] and m[4] == "panel" for m in lines)}
procs = on("ps")
ok(len(panels(procs)) == 1 and " term" not in procs, "the session runs: the panel and no terminal\n" + procs)

def corner(): return bytes(v.px[(y * v.w + x) * 4 + 1] for y in range(40, 200, 3) for x in range(v.w - 200, v.w - 8, 3)) # where the calendar opens
def calendar(x, what):
    closed = corner()
    v.click(x, 12)
    ok(v.run(8, lambda: sum(a != b for a, b in zip(corner(), closed)) > len(closed) / 2), "a click on the %s opens the calendar" % what)
    v.run(1); v.png(out + "/calendar-%s.png" % what)
    v.key(0xff1b, 1), v.key(0xff1b, 0)
    ok(v.run(8, lambda: corner() == closed), "and Esc closes it")
    v.run(1) # a press right after it closed is taken for the one that closed it
calendar(v.w - 90, "date")
calendar(v.w - 25, "clock")

old = panels(on("ps"))
on("kill -SEGV " + " ".join(old)) # as a crash, with no window open
v.run(8)
first = panels(on("ps"))
ok(len(first) == 1 and first != old, "a panel that crashed comes back, and the session goes on: %r, %r" % (old, first))
v.click(112, 12), v.run(2) # the desktop's File menu, with no window open and after the panel's restart
v.png(out + "/desktop-file.png")
for sym in 0xff54, 0xff54, 0xff0d: v.key(sym, 1), v.key(sym, 0), v.run(1) # down, down, Enter: New file
v.png(out + "/new-file.png")
v.type("\n"), v.run(3)
ok(on("cd ~/Desktop; ls") == "New file.txt\n", "the desktop's File menu in the panel makes a file")
on("rm ~/Desktop/*.txt"); v.run(3)
v.click(v.w // 2 - 212, v.h - 38) # the first of the dock's seven tiles
v.run(6)
ok(" term" in on("ps"), "the dock opens a terminal")

v.type("dash\n")
v.run(2)
v.type("echo Příliš-{žluťoučký}_kůň > /tmp/typed; echo $WM_SCREEN >> /tmp/typed; sleep 1234 &\n")
v.run(3)
v.png(out + "/typed.png")
typed = on("cat /tmp/typed").split("\n")
ok(typed[0] == "Příliš-{žluťoučký}_kůň", "keys type what the client means, letters of no key of the layout too: %r" % typed[0])

v.cut("from the viewer: é")
v.run(1)
ok(on("cat /tmp/clipboard-1000") == "from the viewer: é", "the client's clipboard arrives")
on("printf 'from VEL OS: ü' > /tmp/clipboard-1000")
ok(v.run(5, lambda: v.clip == "from VEL OS: ü"), "and VEL OS's goes to the client: %r" % v.clip)

def bright(x0, y0, x1, y1): return sum(1 for y in range(y0, y1, 3) for x in range(x0, x1, 3) if v.px[(y * v.w + x) * 4 + 1] > 150)
before = bright(4, 30, 260, 400)
v.click(20, 12)
ok(v.run(8, lambda: bright(4, 30, 260, 400) > before + 100), "a click opens the vel menu")
v.png(out + "/menu.png")
v.key(0xff1b, 1), v.key(0xff1b, 0)
v.run(1)

on("mkdir -p ~/Desktop/Projects; echo hi > ~/Desktop/note.txt; cp /usr/share/images/gradient.png ~/Desktop/photo.png")
v.run(4)
v.png(out + "/icons.png")
def cells(): return sorted(on("cat ~/.config/desktop-icons").split("\n")[:-1])
ok(cells() == ["0 0 Projects", "0 1 note.txt", "0 2 photo.png"], "new icons take the first free cells: %r" % cells())
x, row = v.w - 60, lambda r: 26 + 100 * r + 40
v.pointer(x, row(1)), v.pointer(x, row(1), 1), v.run(0.5)
for y in range(row(1), row(4) + 1, 20):
    v.pointer(x, y, 1), v.run(0.1)
v.pointer(x, row(4)), v.run(2)
ok(cells() == ["0 0 Projects", "0 2 photo.png", "0 4 note.txt"], "an icon is dragged to another cell, the others stay: %r" % cells())
v.pointer(x, row(4), 4), v.pointer(x, row(4)), v.run(2)
v.png(out + "/icon-menu.png")
v.key(0xff1b, 1), v.key(0xff1b, 0), v.run(1)
v.pointer(x, row(5), 4), v.pointer(x, row(5)), v.run(2)
v.png(out + "/desktop-menu.png")
v.key(0xff1b, 1), v.key(0xff1b, 0), v.run(1)
windows = on("ps").count(" files")
v.click(x, row(0)), v.click(x, row(0)), v.run(4)
ok(on("ps").count(" files") == windows + 1 and windows == 1, "a double click opens a folder in a window of its own")
v.png(out + "/folder.png")
v.key(0xffe9, 1), v.key(0xffc1, 1), v.key(0xffc1, 0), v.key(0xffe9, 0), v.run(2) # Alt+F4: that window
pins = on("cat ~/.config/dock")
def drag(x0, y0, x1, y1):
    v.pointer(x0, y0), v.pointer(x0, y0, 1), v.run(0.5)
    for i in range(1, 11):
        v.pointer(x0 + (x1 - x0) * i // 10, y0 + (y1 - y0) * i // 10, 1), v.run(0.1)
    v.pointer(x1, y1), v.run(3)
drag(v.w // 2 + 23, v.h - 35, x - 104, row(0)) # a tile in the middle of the dock
links = on("cd ~/Desktop; for f in *; do readlink \"$f\"; done").split()
ok(len(links) == 1 and links[0].startswith("/usr/share/apps/"), "an app dragged from the dock to the desktop is a link there: %r" % links)
ok(any(c.startswith("1 0 ") for c in cells()), "in the cell under the pointer: %r" % cells())
ok(on("cat ~/.config/dock") == pins, "and it stays in the dock")
v.png(out + "/app-link.png")
app = links[0].split("/")[-1] if links else "none"
prog = on("grep ^Exec= /usr/share/apps/" + app).strip().split("=")[-1].split()[0].split("/")[-1]
had = on("ps").count(prog)
v.click(x - 104, row(0)), v.click(x - 104, row(0)), v.run(5)
ok(on("ps").count(prog) > had, "a double click starts it: %s" % prog)
v.png(out + "/app-started.png")
drag(x - 104, row(0), v.w // 2 - 228, v.h - 35) # the link, to the left end of the dock
ok(on("cat ~/.config/dock").split("\n")[0] == app, "a link dragged to the dock is its app there")
v.resize(1280, 800)
ok(v.run(8, lambda: (v.w, v.h) == (1280, 800)), "the desktop takes the client window's size")
v.run(3)
v.png(out + "/resized.png")
v.s.close()
time.sleep(2)

ok("sleep" in on("ps"), "programs go on after the connection is gone")
w = Rfb(port, ALL)
login(w, "user", "user")
ok(w.run(20, lambda: (w.w, w.h) == (1024, 768) and w.z is not None and len(w.sizes) > 1), "connecting again")
w.run(5)
w.png(out + "/again.png")
procs = on("ps")
ok(panels(procs) == first and "sleep" in procs and 16 in w.seen, "the same session is back, sent as ZRLE")

second = Rfb(port, ALL)
login(second, "user", "user")
second.run(6)
try:
    w.run(5)
    ok(False, "the first viewer is still there")
except (EOFError, ConnectionError):
    ok(True, "a second viewer takes the session over from the first")
before = second.bytes
second.run(3)
ok(second.bytes - before < 200000, "a still desktop sends next to nothing (%d bytes in 3 s)" % (second.bytes - before))
second.key(0xffe3, 1), second.key(0xffe9, 1), second.key(0xff08, 1) # Ctrl+Alt+Backspace ends wm, and so the session
try:
    second.run(10)
    ok(False, "the connection outlived the session")
except (EOFError, ConnectionError):
    pass
time.sleep(4)
procs = on("ps")
ok("panel" not in procs and "sleep" not in procs, "logging out ends the connection and every program of the session")
third = Rfb(port, ALL)
ok(third.name == b"VEL OS", "and vncd goes on")
