#!/usr/bin/env python3
"""Local IPv4/IPv6 UDP and TCP round-trip checks for both binaries."""
import socket
import subprocess
import tempfile
import threading
import time
import os
import platform
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ARCH = {"x86_64": "amd64", "AMD64": "amd64", "aarch64": "arm64", "arm64": "arm64"}.get(platform.machine(), platform.machine())
SYSTEM = {"Linux": "linux", "Darwin": "macos", "Windows": "windows"}.get(platform.system(), platform.system().lower())
BIN = Path(os.environ.get("DST_BIN_DIR", ROOT / "dist" / f"{SYSTEM}-{ARCH}"))


def binary(role):
    return str(BIN / f"dst-{role}{'.exe' if SYSTEM == 'windows' else ''}")


def receive_exact(sock, length):
    data = bytearray()
    while len(data) < length:
        chunk = sock.recv(length - len(data))
        if not chunk:
            raise RuntimeError("connection closed before complete frame")
        data.extend(chunk)
    return bytes(data)


def echo_server(family, host, port, stop):
    sock = socket.socket(family, socket.SOCK_DGRAM)
    sock.bind((host, port))
    sock.settimeout(0.1)
    try:
        while not stop.is_set():
            try:
                payload, source = sock.recvfrom(65535)
            except socket.timeout:
                continue
            sock.sendto(b"reply:" + payload, source)
    finally:
        sock.close()


def tcp_echo_server(family, host, port, stop):
    with socket.socket(family, socket.SOCK_STREAM) as listener:
        listener.bind((host, port))
        listener.listen(8)
        listener.settimeout(0.1)
        while not stop.is_set():
            try:
                connection, _ = listener.accept()
            except socket.timeout:
                continue
            with connection:
                connection.settimeout(2)
                connection.sendall(b"reply:" + connection.recv(1024))


def check(role, ports):
    stop = threading.Event()
    family = socket.AF_INET6 if role == "client" else socket.AF_INET
    target_host = "::1" if role == "client" else "127.0.0.1"
    threads = [threading.Thread(target=echo_server, args=(family, target_host, port, stop)) for port in ports]
    threads += [threading.Thread(target=tcp_echo_server, args=(family, target_host, port, stop)) for port in ports]
    for thread in threads:
        thread.start()
    args = [binary(role), "--ports", f"{ports[0]},{ports[1]}", "--protocol", "both"]
    args += ["--host", "::1"] if role == "client" else ["--listen-host", "::1"]
    process = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        time.sleep(2.5 if role == "server" else 0.3)
        if process.poll() is not None:
            raise RuntimeError(f"{role} exited: {process.stdout.read()}")
        for port in ports:
            source_family = socket.AF_INET if role == "client" else socket.AF_INET6
            source_host = "127.0.0.1" if role == "client" else "::1"
            clients = [socket.socket(source_family, socket.SOCK_DGRAM) for _ in range(2)]
            try:
                for sock in clients:
                    sock.settimeout(2)
                for index, sock in enumerate(clients):
                    payload = f"player-{index}".encode() if index == 0 else bytes(range(256)) * 5
                    sock.sendto(payload, (source_host, port))
                    actual, _ = sock.recvfrom(65535)
                    assert actual == b"reply:" + payload, (role, port, actual)
            finally:
                for sock in clients:
                    sock.close()
            with socket.create_connection((source_host, port), 2) as client:
                client.settimeout(2)
                client.sendall(b"tcp-player")
                actual = client.recv(1024)
                assert actual == b"reply:tcp-player", (role, port, actual)
    finally:
        process.terminate()
        process.wait(timeout=5)
        stop.set()
        for thread in threads:
            thread.join(timeout=2)


