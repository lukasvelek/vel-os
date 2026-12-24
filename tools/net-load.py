#!/usr/bin/env python3
# The other end of make test-net-load (M51b): talks to test_net_load (user/test.c) on VEL OS at 10.9.0.2:7000 and prints
# what the network does. usage: net-load.py CONNECTIONS LOG
import resource, socket, sys, threading, time

want, log = int(sys.argv[1]), sys.argv[2]
resource.setrlimit(resource.RLIMIT_NOFILE, (65536, 65536))

def connect(head):
    s = socket.create_connection(("10.9.0.2", 7000), 20)
    s.sendall(head.ljust(8).encode())
    return s

def get(mib, bad):
    s, got, buf = connect(f"G{mib}"), 0, bytearray(1 << 20)
    try:
        while n := s.recv_into(buf):
            got += n
    except OSError as e:
        print("get:", e)
    if got != mib << 20:
        bad.append(got)

def put(mib, bad):
    s, block = connect("P"), bytes(1 << 20)
    for _ in range(mib):
        s.sendall(block)
    s.shutdown(socket.SHUT_WR)
    if int(s.makefile().readline() or 0) != mib << 20:
        bad.append(mib)

def rate(what, fn, streams, mib):
    bad, start = [], time.time()
    threads = [threading.Thread(target=fn, args=(mib, bad)) for _ in range(streams)]
    [t.start() for t in threads], [t.join() for t in threads]
    gbit = streams * mib * 8 * 1.048576 / 1000 / (time.time() - start)
    print(f"net-load: {what}, {streams} connection(s): {gbit:.2f} Gbit/s{' - WRONG LENGTH' if bad else ''}", flush=True)
    return not bad

for _ in range(120): # until the machine is up
    if "netload: ready" in open(log, errors="replace").read():
        break
    time.sleep(0.5)
ok = True
s = connect("H")
times = []
for _ in range(500):
    t = time.time()
    s.sendall(b"x"), s.recv(1)
    times.append(time.time() - t)
print(f"net-load: a byte there and back: {sorted(times)[250] * 1e6:.0f} us", flush=True)
s.close()
ok &= rate("from VEL OS", get, 1, 200) & rate("from VEL OS", get, 4, 100)
ok &= rate("to VEL OS", put, 1, 200) & rate("to VEL OS", put, 4, 100)

held, errors, start = [], 0, time.time()
for i in range(want):
    try:
        began = time.time()
        held.append(connect("H"))
        if i % 100 == 99: # the listener's queue holds 255
            held[-1].sendall(b"x"), held[-1].recv(1)
        if time.time() - began > 0.9:
            print(f"net-load: connection {i} took {time.time() - began:.1f} s from port {held[-1].getsockname()[1]}", flush=True)
    except OSError as e:
        errors += 1
        if errors < 4:
            print("net-load: connection", i, e)
        if errors > 20:
            break
print(f"net-load: {len(held)} connections opened in {time.time() - start:.1f} s, {errors} failed", flush=True)
start, answered = time.time(), 0
for at in range(0, len(held), 400): # more at once overflow the tap's own queue, and wait for the retransmission
    for s in held[at:at + 400]:
        s.send(b"y")
    for s in held[at:at + 400]:
        try:
            answered += s.recv(10) == b"y"
        except OSError as e:
            print("net-load: echo:", e)
print(f"net-load: {answered} of {len(held)} answered in {time.time() - start:.1f} s", flush=True)
ok &= errors == 0 and answered == len(held)
ok &= rate(f"from VEL OS beside {len(held)} open ones", get, 4, 100)
for s in held:
    s.close()
connect("Q")
sys.exit(not ok)
