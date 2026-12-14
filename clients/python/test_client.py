"""End-to-end check of the Python client against a real lodestone_server.

    python3 clients/python/test_client.py <path/to/lodestone_server>

Starts the server on a free port in a temp dir, exercises every call, kills
it with SIGKILL, restarts, and checks every acknowledged write survived.
Registered with ctest when Python 3 is found.
"""
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lodestone_client import Client, LodestoneError  # noqa: E402


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start(server, d, port):
    p = subprocess.Popen([server, "--dir", d, "--dim", "4", "--port", str(port)], stderr=subprocess.PIPE)
    c = Client(f"http://127.0.0.1:{port}", timeout=5)
    for _ in range(200):
        try:
            if c.health():
                return p, c
        except OSError:
            time.sleep(0.05)
    p.kill()
    raise SystemExit("server did not start: " + p.stderr.read().decode())


def expect_error(fn, status, code):
    try:
        fn()
    except LodestoneError as e:
        assert (e.status, e.code) == (status, code), (e.status, e.code)
        return
    raise AssertionError(f"expected {status} {code}")


def main():
    server = sys.argv[1]
    with tempfile.TemporaryDirectory() as d:
        port = free_port()
        p, c = start(server, d, port)
        try:
            for i in range(1, 101):
                c.upsert(i, [i, i + 1, i + 2, i + 3], metadata=f"m{i}".encode())
            assert c.stats() == {"dim": 4, "metric": "l2", "size": 100}, c.stats()
            vec, meta = c.get(42)
            assert vec == [42, 43, 44, 45] and meta == b"m42", (vec, meta)
            hits = c.search([10.1, 11.1, 12.1, 13.1], k=3, ef=32)
            assert [h[0] for h in hits] == [10, 11, 9], hits
            assert [h[0] for h in c.search([10.1, 11.1, 12.1, 13.1], k=3, exact=True)] == [10, 11, 9]
            c.delete(42)
            expect_error(lambda: c.get(42), 404, "not_found")
            expect_error(lambda: c.upsert(1, [1, 2, 3]), 400, "invalid_argument")
            expect_error(lambda: c.search([1, 2, 3, 4], k=0), 400, "invalid_argument")
            c.checkpoint()
            c.upsert(200, [0, 0, 0, 1])  # after the checkpoint: lives in the WAL only
        finally:
            p.send_signal(signal.SIGKILL)  # no Close(): recovery must replay the WAL
            p.wait()
        p, c = start(server, d, port)
        try:
            assert c.stats()["size"] == 100, c.stats()
            expect_error(lambda: c.get(42), 404, "not_found")
            assert c.get(200)[0] == [0, 0, 0, 1]
            assert c.get(7)[1] == b"m7"
        finally:
            p.send_signal(signal.SIGTERM)
            assert p.wait(timeout=10) == 0, p.stderr.read().decode()
    print("python client: ok")


if __name__ == "__main__":
    main()
