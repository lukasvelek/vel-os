# make test-linux (M50a): an unmodified python3 from the build machine's Linux
import asyncio, json, math, os, shutil, signal, socket, subprocess, sys, tempfile, threading, time, zlib

def check(name, ok):
    print("linux: python:", name, "ok" if ok else "FAILED", flush=True)
    global bad
    bad += not ok
bad = 0

check("version", sys.version_info.major == 3 and sys.platform == "linux")
check("json, zlib, math", json.loads('{"a": [1, 2]}') == {"a": [1, 2]} and zlib.decompress(zlib.compress(b"x" * 9999)) == b"x" * 9999
      and math.isclose(math.sin(math.pi / 6), 0.5))

results = []
threads = [threading.Thread(target=lambda n=n: results.append(sum(range(n * 1000)))) for n in range(16)]
[t.start() for t in threads]
[t.join() for t in threads]
check("threads", len(results) == 16)

r = subprocess.run(["bash", "-c", "read x; echo $x $((6 * 7)) $0"], input="hello\n", capture_output=True, text=True)
check("subprocess", r.returncode == 0 and r.stdout == "hello 42 bash\n")
r = subprocess.run("ls /test | sort | head -n 1; exit 3", shell=True, capture_output=True, text=True)
check("coreutils", r.returncode == 3 and r.stdout == "check\n")
try:
    subprocess.run(["/no/such/program"])
    check("missing program", False)
except FileNotFoundError:
    check("missing program", True)
r = subprocess.run(["/bin/uname"], capture_output=True, text=True)
check("uname", r.stdout.strip() == "Linux")

with tempfile.TemporaryDirectory() as d:
    path = os.path.join(d, "a", "b")
    os.makedirs(path)
    with open(os.path.join(path, "f"), "w") as f:
        f.write("text\n" * 1000)
    shutil.copytree(os.path.join(d, "a"), os.path.join(d, "c"))
    st = os.stat(os.path.join(d, "c", "b", "f"))
    check("files", st.st_size == 5000 and [x.name for x in os.scandir(d)] and sorted(os.listdir(d)) == ["a", "c"])
check("temporary directory removed", not os.path.exists(d))

with socket.create_server(("127.0.0.1", 0)) as server:
    def serve():
        c, _ = server.accept()
        with c:
            c.sendall(c.recv(100).upper())
    t = threading.Thread(target=serve)
    t.start()
    with socket.create_connection(server.getsockname(), timeout=5) as c:
        c.sendall(b"echo")
        check("sockets", c.recv(100) == b"ECHO")
    t.join()

async def main():
    async def handle(reader, writer):
        writer.write((await reader.readline())[::-1])
        await writer.drain()
        writer.close()
    server = await asyncio.start_server(handle, "127.0.0.1", 0)
    reader, writer = await asyncio.open_connection(*server.sockets[0].getsockname())
    writer.write(b"abc\n")
    got = await asyncio.wait_for(reader.read(), 5)
    writer.close()
    server.close()
    p = await asyncio.create_subprocess_exec("echo", "async", stdout=subprocess.PIPE)
    out, _ = await p.communicate()
    return got == b"\ncba" and out == b"async\n"
check("asyncio", asyncio.run(main()))

got = []
signal.signal(signal.SIGUSR1, lambda s, f: got.append(s))
os.kill(os.getpid(), signal.SIGUSR1)
check("signals", got == [signal.SIGUSR1])
start = time.monotonic()
time.sleep(0.1)
check("sleep", 0.09 < time.monotonic() - start < 2)
print("linux: python:", bad, "failed")
sys.exit(bad != 0)
