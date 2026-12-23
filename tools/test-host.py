#!/usr/bin/env python3
"""make test's helper on the host (M26f), beside QEMU for the whole run:

- an SNTP server on UDP 127.0.0.1:12300 (the guest's 10.0.2.2:12300 through QEMU's user
  network), always answering 2030-07-01 10:00:00 UTC, for ntpdate;
- USB hot plug: when /bin/test prints "test: plug a mouse in" it plugs a USB mouse into a free
  xHCI root port over QMP, and moves it until "test: mouse done". make test runs /bin/test
  twice: the second time the mouse is unplugged first, so the driver's detach runs too.

Usage: test-host.py SERIAL_LOG QMP_SOCKET. Ends when QEMU closes the QMP connection."""
import json, select, socket, sys, time

SNTP_PORT = 12300
SNTP_TIME = 1909130400 + 2208988800  # 2030-07-01 10:00:00 UTC, in NTP's seconds since 1900

log_path, qmp_path = sys.argv[1], sys.argv[2]

# QEMU makes the socket as it starts
deadline = time.time() + 120
while True:
    try:
        qmp = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        qmp.connect(qmp_path)
        break
    except OSError:
        if time.time() > deadline:
            sys.exit('test-host: no QMP socket')
        time.sleep(0.2)
qmp_file = qmp.makefile('rw')
qmp_file.readline()  # the greeting


def command(name, **args):
    qmp_file.write(json.dumps({'execute': name, 'arguments': args}) + '\n')
    qmp_file.flush()
    while True:  # skip events until the answer
        line = qmp_file.readline()
        if not line:
            sys.exit(0)  # QEMU is gone
        reply = json.loads(line)
        if 'return' in reply or 'error' in reply:
            return reply


command('qmp_capabilities')

sntp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sntp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
sntp.bind(('127.0.0.1', SNTP_PORT))

log = b''
offset = 0
mouse = 'waiting'  # then 'moving', then 'waiting' again for the second run
plugged = False
while True:
    ready, _, _ = select.select([sntp, qmp], [], [], 0.3)
    if qmp in ready and not qmp.recv(4096, socket.MSG_PEEK):
        break  # QEMU exited
    if qmp in ready:
        qmp_file.readline()  # an event; nothing to do with it
    if sntp in ready:
        req, addr = sntp.recvfrom(512)
        if len(req) >= 48:
            rep = bytearray(48)
            rep[0] = 0x24  # no leap warning, version 4, mode 4 (server)
            rep[1] = 1     # stratum 1
            rep[12:16] = b'TEST'
            stamp = SNTP_TIME.to_bytes(4, 'big') + bytes(4)
            rep[16:24] = stamp       # reference
            rep[24:32] = req[40:48]  # originate: the client's transmit timestamp
            rep[32:40] = stamp       # receive
            rep[40:48] = stamp       # transmit
            sntp.sendto(bytes(rep), addr)

    try:
        with open(log_path, 'rb') as f:
            f.seek(offset)
            new = f.read()
    except OSError:
        new = b''
    offset += len(new)
    log += new
    if mouse == 'waiting' and b'test: plug a mouse in' in log:
        if plugged:
            print('test-host: unplugged the mouse:', command('device_del', id='hotmouse'), flush=True)
        for _ in range(50):  # the id and port are free once QEMU has finished the unplug
            r = command('device_add', driver='usb-mouse', id='hotmouse', bus='xhci.0', port='4')
            if 'return' in r:
                break
            time.sleep(0.1)
        print('test-host: plugged a mouse in:', r, flush=True)
        mouse, plugged = 'moving', True
    elif mouse == 'moving':
        if b'test: mouse done' in log:
            mouse, log = 'waiting', b''
        else:
            # no device: QEMU's "device" means a display's console, and aborts if it has none;
            # the events go to the mouse that was polled last, which is the new one
            command('input-send-event',
                    events=[{'type': 'rel', 'data': {'axis': 'x', 'value': 5}}])
    if b'test: plug a network card in' in log:  # USB Ethernet (M29), on a network of its own
        print('test-host: network card:', command('netdev_add', type='user', id='usbnet', net='10.0.5.0/24',
              guestfwd=[{'str': 'tcp:10.0.5.100:80-cmd:sh tools/http-test.sh'}]),
              command('device_add', driver='usb-net', id='hotnet', bus='xhci.0', port='5', netdev='usbnet'), flush=True)
        log = log.replace(b'test: plug a network card in', b'')
    if b'test: unplug the network card' in log:
        print('test-host: unplugged the network card:', command('device_del', id='hotnet'), flush=True)
        for _ in range(50):
            if 'return' in command('netdev_del', id='usbnet'):
                break
            time.sleep(0.1)
        log = log.replace(b'test: unplug the network card', b'')
    log = log[-4096:]  # enough to hold a marker split across reads
