"""End-to-end HTTP and hot-key race test. Uses only the Python standard library."""
import argparse
import asyncio
import json
import signal
import socket
import subprocess
from contextlib import asynccontextmanager, contextmanager


def request(method, path, body=None):
    data = b"" if body is None else json.dumps(body).encode()
    return (f"{method} {path} HTTP/1.1\r\nHost: localhost\r\n"
            f"Content-Type: application/json\r\nContent-Length: {len(data)}\r\n\r\n").encode() + data


async def response(reader, expected=200):
    head = (await reader.readuntil(b"\r\n\r\n")).decode().split("\r\n")
    status = int(head[0].split()[1])
    headers = dict(line.lower().split(": ", 1) for line in head[1:] if line)
    data = await reader.readexactly(int(headers.get("content-length", 0)))
    assert status == expected, (status, data, expected)
    return json.loads(data) if data else None


@asynccontextmanager
async def connect(port):
    reader, writer = await asyncio.open_connection("127.0.0.1", port)
    try:
        yield reader, writer
    finally:
        writer.close()
        await writer.wait_closed()


@contextmanager
def server(binary, threads):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    with subprocess.Popen([binary, "--port", str(port), "--threads", str(threads)]) as proc:
        try:
            yield port, proc
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                code = proc.wait(timeout=6)
            except subprocess.TimeoutExpired:
                proc.kill()
                raise
            assert code == 0, f"server exited with {code}"


async def exercise(port, proc, clients, iterations):
    for _ in range(500):
        try:
            async with connect(port):
                break
        except ConnectionRefusedError:
            assert proc.poll() is None
            await asyncio.sleep(.01)
    async with connect(port) as (reader, writer):
        writer.write(request("POST", "/items", {"name": "hot", "value": 0}))
        item = await response(reader, 201)
        path = f"/items/{item['id']}"
        increment = request("POST", path + "/increment", {"delta": 1})
        gate = asyncio.Event()
        slots = asyncio.Semaphore(32)
        connected = 0

        async def client():
            nonlocal connected
            async with slots:
                r, w = await asyncio.open_connection("127.0.0.1", port)
            try:
                connected += 1
                if connected == clients:
                    gate.set()
                await gate.wait()
                for _ in range(iterations):
                    w.write(increment)
                    await response(r)
            finally:
                w.close()
                await w.wait_closed()

        await asyncio.gather(*(client() for _ in range(clients)))
        writer.write(request("GET", path) + request("PATCH", path, {"value": -1, "version": 1}))
        item = await response(reader)
        assert (item["value"], item["version"]) == (clients * iterations, clients * iterations + 1)
        await response(reader, 409)
        print(f"{clients} clients × {iterations} increments = {item['value']}", flush=True)

        async with connect(port) as (bad_reader, bad_writer):
            bad_writer.write(b"broken\r\n\r\n")
            await response(bad_reader, 400)
            assert not await bad_reader.read(1)

        # Force backpressure on a pipelined connection while another stays responsive.
        name = "x" * (96 * 1024)
        async with connect(port) as (slow, sender):
            sender.write(request("POST", "/items", {"name": name, "value": 7}))
            large = await response(slow, 201)
            large_path = f"/items/{large['id']}"
            sender.write(request("GET", large_path) * 32 + request("DELETE", large_path))
            await sender.drain()
            writer.write(request("GET", "/health"))
            assert await response(reader) == {"status": "ok"}
            for _ in range(32):
                assert await response(slow) == large
            await response(slow, 204)

        # SIGTERM between fragments must allow the in-flight request to finish.
        writer.write(increment[:-1])
        await writer.drain()
        proc.send_signal(signal.SIGTERM)
        await asyncio.sleep(.05)
        # Arrange a request boundary exactly at the 16 KiB read limit.
        head = b"GET /health HTTP/1.1\r\nHost: localhost\r\nX-Pad: "
        padded = head + b"a" * (16383 - len(head) - 4) + b"\r\n\r\n"
        writer.write(increment[-1:] + padded + request("GET", "/health"))
        assert (await response(reader))["value"] == clients * iterations + 1
        assert await response(reader) == {"status": "ok"}
        assert await response(reader) == {"status": "ok"}
        assert not await reader.read(1)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--clients", type=int, default=1000)
    parser.add_argument("--iterations", type=int, default=100)
    args = parser.parse_args()
    with server(args.binary, args.threads) as (port, proc):
        asyncio.run(asyncio.wait_for(exercise(port, proc, args.clients, args.iterations), 120))
