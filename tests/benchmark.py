#!/usr/bin/env python3
"""Loopback end-to-end benchmark: client -> IPv6 -> server -> IPv4 backend.

Direct backend measurements are included to expose the Python echo server's cost.
Performance figures are observations, while payload integrity and process health
are checked as test assertions.
"""

import argparse
import json
import os
import platform
import socket
import struct
import subprocess
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ARCH = {"x86_64": "amd64", "AMD64": "amd64", "aarch64": "arm64", "arm64": "arm64"}.get(platform.machine(), platform.machine())
SYSTEM = {"Linux": "linux", "Darwin": "macos", "Windows": "windows"}.get(platform.system(), platform.system().lower())
DEFAULT_BIN = Path(os.environ.get("DST_BIN_DIR", ROOT / "dist" / f"{SYSTEM}-{ARCH}"))
BACKEND_HOST = "127.0.0.2"
FRONTEND_HOST = "127.0.0.1"


def pick_ports():
    # Reserve both protocol families while choosing a pair, then release for the test.
    for _ in range(50):
        sockets = []
        try:
            seed = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sockets.append(seed)
            seed.bind((BACKEND_HOST, 0))
            first = seed.getsockname()[1]
            if first == 65535:
                continue
            seed.close()
            sockets.remove(seed)
            for port in (first, first + 1):
                for family, host in ((socket.AF_INET, BACKEND_HOST), (socket.AF_INET, FRONTEND_HOST), (socket.AF_INET6, "::1")):
                    for kind in (socket.SOCK_STREAM, socket.SOCK_DGRAM):
                        sock = socket.socket(family, kind)
                        sockets.append(sock)
                        if family == socket.AF_INET6:
                            sock.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
                        sock.bind((host, port))
            return first, first + 1
        except OSError:
            pass
        finally:
            for sock in sockets:
                sock.close()
    raise RuntimeError("could not find two free adjacent ports")


def receive_exact(sock, length):
    data = bytearray()
    while len(data) < length:
        chunk = sock.recv(length - len(data))
        if not chunk:
            raise RuntimeError("TCP connection closed during response")
        data.extend(chunk)
    return bytes(data)


class EchoBackend:
    def __init__(self, ports, payload_size):
        self.ports = ports
        self.payload_size = payload_size
        self.stop = threading.Event()
        self.listeners = []
        self.threads = []
        self.errors = []

    def start(self):
        for port in self.ports:
            udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            udp.bind((BACKEND_HOST, port))
            udp.settimeout(0.1)
            tcp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            tcp.bind((BACKEND_HOST, port))
            tcp.listen(64)
            tcp.settimeout(0.1)
            self.listeners += [udp, tcp]
            self.spawn(self.udp_loop, udp)
            self.spawn(self.tcp_loop, tcp)

    def spawn(self, function, *args):
        def guarded():
            try:
                function(*args)
            except OSError as error:
                if not self.stop.is_set():
                    self.errors.append(str(error))
            except Exception as error:
                self.errors.append(str(error))

        thread = threading.Thread(target=guarded, daemon=True)
        thread.start()
        self.threads.append(thread)

    def udp_loop(self, sock):
        while not self.stop.is_set():
            try:
                payload, source = sock.recvfrom(65535)
            except socket.timeout:
                continue
            sock.sendto(payload, source)

    def tcp_loop(self, sock):
        while not self.stop.is_set():
            try:
                connection, _ = sock.accept()
            except socket.timeout:
                continue
            connection.settimeout(2)
            self.spawn(self.tcp_connection, connection)

    def tcp_connection(self, sock):
        with sock:
            while not self.stop.is_set():
                try:
                    payload = receive_exact(sock, self.payload_size)
                except (socket.timeout, OSError, RuntimeError):
                    return
                sock.sendall(payload)

    def close(self):
        self.stop.set()
        for sock in self.listeners:
            sock.close()
        for thread in self.threads:
            thread.join(timeout=3)
        if self.errors:
            raise RuntimeError("echo backend failed: " + "; ".join(self.errors))


def process_metrics(process):
    if os.name != "posix" or not Path(f"/proc/{process.pid}/stat").exists():
        return None
    raw = Path(f"/proc/{process.pid}/stat").read_text()
    fields = raw[raw.rfind(")") + 2 :].split()
    ticks = os.sysconf("SC_CLK_TCK")
    cpu_seconds = (int(fields[11]) + int(fields[12])) / ticks
    rss_kib = 0
    for line in Path(f"/proc/{process.pid}/status").read_text().splitlines():
        if line.startswith("VmRSS:"):
            rss_kib = int(line.split()[1])
            break
    return {"cpu_seconds": cpu_seconds, "rss_kib": rss_kib}


