#!/usr/bin/env python3
"""make test-seat's checks (M55a): two users take turns at one screen, driven through QEMU's keyboard.
usage: seat-test.py QMP-SOCKET DIR SSH-COMMAND..."""
import json, os, socket, subprocess, sys, time

sock, out, ssh = sys.argv[1], sys.argv[2], sys.argv[3:]
q = socket.socket(socket.AF_UNIX); q.connect(sock); f = q.makefile("rw")
f.readline()
def qmp(cmd, **args):
    f.write(json.dumps({"execute": cmd, "arguments": args}) + "\n"); f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r:
            assert "error" not in r, r
            return r["return"]
qmp("qmp_capabilities")
CODES = {" ": "spc", "\n": "ret", "\t": "tab", "/": "slash", ".": "dot", "-": "minus", ";": "semicolon", "=": "equal"}
SHIFTED = {">": "dot", "<": "comma", "&": "7", "(": "9", ")": "0", "_": "minus", "|": "backslash"}
def key(*names):
    qmp("send-key", keys=[{"type": "qcode", "data": n} for n in names], **{"hold-time": 30})
    time.sleep(0.08)
def typed(text):
    for c in text:
        if c in SHIFTED: key("shift", SHIFTED[c])
        else: key(CODES.get(c, c))
def shot(name):
    path = os.path.abspath(out + "/" + name + ".png")
    qmp("screendump", filename=path, format="png")
    time.sleep(0.5)
def on(cmd): return subprocess.run(ssh + ["dash"], input=cmd, capture_output=True, text=True, timeout=40).stdout # sh has no quotes
def until(cond, seconds=25):
    end = time.time() + seconds
    while time.time() < end:
        if cond(): return True
        time.sleep(1)
    return False
def ok(cond, what):
    print(("PASS " if cond else "FAIL ") + what, flush=True)
    if not cond:
        shot("failed"); print(on("echo user | sudo ps"))
        sys.exit(1)
def running(user, prog): return any(l.split()[2:3] == [user] and l.split()[-1] == prog for l in on("echo user | sudo ps").split("\n") if l.strip())
def switch():
    key("meta_l"); time.sleep(1)
    for _ in range(4): key("up")
    time.sleep(0.5); shot("menu")
    key("ret")

ok(until(lambda: running("root", "greeter")), "the login screen")
time.sleep(2)
typed("user\nuser\n")
ok(until(lambda: running("user", "term")), "user logs in")
time.sleep(4)
typed("dash\n"); time.sleep(1)
# a program that has the screen open, as a snooper would
typed("(while head -c 4 >/dev/null; do sleep 1; done; echo gone >/tmp/revoked) </dev/fb0 &\n")
typed("sleep 4321 &\n")
time.sleep(2)
ok(running("user", "sleep") and "gone" not in on("cat /tmp/revoked"), "it reads the screen while it is that user's")
shot("user")
switch()
ok(until(lambda: running("root", "greeter")), "Switch user shows the login screen")
ok(running("user", "term") and running("user", "sleep"), "and the first user's programs go on")
ok(until(lambda: "gone" in on("cat /tmp/revoked"), 6), "but have lost the screen, those that had it open too")
time.sleep(2); shot("greeter")
typed("anna\nuser\n")
ok(until(lambda: running("anna", "term")), "a second user logs in")
time.sleep(4)
typed("dash\n"); time.sleep(1)
typed("echo secret of anna | secret set mail; secret get mail >/tmp/anna-key\n"); time.sleep(3)
ok(on("cat /tmp/anna-key") == "secret of anna\n", "the login unlocked the second user's keyring")
ok(on("secret list; echo $?") == "0\n" and on("secret get mail; echo $?") == "1\n", "which is not the first user's")
ok("anna" not in on("echo user | sudo grep -a anna /var/lib/keyring/1001") and on("echo user | sudo ls /var/lib/keyring").split() == ["1000", "1001"],
   "and is encrypted on the disk")
typed("echo hers >/tmp/anna\n"); time.sleep(2)
ok(on("cat /tmp/anna") == "hers\n", "and gets the keys")
ok("anna" in on("ls -l /dev/fb0"), "and the screen")
shot("anna")
switch()
ok(until(lambda: running("root", "greeter")), "back to the login screen")
time.sleep(2)
start = time.time(); typed("user\nuser\n"); entered = time.time()
ok(until(lambda: "user" in on("ls -l /dev/fb0"), 10), "the first user is back")
time.sleep(1)
typed("echo mine >/tmp/mine\n"); time.sleep(2)
ok(on("cat /tmp/mine") == "mine\n" and running("user", "sleep") and running("anna", "term"), "in the session they left, with both sessions alive")
shot("back")
key("ctrl", "alt", "backspace")
ok(until(lambda: not running("user", "sleep") and running("root", "greeter")), "logging out ends that user's programs")
ok(running("anna", "term"), "and nothing of the other's")
ok(until(lambda: on("secret list; echo $?") == "1\n", 10), "a logout locks the keyring")
ok(on("echo wrong | secret unlock; echo $?") == "1\n" and on("echo user | secret unlock; echo $?") == "0\n", "only its password opens it")
ok(on("echo -n two | secret set b; echo -n one | secret set a; echo -n 2 | secret set b; secret get b; secret delete a; secret list") == "2b\n",
   "set, replace, get, delete and list")
ok(on("(echo user; echo n3w; echo n3w) | passwd; secret lock; echo n3w | secret unlock; secret get b") == "2", "passwd changes its password too")
ok(on("secret unlock 1001 </dev/null; secret lock 1001; echo $?") == "1\n", "nobody touches another user's")
