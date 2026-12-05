"""Run wrk against a fresh local server per case; print CSV to stdout."""
import argparse
import csv
import http.client
import os
from pathlib import Path
import socket
import subprocess
import sys
import time


def measure(binary, threads, clients, seconds, scenario):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    server = subprocess.Popen([binary, "--port", str(port), "--threads", str(threads)])
    http_client = None
    try:
        for _ in range(500):
            try:
                http_client = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                http_client.connect()
                break
            except ConnectionRefusedError:
                if server.poll() is not None:
                    raise RuntimeError("server failed to start")
                time.sleep(.01)
        for _ in range(128):
            http_client.request("POST", "/items", '{"name":"seed","value":0}',
                                {"Content-Type": "application/json"})
            result = http_client.getresponse()
            assert result.status == 201
            result.read()
        http_client.close()
        cmd = ["wrk", "-t4", f"-c{clients}", f"-d{seconds}s", "--timeout", "10s",
               "-s", str(Path(__file__).with_name("load.lua")), f"http://127.0.0.1:{port}",
               "--", scenario]
        peak = 0
        with subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True) as load:
            while load.poll() is None:
                rss = subprocess.check_output(["ps", "-o", "rss=", "-p", str(server.pid)], text=True)
                peak = max(peak, int(rss))
                time.sleep(.25)
            output = load.stdout.read()
            if load.returncode:
                raise RuntimeError(output)
        fields = next(line.split()[1:] for line in output.splitlines() if line.startswith("RESULT "))
        return [scenario, threads, clients, seconds, *fields, round(peak / 1024, 1)]
    finally:
        if http_client:
            http_client.close()
        server.terminate()
        try:
            code = server.wait(timeout=8)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
            raise
        if code:
            raise RuntimeError(f"server exited with {code}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", default="./build/server")
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--threads", type=int, nargs="+", default=[os.cpu_count() or 1])
    parser.add_argument("--clients", type=int, nargs="+", default=[100, 1000, 10000])
    parser.add_argument("--scenarios", nargs="+", choices=list("ABCDE"), default=list("ABCDE"))
    args = parser.parse_args()
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow("scenario threads clients seconds rps p50_ms p99_ms p999_ms completed http_errors connect_errors read_errors write_errors timeouts rss_mib".split())
    for threads in args.threads:
        for clients in args.clients:
            for case in args.scenarios:
                writer.writerow(measure(args.binary, threads, clients, args.seconds, case))
                sys.stdout.flush()