def run_phase(protocol, host, ports, workers, payload_size, duration):
    barrier = threading.Barrier(workers + 1)
    results = []
    errors = []

    def worker(index):
        port = ports[index % len(ports)]
        latencies = []
        operations = 0
        timeouts = 0
        sequence = 0
        try:
            if protocol == "udp":
                sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                sock.settimeout(1)
            else:
                sock = socket.create_connection((host, port), timeout=3)
                sock.settimeout(2)
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            try:
                barrier.wait(timeout=5)
                deadline = time.perf_counter() + duration
                while time.perf_counter() < deadline:
                    payload = struct.pack("!II", index, sequence) + bytes([index % 251]) * (payload_size - 8)
                    begin = time.perf_counter_ns()
                    try:
                        if protocol == "udp":
                            sock.sendto(payload, (host, port))
                            received, _ = sock.recvfrom(65535)
                        else:
                            sock.sendall(payload)
                            received = receive_exact(sock, payload_size)
                    except socket.timeout:
                        timeouts += 1
                        if protocol == "udp":
                            sock.close()
                            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                            sock.settimeout(1)
                            continue
                        raise
                    if received != payload:
                        raise AssertionError(f"{protocol} payload mismatch at worker {index}, sequence {sequence}")
                    latencies.append((time.perf_counter_ns() - begin) / 1_000_000)
                    operations += 1
                    sequence += 1
                results.append((operations, timeouts, latencies))
            finally:
                sock.close()
        except Exception as error:
            errors.append(str(error))
            try:
                barrier.abort()
            except Exception:
                pass

    threads = [threading.Thread(target=worker, args=(index,)) for index in range(workers)]
    for thread in threads:
        thread.start()
    barrier.wait(timeout=5)
    start = time.perf_counter()
    for thread in threads:
        thread.join(timeout=duration + 5)
    elapsed = time.perf_counter() - start
    if any(thread.is_alive() for thread in threads):
        raise RuntimeError(f"{protocol} workers did not finish")
    if errors:
        raise RuntimeError(f"{protocol} phase failed: {'; '.join(errors)}")
    latencies = sorted(value for _, _, samples in results for value in samples)
    if not latencies:
        raise RuntimeError(f"{protocol} phase returned no valid responses")
    completed = sum(count for count, _, _ in results)
    timeouts = sum(count for _, count, _ in results)

    def percentile(fraction):
        return round(latencies[min(len(latencies) - 1, int((len(latencies) - 1) * fraction))], 3)

    return {
        "completed": completed,
        "timeouts": timeouts,
        "elapsed_seconds": round(elapsed, 3),
        "round_trips_per_second": round(completed / elapsed, 1),
        "payload_bytes_per_direction_per_second": round(completed * payload_size / elapsed),
        "latency_ms": {"p50": percentile(0.50), "p95": percentile(0.95), "p99": percentile(0.99)},
    }


def pick_tunnel_port(ports):
    for _ in range(20):
        with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as sock:
            sock.bind(("::1", 0))
            port = sock.getsockname()[1]
            if port not in ports:
                return port
    raise RuntimeError("could not find a TCP tunnel port")


def launch_pair(bin_dir, ports, tunnel_port=0):
    suffix = ".exe" if SYSTEM == "windows" else ""
    common = ["--ports", f"{ports[0]},{ports[1]}", "--protocol", "both", "--log-level", "0"]
    tunnel_server = ["--udp-tunnel-port", str(tunnel_port)] if tunnel_port else []
    tunnel_client = ["--udp-transport", "tcp", "--udp-tunnel-port", str(tunnel_port)] if tunnel_port else []
    server = subprocess.Popen(
        [str(bin_dir / f"dst-server{suffix}"), *common, "--listen-host", "::1", "--target-host", BACKEND_HOST, *tunnel_server],
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
    )
    client = subprocess.Popen(
        [str(bin_dir / f"dst-client{suffix}"), *common, "--host", "::1", *tunnel_client],
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
    )
    return client, server


