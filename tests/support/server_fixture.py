"""Isolated fsusblog-server lifecycle fixture for E2E and fault-injection tests."""
from __future__ import annotations

import http.client
import pathlib
import subprocess
import time

from .binaries import bin_path
from .pg_cluster import free_tcp_port


class ServerFixture:
    """Starts and stops an isolated loopback fsusblog-server process."""

    def __init__(
        self,
        env: dict[str, str],
        *,
        port: int | None = None,
        host: str = "127.0.0.1",
        server_bin: pathlib.Path | None = None,
        ready_path: str = "/healthz",
        ready_headers: dict[str, str] | None = None,
        startup_timeout_s: float = 15.0,
    ) -> None:
        self.host = host
        self.port = port or free_tcp_port()
        self.origin = f"http://{self.host}:{self.port}"
        self.env = env.copy()
        self.env.setdefault("FSUSBLOG_PUBLIC_ORIGIN", self.origin)
        self.server_bin = server_bin or bin_path("fsusblog-server")
        self.ready_path = ready_path
        self.ready_headers = dict(ready_headers or {})
        self.startup_timeout_s = startup_timeout_s
        self.proc: subprocess.Popen[bytes] | None = None
        self.stdout_bytes: bytes = b""
        self.stderr_bytes: bytes = b""

    def __enter__(self) -> ServerFixture:
        self.start()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.stop()

    def start(self) -> None:
        self.proc = subprocess.Popen(
            [str(self.server_bin), "--host", self.host, "--port", str(self.port)],
            env=self.env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        deadline = time.monotonic() + self.startup_timeout_s
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                self._drain_pipes()
                raise RuntimeError(
                    f"fsusblog-server exited prematurely (rc={self.proc.returncode}):\n"
                    f"{self.stderr_bytes.decode('utf-8', errors='replace')[-2000:]}"
                )
            try:
                conn = http.client.HTTPConnection(self.host, self.port, timeout=1.0)
                conn.request("GET", self.ready_path, headers=self.ready_headers)
                resp = conn.getresponse()
                resp.read()
                conn.close()
                if resp.status == 200:
                    return
            except OSError:
                pass
            time.sleep(0.05)

        self.stop()
        raise RuntimeError(
            f"fsusblog-server failed to become ready at {self.origin}{self.ready_path} "
            f"within {self.startup_timeout_s:.1f}s:\n"
            f"{self.stderr_bytes.decode('utf-8', errors='replace')[-2000:]}"
        )

    def _drain_pipes(self) -> None:
        if self.proc is None:
            return
        try:
            out, err = self.proc.communicate(timeout=5.0)
            self.stdout_bytes = out or b""
            self.stderr_bytes = err or b""
        except subprocess.TimeoutExpired:
            self.proc.kill()
            out, err = self.proc.communicate(timeout=5.0)
            self.stdout_bytes = out or b""
            self.stderr_bytes = err or b""

    def stop(self) -> None:
        if self.proc is None:
            return
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self._drain_pipes()
        self.proc = None
