"""Scheduled TLS connection churn against the disposable server only."""
from __future__ import annotations

import contextlib
import socket
import subprocess
import threading
import time
from collections import Counter

from tests.bench.bench_http_arrivals import Request
from tests.e2e.base import E2EStack
from tests.e2e.test_10_pqc_tls_pg import _find_openssl


@contextlib.contextmanager
def drop_initial(server_port: int):
    """One local client, one local server, one intentionally lost client datagram."""
    counts = Counter()
    server = ("127.0.0.1", server_port)
    stopped = threading.Event()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as relay:
        relay.bind(("127.0.0.1", 0))
        relay.settimeout(0.01)

        def forward():
            client = None
            while not stopped.is_set():
                try:
                    data, peer = relay.recvfrom(65535)
                except socket.timeout:
                    continue
                if peer == server:
                    if client:
                        counts["server_datagrams"] += 1
                        relay.sendto(data, client)
                elif client is None:
                    client = peer
                    counts["discarded_client_datagrams"] += 1
                elif peer == client:
                    counts["forwarded_client_datagrams"] += 1
                    relay.sendto(data, server)

        thread = threading.Thread(target=forward)
        thread.start()
        try:
            yield relay.getsockname()[1], counts
        finally:
            stopped.set()
            thread.join()


def tls(stack: E2EStack, curl: str, timeout: float) -> tuple[list[Request], dict]:
    article, _ = stack.ensure_articles()
    route = f"/api/binary/article/{article}.aeds"
    status, _, _, reference = stack.req("GET", route)
    if status != 200 or not reference.startswith(b"AEDS"):
        raise RuntimeError("Missing reference article")
    version = subprocess.check_output([curl, "-q", "--version"], text=True, timeout=5)
    features = next(line.split() for line in version.splitlines() if line.startswith("Features:"))
    cert, key = stack.tmpdir / "server.crt", stack.tmpdir / "server.key"
    subprocess.run([_find_openssl(), "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                    "-nodes", "-days", "2", "-subj", "/CN=127.0.0.1", "-addext", "basicConstraints=critical,CA:TRUE",
                    "-addext", "subjectAltName=IP:127.0.0.1", "-keyout", key, "-out", cert],
                   check=True, capture_output=True, timeout=10)
    key.chmod(0o600)
    stack.server.stop()
    origin = f"https://127.0.0.1:{stack.http_port}"
    env = dict(stack.env, FSUSBLOG_TLS_CERT_PATH=str(cert), FSUSBLOG_TLS_KEY_PATH=str(key),
               FSUSBLOG_HTTP2="1", FSUSBLOG_HTTP3="1", FSUSBLOG_PUBLIC_ORIGIN=origin)
    stack.server.proc = subprocess.Popen(
        [stack.server_bin, "--host", "127.0.0.1", "--port", str(stack.http_port)],
        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    packets = Counter()
    lock = threading.Lock()

    def fetch(protocol: str, relay: int | None = None) -> tuple[int, int]:
        flag = {"1.1": "--http1.1", "2": "--http2", "3": "--http3-only"}[protocol]
        command = [curl, "-q", "--silent", "--noproxy", "*", "--proto", "=https", flag,
                   "--cacert", str(cert), "--max-time", str(timeout), "--write-out", "\n%{http_version} %{http_code}"]
        if protocol != "3":
            command.append("--tlsv1.3")
        if relay:
            command += ["--connect-to", f"127.0.0.1:{stack.http_port}:127.0.0.1:{relay}"]
        try:
            response = subprocess.run([*command, origin + route], capture_output=True, timeout=timeout + 1)
        except subprocess.TimeoutExpired as exc:
            raise TimeoutError from exc
        if response.returncode == 28:
            raise TimeoutError
        if response.returncode:
            raise OSError(f"curl exit {response.returncode}")
        body, _, metadata = response.stdout.rpartition(b"\n")
        negotiated, code = metadata.decode("ascii").split()
        if negotiated != protocol or (code == "200" and body != reference):
            raise ValueError("Unexpected protocol or payload")
        return int(code), len(body)

    deadline = time.monotonic() + 15
    while True:
        try:
            if fetch("1.1")[0] == 200:
                break
        except OSError:
            pass
        if stack.server.proc.poll() is not None or time.monotonic() >= deadline:
            raise RuntimeError("Verified TLS 1.3 readiness failed")
        time.sleep(0.1)

    def lossy(_):
        with drop_initial(stack.http_port) as (port, counts):
            try:
                status, size = fetch("3", port)
            finally:
                with lock:
                    packets.update(counts)
        if counts["discarded_client_datagrams"] != 1 or not counts["server_datagrams"]:
            raise ValueError("Expected the QUIC client to recover through the relay")
        return status, size

    reads = [Request("tls-h1", route, action=lambda _: fetch("1.1"))]
    skipped = []
    if "HTTP2" in features:
        reads.append(Request("tls-h2", route, action=lambda _: fetch("2")))
    else:
        skipped.append("H2 unavailable in curl")
    if "HTTP3" in features:
        reads.append(Request("tls-h3", route, action=lambda _: fetch("3")))
        reads = reads * 5 + [Request("tls-h3-loss", route, action=lossy)]
    else:
        skipped.append("H3 and simulated loss unavailable in curl")
    return reads, dict(curl=version.splitlines()[0], skipped=skipped, relay_packets=packets)
