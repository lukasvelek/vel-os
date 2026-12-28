#!/usr/bin/env python3
"""make test-ps2's checks: QEMU's PS/2 mouse and keyboard, as /dev/input reports them.
usage: ps2-test.py QMP-SOCKET SERIAL-LOG SSH-COMMAND..."""
import json, socket, struct, subprocess, sys, time

path, log, ssh = sys.argv[1], sys.argv[2], sys.argv[3:]
for _ in range(100):
    try:
        q = socket.socket(socket.AF_UNIX); q.connect(path); break
    except OSError: time.sleep(0.1)
f = q.makefile("rw")
f.readline()
def qmp(cmd, **args):
    f.write(json.dumps({"execute": cmd, "arguments": args}) + "\n"); f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r:
            assert "error" not in r, r
            return
def rel(axis, value): return {"type": "rel", "data": {"axis": axis, "value": value}}
def btn(name, down): return {"type": "btn", "data": {"button": name, "down": down}}
def key(name, down): return {"type": "key", "data": {"key": {"type": "qcode", "data": name}, "down": down}}
def send(*events): qmp("input-send-event", events=list(events)); time.sleep(0.01)
def ok(cond, what):
    print(("PASS " if cond else "FAIL ") + what, flush=True)
    if not cond: sys.exit(1)

qmp("qmp_capabilities")
# keys and movements all through the boot: while the driver starts and while the interrupts move to other cpus
end = time.time() + 150
while time.time() < end:
    login = subprocess.Popen(ssh + ["id"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    while login.poll() is None: send(rel("x", 1), key("shift", True)); send(rel("x", -1), key("shift", False))
    if login.returncode == 0: break
else: ok(False, "an SSH login")
ok(b"ps2: mouse with a wheel" in open(log, "rb").read(), "the kernel found the mouse and its wheel")

REL, KEY = 2, 1
X, Y, WHEEL, LEFT, RIGHT, MIDDLE, A = 0, 1, 8, 0x110, 0x111, 0x112, 30
# reads never block, so in a loop; what the boot left comes first, before "ready"
reader = subprocess.Popen(ssh + ["sudo dash -c 'exec 3</dev/input; cat <&3 >/dev/null; echo ready; i=0; while [ $i -lt 100 ]; do cat <&3; sleep 0.1; i=$((i+1)); done'"],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
reader.stdin.write(b"user\n"); reader.stdin.flush()
ok(reader.stdout.readline() == b"ready\n", "/dev/input opens")
send(rel("x", 100)); send(rel("x", -30)); send(rel("y", 50)); send(rel("y", -20))
for b in "left", "right", "middle": send(btn(b, True)); send(btn(b, False))
for b in "wheel-up", "wheel-up", "wheel-up", "wheel-down": send(btn(b, True)); send(btn(b, False))
for _ in range(200): send(rel("x", 1), key("a", True)); send(rel("y", 1), key("a", False)) # both at once, on two cpus
data = reader.communicate(timeout=60)[0]
ev = [struct.unpack_from("<qqHHi", data, i)[2:] for i in range(0, len(data) // 24 * 24, 24)]
def values(t, c): return [v for a, b, v in ev if (a, b) == (t, c)]
print("x", sum(values(REL, X)), "y", sum(values(REL, Y)), "wheel", values(REL, WHEEL), "a", len(values(KEY, A)))
ok(sum(values(REL, X)) == 270 and sum(values(REL, Y)) == 230, "movements, right and down positive, none lost beside the keys")
ok(-30 in values(REL, X) and -20 in values(REL, Y), "and left and up negative")
ok(all(values(KEY, b) == [1, 0] for b in (LEFT, RIGHT, MIDDLE)), "three buttons")
ok(values(REL, WHEEL) == [1, 1, 1, -1], "the wheel, up positive")
ok(values(KEY, A) == [1, 0] * 200, "every key, in order")
ok({b for a, b, v in ev if a == KEY} == {LEFT, RIGHT, MIDDLE, A}, "and no byte taken for the other device's")
