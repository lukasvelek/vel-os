#!/usr/bin/env python3
"""Runs QEMU with its serial line here and types on it. usage: serial-expect.py LOG SECONDS EXPECT SEND [EXPECT SEND ...] -- qemu ...
Each EXPECT (plain text) is waited for in what came after the last one, then SEND and Enter are typed; SEND "-": only wait; ".": that was all, stop the machine.
Exit status 1 if one did not come in time, or the kernel panicked or an installation failed before it. The machine goes on until it ends by itself, at most SECONDS in all."""
import os, subprocess, sys, threading, time

cut = sys.argv.index("--")
log, limit, steps, qemu = sys.argv[1], float(sys.argv[2]), sys.argv[3:cut], sys.argv[cut + 1:]
p = subprocess.Popen(qemu + ["-serial", "stdio"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
got = bytearray()

def reader():
    with open(log, "wb", buffering=0) as f:
        while data := os.read(p.stdout.fileno(), 65536):
            f.write(data)
            got.extend(data)

t = threading.Thread(target=reader)
t.start()
end, at, ok = time.time() + limit, 0, True
for expect, send in zip(steps[::2], steps[1::2]):
    while (i := got.find(expect.encode(), at)) < 0 and time.time() < end and p.poll() is None and b"KERNEL PANIC" not in got and b"installation failed" not in got:
        time.sleep(0.1)
    if i < 0:
        i = got.find(expect.encode(), at)
    if i < 0:
        print("serial-expect: never came:", expect)
        ok = False
        break
    at = i + len(expect)
    if send == ".":
        p.terminate()
        break
    if send != "-":
        time.sleep(0.5)  # whoever asked is reading now
        p.stdin.write(send.encode() + b"\n")
        p.stdin.flush()
try:
    if ok:
        p.wait(max(1, end - time.time()))
except subprocess.TimeoutExpired:
    pass
if p.poll() is None:
    p.terminate()
t.join()
sys.exit(not ok)