def check_legacy():
    stop = threading.Event()
    thread = threading.Thread(target=echo_server, args=(socket.AF_INET, "127.0.0.1", 39196, stop))
    thread.start()
    process = subprocess.Popen(
        [binary("client"), "-l", "127.0.0.1:39195", "-r", "127.0.0.1:39196", "-u"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )
    try:
        time.sleep(0.2)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.settimeout(2)
            sock.sendto(b"legacy", ("127.0.0.1", 39195))
            actual, _ = sock.recvfrom(65535)
            assert actual == b"reply:legacy", actual
    finally:
        process.terminate()
        process.wait(timeout=5)
        stop.set()
        thread.join(timeout=2)


def check_legacy_tcp():
    ready = threading.Event()

    def echo_once():
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
            listener.bind(("127.0.0.1", 39198))
            listener.listen(1)
            ready.set()
            connection, _ = listener.accept()
            with connection:
                connection.sendall(b"reply:" + connection.recv(1024))

    thread = threading.Thread(target=echo_once)
    thread.start()
    ready.wait(2)
    process = subprocess.Popen(
        [binary("client"), "-l", "127.0.0.1:39197", "-r", "127.0.0.1:39198", "-t"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )
    try:
        time.sleep(0.2)
        with socket.create_connection(("127.0.0.1", 39197), 2) as client:
            client.settimeout(2)
            client.sendall(b"legacy-tcp")
            assert client.recv(1024) == b"reply:legacy-tcp"
    finally:
        process.terminate()
        process.wait(timeout=5)
        thread.join(timeout=2)


def check_config_override():
    stop = threading.Event()
    thread = threading.Thread(target=echo_server, args=(socket.AF_INET6, "::1", 39213, stop))
    thread.start()
    with tempfile.TemporaryDirectory() as temporary:
        path = Path(temporary) / "client.conf"
        path.write_text("host=localhost\nports=39211,39212\nprotocol=tcp\n", encoding="utf-8")
        process = subprocess.Popen(
            [binary("client"), f"--config={path}", "--ports=39213,39214", "--protocol=udp"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        )
        try:
            time.sleep(0.2)
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
                client.settimeout(2)
                client.sendto(b"configured", ("127.0.0.1", 39213))
                actual, _ = client.recvfrom(1024)
                assert actual == b"reply:configured", actual
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as tcp:
                assert tcp.connect_ex(("127.0.0.1", 39213)) != 0
        finally:
            process.terminate()
            process.wait(timeout=5)
            stop.set()
            thread.join(timeout=2)


def check_udp_over_tcp():
    ports = (39231, 39232)
    tunnel_port = 39230
    stop = threading.Event()
    threads = [threading.Thread(target=echo_server, args=(socket.AF_INET, "127.0.0.2", port, stop)) for port in ports]
    threads += [threading.Thread(target=tcp_echo_server, args=(socket.AF_INET, "127.0.0.2", port, stop)) for port in ports]
    for thread in threads:
        thread.start()
    server_args = [binary("server"), "--listen-host", "::1", "--target-host", "127.0.0.2",
                   "--ports", f"{ports[0]},{ports[1]}", "--udp-tunnel-port", str(tunnel_port), "--protocol", "both"]
    server = subprocess.Popen(
        server_args,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )
    client = subprocess.Popen(
        [binary("client"), "--host", "::1", "--ports", f"{ports[0]},{ports[1]}",
         "--udp-transport", "tcp", "--udp-tunnel-port", str(tunnel_port), "--protocol", "both"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )
    try:
        time.sleep(2.5)
        for process in (server, client):
            if process.poll() is not None:
                raise RuntimeError(f"tunnel process exited: {process.stdout.read()}")
        for port in ports:
            players = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(2)]
            try:
                for index, player in enumerate(players):
                    player.settimeout(4)
                    payload = (f"tunnel-{port}-{index}".encode() * 50)[:1400]
                    player.sendto(payload, ("127.0.0.1", port))
                    actual, _ = player.recvfrom(65535)
                    assert actual == b"reply:" + payload, (port, index, actual)
            finally:
                for player in players:
                    player.close()
            with socket.create_connection(("127.0.0.1", port), 2) as tcp:
                tcp.settimeout(2)
                tcp.sendall(b"game-tcp")
                assert tcp.recv(1024) == b"reply:game-tcp"
            with socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as direct:
                direct.settimeout(2)
                direct.sendto(b"direct-still-works", ("::1", port))
                actual, _ = direct.recvfrom(1024)
                assert actual == b"reply:direct-still-works"
        with socket.create_connection(("::1", tunnel_port), 2) as malformed:
            malformed.sendall(b"BAD!\x2a\xcf\x00\x00")
            malformed.settimeout(2)
            assert malformed.recv(1) == b""
        with socket.create_connection(("::1", tunnel_port), 2) as malformed:
            malformed.sendall(b"DPM1" + ports[0].to_bytes(2, "big") + b"\x00\x00\xff\xff")
            malformed.settimeout(2)
            assert malformed.recv(1) == b""
        with socket.create_connection(("::1", tunnel_port), 2) as forbidden:
            forbidden.sendall(b"DPM1" + (ports[1] + 1).to_bytes(2, "big") + b"\x00\x00")
            forbidden.settimeout(2)
            assert forbidden.recv(1) == b""
        with socket.create_connection(("::1", tunnel_port), 2) as framed:
            framed.settimeout(2)
            framed.sendall(b"DPM1")
            framed.sendall(ports[0].to_bytes(2, "big") + b"\x00\x00")
            payload = b"split-frame"
            frame = len(payload).to_bytes(2, "big") + payload
            framed.sendall(frame[:1])
            framed.sendall(frame[1:])
            length = int.from_bytes(receive_exact(framed, 2), "big")
            assert receive_exact(framed, length) == b"reply:" + payload
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as persistent:
            persistent.settimeout(1)
            persistent.sendto(b"before-restart", ("127.0.0.1", ports[0]))
            assert persistent.recvfrom(1024)[0] == b"reply:before-restart"
            server.terminate()
            server.wait(timeout=5)
            server = subprocess.Popen(server_args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            deadline = time.monotonic() + 6
            while time.monotonic() < deadline:
                if server.poll() is not None:
                    raise RuntimeError(f"restarted server exited: {server.stdout.read()}")
                persistent.sendto(b"after-restart", ("127.0.0.1", ports[0]))
                try:
                    if persistent.recvfrom(1024)[0] == b"reply:after-restart":
                        break
                except socket.timeout:
                    pass
            else:
                raise AssertionError("UDP tunnel did not reconnect after server restart")
    finally:
        for process in (client, server):
            process.terminate()
            process.wait(timeout=5)
        stop.set()
        for thread in threads:
            thread.join(timeout=2)


if __name__ == "__main__":
    check("client", (39191, 39192))
    check("server", (39193, 39194))
    check_legacy()
    check_legacy_tcp()
    check_config_override()
    check_udp_over_tcp()
    print("client/server dual-port UDP/TCP, UDP over TCP, legacy mode, and config overrides passed")
