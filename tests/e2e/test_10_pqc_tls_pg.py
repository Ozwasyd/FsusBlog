"""Full-chain zero-plaintext PQ-TLS 1.3 & Phase 4 PQC identity E2E tests."""
from __future__ import annotations

import base64
import hashlib
import hmac
import json
import os
import pathlib
import shutil
import struct
import subprocess
import tempfile
import time
import unittest
import uuid

from tests.e2e.base import shared_stack
from tests.support.aeds_client import (
    decode_aeds,
    decode_mfa_challenge_result_proof,
    decode_passkey_login_begin,
    decode_passkey_register_begin,
    encode_aeds,
    solve_pow_challenge,
)
from tests.support.binaries import bin_path
from tests.support.http_client import cookie_header, parse_cookie_jar
from tests.support.pg_cluster import TempPgCluster, free_tcp_port
from tests.support.webauthn import SoftPasskey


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

    def test_02_pq_device_binding_argon2id_recovery_and_totp_sha512(self) -> None:
        s = shared_stack()
        cli_bin = str(bin_path("fsusblog-cli"))

        def cli_mldsa65_keygen(path: pathlib.Path) -> dict[str, object]:
            res = subprocess.run(
                [cli_bin, "keystore", "mldsa65-keygen", str(path)],
                capture_output=True, text=True, timeout=15, check=True,
            )
            return json.loads(res.stdout)

        def cli_mldsa65_sign(path: pathlib.Path, ctx: str, *, msg: str | None = None, msg_hex: str | None = None) -> dict[str, object]:
            cmd = [cli_bin, "keystore", "mldsa65-sign", str(path), "--ctx", ctx]
            if msg_hex is not None:
                cmd.extend(["--msg-hex", msg_hex])
            elif msg is not None:
                cmd.extend(["--msg", msg])
            res = subprocess.run(cmd, capture_output=True, text=True, timeout=15, check=True)
            return json.loads(res.stdout)

        def mfa_single_field(frame_type: int, text: str) -> bytes:
            b = text.encode("utf-8")
            return encode_aeds(frame_type, struct.pack("<iii", 0, len(b), len(b)) + b)

        def decode_mfa_setup_start(raw: bytes) -> tuple[str, str]:
            ft, pay = decode_aeds(raw)
            self.assertEqual(ft, 48)
            off0, len0 = struct.unpack_from("<ii", pay, 4)
            off1, len1 = struct.unpack_from("<ii", pay, 12)
            blob = pay[40:]
            return blob[off0 : off0 + len0].decode("utf-8"), blob[off1 : off1 + len1].decode("utf-8")

        def totp_sha512(b32_secret: str) -> str:
            pad = "=" * ((8 - (len(b32_secret) % 8)) % 8)
            key = base64.b32decode(b32_secret + pad)
            step = int(time.time()) // 30
            digest = hmac.new(key, struct.pack(">Q", step), hashlib.sha512).digest()
            offset = digest[-1] & 0x0F
            code = (struct.unpack_from(">I", digest, offset)[0] & 0x7FFFFFFF) % 1_000_000
            return f"{code:06d}"

        with tempfile.TemporaryDirectory(prefix="fsus_pqdev_", dir="/tmp") as tmp_s:
            tmp = pathlib.Path(tmp_s)
            dev1_key = tmp / "dev1.key"
            dev2_key = tmp / "dev2.key"
            dev3_key = tmp / "dev3.key"
            d1 = cli_mldsa65_keygen(dev1_key)
            d2 = cli_mldsa65_keygen(dev2_key)
            d3 = cli_mldsa65_keygen(dev3_key)
            dev1_id = str(uuid.uuid4())
            dev2_id = str(uuid.uuid4())
            dev3_id = str(uuid.uuid4())

            # 1. Register a fresh reader Passkey bound to Device 1 ML-DSA-65 key
            jar: dict[str, str] = {}
            pk = SoftPasskey("127.0.0.1", s.origin)
            empty_ok = encode_aeds(240, struct.pack("<I", 1))
            st, _, sc, raw = s.req(
                "POST", "/api/v2/identity/reader-registration/pow.aeds", empty_ok,
                {**s.base_mut, "X-Fsus-Pow-Client-Nonce": "0123456789abcdef0123456789abcdef"},
            )
            self.assertEqual(st, 200)
            parse_cookie_jar(jar, sc)
            pow_hdr = solve_pow_challenge(raw)
            st, _, sc, raw = s.req(
                "POST", "/api/v2/identity/reader-registration/begin.aeds", empty_ok,
                {**s.base_mut, "Cookie": cookie_header(jar), "X-Fsus-Pow-Proof": pow_hdr},
            )
            self.assertEqual(st, 200)
            r_state, _, r_uh, r_chall = decode_passkey_register_begin(raw)
            r_reg = pk.make_registration(r_state, r_chall, r_uh)
            reg_sig = cli_mldsa65_sign(dev1_key, "fsus:device-pq:v1", msg=r_state)
            st, _, sc, raw = s.req(
                "POST", "/api/v2/identity/reader-registration/complete.aeds", r_reg,
                {
                    **s.base_mut,
                    "Cookie": cookie_header(jar),
                    "X-Fsus-Device-Pq-Id": dev1_id,
                    "X-Fsus-Device-Pq-PubKey": str(d1["publicKeyB64"]),
                    "X-Fsus-Device-Pq-Sig": str(reg_sig["signatureB64"]),
                    "X-Fsus-Device-Pq-Label": "Primary MacBook",
                },
            )
            self.assertEqual((st, decode_aeds(raw)[0]), (200, 240))

            # 2a. Fail-closed login WITHOUT X-Fsus-Device-Pq-* headers -> 401
            st, _, _, raw = s.req("POST", "/api/binary/auth/passkey/login/begin", b"", s.base_mut)
            self.assertEqual(st, 200)
            l_state, _, l_chall = decode_passkey_login_begin(raw)
            st, _, _, _ = s.req(
                "POST", "/api/binary/auth/passkey/login/complete",
                pk.make_assertion(l_state, l_chall, discoverable=True), s.base_mut,
            )
            self.assertEqual(st, 401, "Bound PQ device key must reject login without device signature")

            # 2b. Fail-closed login WITH tampered ML-DSA-65 signature -> 401
            st, _, _, raw = s.req("POST", "/api/binary/auth/passkey/login/begin", b"", s.base_mut)
            self.assertEqual(st, 200)
            l_state2, _, l_chall2 = decode_passkey_login_begin(raw)
            wrong_sig = cli_mldsa65_sign(dev2_key, "fsus:device-pq:v1", msg=l_state2)
            st, _, _, _ = s.req(
                "POST", "/api/binary/auth/passkey/login/complete",
                pk.make_assertion(l_state2, l_chall2, discoverable=True),
                {
                    **s.base_mut,
                    "X-Fsus-Device-Pq-Id": dev1_id,
                    "X-Fsus-Device-Pq-Sig": str(wrong_sig["signatureB64"]),
                },
            )
            self.assertEqual(st, 401, "Wrong ML-DSA-65 device signature must be rejected")

            # 2c. Valid Passkey + ML-DSA-65 device signature login -> 200
            st, _, _, raw = s.req("POST", "/api/binary/auth/passkey/login/begin", b"", s.base_mut)
            self.assertEqual(st, 200)
            l_state3, _, l_chall3 = decode_passkey_login_begin(raw)
            good_sig = cli_mldsa65_sign(dev1_key, "fsus:device-pq:v1", msg=l_state3)
            st, _, sc, raw = s.req(
                "POST", "/api/binary/auth/passkey/login/complete",
                pk.make_assertion(l_state3, l_chall3, discoverable=True),
                {
                    **s.base_mut,
                    "X-Fsus-Device-Pq-Id": dev1_id,
                    "X-Fsus-Device-Pq-Sig": str(good_sig["signatureB64"]),
                },
            )
            self.assertEqual(st, 200)
            jar.clear()
            parse_cookie_jar(jar, sc)
            mut = {**s.base_mut, "Cookie": cookie_header(jar)}

            # 3. List bound devices, enroll Device 2 via trusted code, revoke Device 2
            st, _, _, raw = s.req("GET", "/api/v2/identity/device-pq-keys", headers={"Cookie": cookie_header(jar)})
            self.assertEqual(st, 200)
            ft, pay = decode_aeds(raw)
            self.assertEqual(ft, 240)
            devices = json.loads(pay.decode("utf-8"))["devices"]
            self.assertEqual(len(devices), 1)
            self.assertEqual(devices[0]["deviceId"], dev1_id)
            self.assertEqual(devices[0]["algorithm"], "ML_DSA_65")
            self.assertTrue(devices[0]["current"])

            st, _, _, raw = s.req(
                "POST", "/api/v2/identity/device-pq-keys/enroll/begin",
                encode_aeds(240, json.dumps({"label": "Backup Workstation"}).encode("utf-8")), mut,
            )
            self.assertEqual(st, 200)
            enroll_code = json.loads(decode_aeds(raw)[1].decode("utf-8"))["enrollCode"]
            d2_pop = cli_mldsa65_sign(dev2_key, "fsus:device-pq-pop:v1", msg_hex=str(d2["publicKeySha384Hex"]))
            st, _, _, raw = s.req(
                "POST", "/api/v2/identity/device-pq-keys/enroll/complete",
                encode_aeds(240, json.dumps({
                    "enrollCode": enroll_code,
                    "deviceId": dev2_id,
                    "devicePublicKeyB64": d2["publicKeyB64"],
                    "deviceSignatureB64": d2_pop["signatureB64"],
                }).encode("utf-8")),
                s.base_mut,
            )
            self.assertEqual(st, 200)
            self.assertTrue(json.loads(decode_aeds(raw)[1].decode("utf-8"))["enrolled"])

            st, _, _, raw = s.req("POST", f"/api/v2/identity/device-pq-keys/{dev2_id}/revoke", b"", mut)
            self.assertEqual(st, 200)
            self.assertTrue(json.loads(decode_aeds(raw)[1].decode("utf-8"))["revoked"])

            # 4. Issue Argon2id peppered recovery key (requires Passkey + Device PQ step-up) & recover Device 3
            op_frame = encode_aeds(32900, struct.pack("<i", 1))
            st, _, _, raw = s.req("POST", "/api/v2/identity/recovery-key/step-up/begin.aeds", op_frame, mut)
            self.assertEqual(st, 200)
            rk_state, _, rk_chall = decode_passkey_login_begin(raw)
            rk_sig = cli_mldsa65_sign(dev1_key, "fsus:device-pq:v1", msg=rk_state)
            st, _, _, raw = s.req(
                "POST", "/api/v2/identity/recovery-key/step-up/complete.aeds",
                pk.make_assertion(rk_state, rk_chall, discoverable=False),
                {**mut, "X-Fsus-Device-Pq-Id": dev1_id, "X-Fsus-Device-Pq-Sig": str(rk_sig["signatureB64"])},
            )
            self.assertEqual(st, 200)
            rk_proof = decode_mfa_challenge_result_proof(raw)

            st, _, _, raw = s.req(
                "POST", "/api/v2/identity/recovery-key/issue.aeds", op_frame,
                {**mut, "X-Fsus-Mfa-Proof": rk_proof},
            )
            self.assertEqual(st, 200)
            ft, pay = decode_aeds(raw)
            self.assertEqual(ft, 32901)
            rk_len = struct.unpack_from("<I", pay, 0)[0]
            recovery_key = pay[4 : 4 + rk_len].decode("utf-8")
            self.assertTrue(recovery_key.startswith("FSUS-"))
            kdf_stored = s.sql("SELECT kdf_params FROM public.site_recovery_key ORDER BY created_at DESC LIMIT 1")
            self.assertTrue(kdf_stored.startswith("argon2id:m="), f"Expected Argon2id kdf_params, got {kdf_stored!r}")

            d3_pop = cli_mldsa65_sign(dev3_key, "fsus:device-pq-pop:v1", msg_hex=str(d3["publicKeySha384Hex"]))
            st, _, _, raw = s.req(
                "POST", "/api/v2/identity/device-pq-keys/recover",
                encode_aeds(240, json.dumps({
                    "recoveryKey": recovery_key,
                    "label": "Recovered Device",
                    "deviceId": dev3_id,
                    "devicePublicKeyB64": d3["publicKeyB64"],
                    "deviceSignatureB64": d3_pop["signatureB64"],
                    "revokeExisting": False,
                }).encode("utf-8")),
                s.base_mut,
            )
            self.assertEqual(st, 200)
            self.assertEqual(json.loads(decode_aeds(raw)[1].decode("utf-8"))["deviceId"], dev3_id)

            # 5. EnvelopeV3-sealed TOTP SHA-512 setup & verification
            st, _, _, raw = s.req(
                "POST", "/api/binary/auth/step-up/passkey/begin", mfa_single_field(54, "setup"), mut,
            )
            self.assertEqual(st, 200)
            ms_state, _, ms_chall = decode_passkey_login_begin(raw)
            ms_sig = cli_mldsa65_sign(dev1_key, "fsus:device-pq:v1", msg=ms_state)
            st, _, _, raw = s.req(
                "POST", "/api/binary/auth/step-up/passkey/complete",
                pk.make_assertion(ms_state, ms_chall, discoverable=False),
                {**mut, "X-Fsus-Device-Pq-Id": dev1_id, "X-Fsus-Device-Pq-Sig": str(ms_sig["signatureB64"])},
            )
            self.assertEqual(st, 200)
            setup_proof = decode_mfa_challenge_result_proof(raw)

            st, _, _, raw = s.req(
                "POST", "/api/binary/auth/mfa/setup/start", b"",
                {**mut, "X-Fsus-Mfa-Proof": setup_proof, "X-Fsus-Totp-Algorithm": "SHA512"},
            )
            self.assertEqual(st, 200)
            b32_seed, otp_uri = decode_mfa_setup_start(raw)
            self.assertIn("algorithm=SHA512", otp_uri)

            code = totp_sha512(b32_seed)
            st, _, _, raw = s.req(
                "POST", "/api/binary/auth/mfa/setup/verify", mfa_single_field(52, code), mut,
            )
            self.assertEqual(st, 200)
            self.assertEqual(decode_aeds(raw)[0], 49)
            totp_meta = s.sql("SELECT algorithm, left(encode(sealed_seed, 'hex'), 6) FROM public.mfa_totp ORDER BY verified_at DESC LIMIT 1")
            self.assertEqual(totp_meta, "SHA512|463303", f"Expected SHA512 + EnvelopeV3 'F3\\x03' header, got {totp_meta!r}")


if __name__ == "__main__":
    unittest.main()
