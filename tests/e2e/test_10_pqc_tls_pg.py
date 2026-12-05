"""Full-chain zero-plaintext PQ-TLS 1.3 E2E tests (HTTPS/h2 + HTTP/3 + PG 18 TLS 1.3 SCRAM-SHA-256-PLUS)."""
from __future__ import annotations

import os
import pathlib
import shutil
import subprocess
import tempfile
import time
import unittest

from tests.support.binaries import bin_path
from tests.support.pg_cluster import TempPgCluster, free_tcp_port


def _find_curl() -> str | None:
    for cand in ("/opt/homebrew/opt/curl/bin/curl", "/usr/local/opt/curl/bin/curl", shutil.which("curl")):
        if cand and pathlib.Path(cand).exists():
            return cand
    return None


def _find_openssl() -> str:
    for cand in ("/opt/homebrew/opt/openssl@3/bin/openssl", "/usr/local/opt/openssl@3/bin/openssl", shutil.which("openssl")):
        if cand and pathlib.Path(cand).exists():
            return cand
    return "openssl"


class FullChainPqTlsE2ETest(unittest.TestCase):
    def test_01_pg18_tls13_scram_plus_and_server_zero_plaintext_https_h2_h3(self) -> None:
        curl_bin = _find_curl()
        self.assertIsNotNone(curl_bin, "curl binary is required for full-chain PQ-TLS E2E verification")
        assert curl_bin is not None

        with TempPgCluster(prefix="fsus_pqtls_pg_", db_name="fsus_pqtls", auth_mode="scram", enable_ssl=True) as pg:
            # 1. Native C++ PG 18 TLS 1.3 + SCRAM-SHA-256-PLUS channel binding live test
            pg_test_env = os.environ.copy()
            pg_test_env["FSUSBLOG_DB"] = pg.conn_uri()
            pg_test_env["FSUSBLOG_DB_TLS"] = pg.conn_uri()
            res = subprocess.run(
                [str(bin_path("fsusblog-test-pg")), "--filter", "pg.tls13_scram_plus"],
                env=pg_test_env,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(res.returncode, 0, f"pg.tls13_scram_plus failed:\n{res.stdout}\n{res.stderr}")
            self.assertIn("SCRAM-SHA-256-PLUS channel binding=true", res.stdout)

            # 2. Apply schema via fsusblog-cli over PG 18 TLS 1.3 (verify-full)
            pg.apply_schema()

            # 3. Launch fsusblog-server with native TCP PQ-TLS 1.3 + UDP HTTP/3 + PG 18 TLS 1.3
            with tempfile.TemporaryDirectory(prefix="fsus_pqtls_srv_", dir="/tmp") as tmp_s:
                tmp = pathlib.Path(tmp_s)
                cert_p = tmp / "srv.crt"
                key_p = tmp / "srv.key"
                subprocess.run(
                    [
                        _find_openssl(), "req", "-x509", "-newkey", "ec",
                        "-pkeyopt", "ec_paramgen_curve:prime256v1",
                        "-nodes", "-days", "1",
                        "-subj", "/CN=127.0.0.1",
                        "-addext", "basicConstraints=critical,CA:TRUE",
                        "-addext", "subjectAltName=IP:127.0.0.1,DNS:localhost",
                        "-keyout", str(key_p),
                        "-out", str(cert_p),
                    ],
                    check=True,
                    capture_output=True,
                )
                os.chmod(key_p, 0o600)

                port = free_tcp_port()
                srv_env = os.environ.copy()
                srv_env["FSUSBLOG_DB"] = pg.conn_uri()
                srv_env["FSUSBLOG_BIND_HOST"] = "127.0.0.1"
                srv_env["FSUSBLOG_PORT"] = str(port)
                srv_env["FSUSBLOG_PUBLIC_ORIGIN"] = f"https://127.0.0.1:{port}"
                srv_env["FSUSBLOG_TLS_CERT_PATH"] = str(cert_p)
                srv_env["FSUSBLOG_TLS_KEY_PATH"] = str(key_p)
                srv_env["FSUSBLOG_HTTP3"] = "1"
                srv_env["FSUSBLOG_HTTP2"] = "1"
                srv_env["FSUSBLOG_ADMIN_ENABLED"] = "false"

                log_f = (tmp / "server.log").open("wb")
                proc = subprocess.Popen(
                    [str(bin_path("fsusblog-server"))],
                    env=srv_env,
                    stdout=log_f,
                    stderr=subprocess.STDOUT,
                )
                try:
                    base = f"https://127.0.0.1:{port}"
                    ready = False
                    deadline = time.monotonic() + 15.0
                    while time.monotonic() < deadline:
                        if proc.poll() is not None:
                            log_f.close()
                            raise AssertionError(
                                f"fsusblog-server exited early (rc={proc.returncode}):\n"
                                + (tmp / "server.log").read_text(errors="replace")
                            )
                        probe = subprocess.run(
                            [curl_bin, "-sS", "--http2", "--tlsv1.3", "--noproxy", "*", "--cacert", str(cert_p), f"{base}/healthz"],
                            capture_output=True,
                            text=True,
                            timeout=5,
                        )
                        if probe.returncode == 0 and probe.stdout.strip() == "ok":
                            ready = True
                            break
                        time.sleep(0.15)
                    self.assertTrue(ready, "fsusblog-server failed to become ready over native TCP PQ-TLS 1.3")

                    # Verify HTTP/2 over native TCP PQ-TLS 1.3 + HSTS + AES_256_GCM_SHA384
                    h2 = subprocess.run(
                        [
                            curl_bin, "-v", "-sS", "--http2", "--tlsv1.3", "--noproxy", "*",
                            "--cacert", str(cert_p), "-D", "-",
                            "--write-out", "\n__META__ %{http_version} %{http_code}",
                            f"{base}/readyz",
                        ],
                        capture_output=True,
                        timeout=10,
                    )
                    self.assertEqual(h2.returncode, 0, h2.stderr.decode("utf-8", errors="replace"))
                    self.assertIn(b"ready\n__META__ 2 200", h2.stdout)
                    self.assertIn(b"strict-transport-security:", h2.stdout.lower())
                    self.assertIn(b"TLS_AES_256_GCM_SHA384", h2.stderr)

                    # Verify HTTP/1.1 over native TCP PQ-TLS 1.3
                    h1 = subprocess.run(
                        [
                            curl_bin, "-sS", "--http1.1", "--tlsv1.3", "--noproxy", "*",
                            "--cacert", str(cert_p),
                            "--write-out", "\n__META__ %{http_version} %{http_code}",
                            f"{base}/healthz",
                        ],
                        capture_output=True,
                        text=True,
                        timeout=10,
                    )
                    self.assertEqual(h1.returncode, 0, h1.stderr)
                    self.assertIn("ok\n__META__ 1.1 200", h1.stdout)

                    # Verify plaintext HTTP is strictly rejected on the TCP port
                    plain = subprocess.run(
                        [curl_bin, "-s", "--max-time", "2", "--noproxy", "*", f"http://127.0.0.1:{port}/healthz"],
                        capture_output=True,
                        timeout=5,
                    )
                    self.assertNotEqual(plain.returncode, 0, "Plaintext HTTP must be rejected when TLS is enabled")

                    # Verify HTTP/3 over UDP on the exact same port if curl supports HTTP3
                    ver = subprocess.run([curl_bin, "--version"], capture_output=True, text=True, timeout=5)
                    if "HTTP3" in ver.stdout:
                        h3 = subprocess.run(
                            [
                                curl_bin, "-sS", "--http3-only", "--noproxy", "*",
                                "--cacert", str(cert_p),
                                "--write-out", "\n__META__ %{http_version} %{http_code}",
                                f"{base}/healthz",
                            ],
                            capture_output=True,
                            text=True,
                            timeout=10,
                        )
                        self.assertEqual(h3.returncode, 0, h3.stderr)
                        self.assertIn("ok\n__META__ 3 200", h3.stdout)
                finally:
                    proc.terminate()
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait(timeout=5)
                    log_f.close()


if __name__ == "__main__":
    unittest.main()