def wait_ready(processes, ports):
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        for process in processes:
            if process.poll() is not None:
                raise RuntimeError(f"mapper exited early: {process.stderr.read()}")
        try:
            for port in ports:
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
                    probe.settimeout(0.2)
                    probe.sendto(b"ready", (FRONTEND_HOST, port))
                    response, _ = probe.recvfrom(1024)
                    if response != b"ready":
                        raise RuntimeError("readiness probe payload mismatch")
            return
        except socket.timeout:
            time.sleep(0.1)
    raise RuntimeError("mapper did not become ready within eight seconds")


def stop_pair(processes):
    for process in processes:
        if process.poll() is None:
            process.terminate()
    for process in processes:
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin-dir", type=Path, default=DEFAULT_BIN)
    parser.add_argument("--duration", type=float, default=2.0, help="seconds per protocol and path")
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--payload", type=int, default=256, help="bytes per request and response")
    parser.add_argument("--json", type=Path, help="save machine-readable results")
    options = parser.parse_args()
    if options.duration <= 0 or options.workers < 1 or not 8 <= options.payload <= 1400:
        parser.error("duration > 0, workers >= 1, and 8 <= payload <= 1400 are required")
    for role in ("client", "server"):
        executable = options.bin_dir / f"dst-{role}{'.exe' if SYSTEM == 'windows' else ''}"
        if not executable.is_file():
            parser.error(f"missing {executable}; run ./build.sh first")
    ports = pick_ports()
    backend = EchoBackend(ports, options.payload)
    backend.start()
    processes = ()
    report = {"ports": ports, "workers": options.workers, "payload_bytes": options.payload, "duration_seconds": options.duration, "results": {}}
    try:
        processes = launch_pair(options.bin_dir, ports)
        wait_ready(processes, ports)
        for protocol in ("udp", "tcp"):
            direct = run_phase(protocol, BACKEND_HOST, ports, options.workers, options.payload, options.duration)
            before = [process_metrics(process) for process in processes]
            forwarded = run_phase(protocol, FRONTEND_HOST, ports, options.workers, options.payload, options.duration)
            after = [process_metrics(process) for process in processes]
            if all(before) and all(after):
                forwarded["mapper_cpu_seconds"] = round(sum(b["cpu_seconds"] - a["cpu_seconds"] for a, b in zip(before, after)), 3)
                forwarded["mapper_rss_kib"] = {role: sample["rss_kib"] for role, sample in zip(("client", "server"), after)}
            for process in processes:
                if process.poll() is not None:
                    raise RuntimeError(f"mapper exited during {protocol} benchmark: {process.stderr.read()}")
            report["results"][protocol] = {"direct": direct, "forwarded": forwarded}
            print(f"{protocol.upper()} direct {direct['round_trips_per_second']} rps, "
                  f"p95 {direct['latency_ms']['p95']} ms | forwarded "
                  f"{forwarded['round_trips_per_second']} rps, p95 {forwarded['latency_ms']['p95']} ms, "
                  f"timeouts {forwarded['timeouts']}")
        stop_pair(processes)
        processes = launch_pair(options.bin_dir, ports, pick_tunnel_port(ports))
        wait_ready(processes, ports)
        before = [process_metrics(process) for process in processes]
        tunneled = run_phase("udp", FRONTEND_HOST, ports, options.workers, options.payload, options.duration)
        after = [process_metrics(process) for process in processes]
        if all(before) and all(after):
            tunneled["mapper_cpu_seconds"] = round(sum(b["cpu_seconds"] - a["cpu_seconds"] for a, b in zip(before, after)), 3)
            tunneled["mapper_rss_kib"] = {role: sample["rss_kib"] for role, sample in zip(("client", "server"), after)}
        for process in processes:
            if process.poll() is not None:
                raise RuntimeError(f"mapper exited during UDP over TCP benchmark: {process.stderr.read()}")
        report["results"]["udp_over_tcp"] = {"direct": report["results"]["udp"]["direct"], "forwarded": tunneled}
        print(f"UDP over TCP forwarded {tunneled['round_trips_per_second']} rps, "
              f"p95 {tunneled['latency_ms']['p95']} ms, timeouts {tunneled['timeouts']}")
        if options.json:
            options.json.parent.mkdir(parents=True, exist_ok=True)
            options.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            print(f"Saved {options.json}")
    finally:
        stop_pair(processes)
        backend.close()


if __name__ == "__main__":
    main()
