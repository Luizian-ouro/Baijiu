# Run by the Windows version of Python: whatever a Python program may need from
# the system.  Works with 3.8 (Windows 7) and later.
import asyncio, ctypes, hashlib, mmap, os, queue, socket, sqlite3, ssl, struct
import subprocess, sys, tempfile, threading, time, zlib
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor

def threads():
    q, out = queue.Queue(20), []
    lock = threading.Lock()
    def consumer():
        while (i := q.get()) is not None:
            with lock:
                out.append(i)
    ts = [threading.Thread(target=consumer) for _ in range(8)]
    [t.start() for t in ts]
    [q.put(i) for i in range(5000)]
    [q.put(None) for _ in ts]
    [t.join() for t in ts]
    assert sorted(out) == list(range(5000))

async def echo():
    """The proactor event loop: everything goes through a completion port."""
    async def serve(r, w):
        while data := await r.read(65536):
            w.write(data)
            await w.drain()
        w.close()
    server = await asyncio.start_server(serve, '127.0.0.1', 0)
    port = server.sockets[0].getsockname()[1]
    async def client(n):
        r, w = await asyncio.open_connection('127.0.0.1', port)
        blob = os.urandom(50000 + n)
        for _ in range(5):
            w.write(blob)
            await w.drain()
            assert await r.readexactly(len(blob)) == blob
        w.close()
    await asyncio.gather(*(client(i) for i in range(20)))
    server.close()

async def child():
    p = await asyncio.create_subprocess_exec(
        sys.executable, '-c', 'import sys; sys.stdout.write(sys.stdin.read()[::-1])',
        stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE)
    out, _ = await p.communicate(b'abc' * 10000)
    assert out == b'cba' * 10000 and p.returncode == 0

def files():
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, 'x' * 40 + ' \u00e4\u4e2d.bin')
        data = os.urandom(300000)
        with open(p, 'wb') as f:
            f.write(data)
        with open(p, 'r+b') as f, mmap.mmap(f.fileno(), 0) as m:
            assert m[:] == data
            m[0:4] = b'LSW!'
        os.replace(p, p + '2')
        assert open(p + '2', 'rb').read(4) == b'LSW!'
        assert [e.name for e in os.scandir(d)] == [os.path.basename(p) + '2']

def database():
    with tempfile.TemporaryDirectory() as d:
        c = sqlite3.connect(os.path.join(d, 'db'))
        c.execute('pragma journal_mode=wal')
        c.execute('create table t(a integer primary key, b text)')
        with c:
            c.executemany('insert into t(b) values(?)', ((str(i),) for i in range(5000)))
        assert c.execute('select sum(b) from t').fetchone()[0] == 12497500
        c.close()

def native():
    k = ctypes.WinDLL('kernel32', use_last_error=True)
    assert k.GetCurrentProcessId() == os.getpid()
    cb = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int))
    a = (ctypes.c_int * 6)(5, 3, 9, 1, 7, 2)
    ctypes.cdll.msvcrt.qsort(a, 6, 4, cb(lambda x, y: x[0] - y[0]))
    assert list(a) == [1, 2, 3, 5, 7, 9]

def registry():
    import winreg
    k = winreg.CreateKey(winreg.HKEY_CURRENT_USER, r'Software\lsw-test')
    winreg.SetValueEx(k, 'v', 0, winreg.REG_MULTI_SZ, ['a', 'b'])
    assert winreg.QueryValueEx(k, 'v') == (['a', 'b'], winreg.REG_MULTI_SZ)
    winreg.DeleteKey(winreg.HKEY_CURRENT_USER, r'Software\lsw-test')

def crypto():
    assert ssl.create_default_context().minimum_version
    assert hashlib.sha256(b'x' * 10**6).hexdigest() == \
        '1b977e9f84f1b26b6ed7f68b0498faee2385ea4125bd29adce4a7d9106ba3134'
    assert zlib.decompress(zlib.compress(b'lsw' * 10**5)) == b'lsw' * 10**5

def square(x):
    return x * x

def processes():
    with ProcessPoolExecutor(3) as ex:
        assert list(ex.map(square, range(50))) == [i * i for i in range(50)]

if __name__ == '__main__':
    bad = 0
    tests = [threads, echo, child, files, database, native, registry, crypto, processes]
    for t in tests:
        start = time.perf_counter()
        try:
            asyncio.run(t()) if asyncio.iscoroutinefunction(t) else t()
            print('ok   %-10s %.1fs' % (t.__name__, time.perf_counter() - start), flush=True)
        except Exception as e:
            bad += 1
            print('FAIL %-10s %r' % (t.__name__, e), flush=True)
    print('python %d.%d (%d-bit): %d failures' % (*sys.version_info[:2], 8 * struct.calcsize('P'), bad))
    sys.exit(bad)
