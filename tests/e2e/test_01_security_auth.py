"""E2E Domain 01: Fail-closed security gates, unified Passkey auth, Step-Up, reader refresh & subscriptions."""
from __future__ import annotations

import struct
import subprocess
import unittest
import uuid

from tests.e2e.base import shared_stack
from tests.support.aeds_client import (
    aeds_text,
    decode_aeds,
    decode_mfa_challenge_result_proof,
    decode_passkey_login_begin,
    encode_aeds,
)
from tests.support.http_client import cookie_header, parse_cookie_jar
from tests.support.pg_cluster import free_tcp_port


class SecurityAndAuthE2ETest(unittest.TestCase):
    def test_01_invalid_runtime_env_fails_closed(self) -> None:
        s = shared_stack()
        probe_port = free_tcp_port()
        for bad_var, bad_val in (
            ("FSUSBLOG_ADAPTIVE_TRANSPORT", "maybe"),
            ("FSUSBLOG_H2_MAX_STREAMS", "999"),
            ("FSUSBLOG_HTTP3_REACTORS", "0"),
            ("FSUSBLOG_HTTP3_REACTORS", "5"),
            ("FSUSBLOG_HTTP3_REACTORS", "auto"),
            ("FSUSBLOG_HTTP3_REACTORS", "-1"),
            ("FSUSBLOG_REACTOR_AFFINITY", "maybe"),
            ("FSUSBLOG_BUSY_POLL_US", "-1"),
            ("FSUSBLOG_KTLS_TX", "maybe"),
            ("FSUSBLOG_MSG_ZEROCOPY", "maybe"),
        ):
            res = subprocess.run(
                [str(s.server_bin), "--host", "127.0.0.1", "--port", str(probe_port)],
                env={**s.env, bad_var: bad_val},
                capture_output=True,
                text=True,
                timeout=5,
            )
            self.assertNotEqual(res.returncode, 0, f"Expected fail-closed for {bad_var}={bad_val}")
            self.assertIn(bad_var, res.stderr)

    def test_02_fail_closed_security_gates(self) -> None:
        s = shared_stack()
        # 1a) Cross-site Sec-Fetch-Site rejected with 403
        st, _, _, _ = s.req(
            "POST",
            "/api/v2/identity/sign-in.aeds",
            encode_aeds(32768, aeds_text(s.op_out["ticket"])),
            {"Content-Type": "application/octet-stream", "Origin": s.origin, "Sec-Fetch-Site": "cross-site"},
        )
        self.assertEqual(st, 403)

        # 1b) SignIn NEVER mints admin_session (401 passkey_required)
        st, _, _, _ = s.req(
            "POST",
            "/api/v2/identity/sign-in.aeds",
            encode_aeds(32768, aeds_text(s.op_out["ticket"])),
            s.base_mut,
        )
        self.assertEqual(st, 401)

        # 1c) Canonical Admin Origin Isolation (wrong Host -> 404 before auth)
        st, _, _, _ = s.req(
            "GET",
            "/api/v2/admin/identity/session.aeds",
            headers={"Host": "evil.example:80"},
        )
        self.assertEqual(st, 404)

    def test_03_admin_passkey_signout_and_relogin_counter(self) -> None:
        s = shared_stack()
        admin_key, admin_jar, _ = s.ensure_admin()

        # Sign out and verify immediate session revocation
        st, _, sc, _ = s.req(
            "POST", "/api/v2/identity/sign-out.aeds", b"", {**s.base_mut, "Cookie": cookie_header(admin_jar)}
        )
        self.assertEqual(st, 200)
        revoked_cookie = cookie_header(admin_jar)
        parse_cookie_jar(admin_jar, sc)
        st, _, _, _ = s.req("GET", "/api/v2/authoring/session.aeds", headers={"Cookie": revoked_cookie})
        self.assertEqual(st, 401, "Revoked session must fail immediately")

        # Second Passkey login assertion with incremented sign_count
        st, _, _, raw = s.req("POST", "/api/binary/auth/passkey/login/begin", b"", s.base_mut)
        self.assertEqual(st, 200)
        l_state, l_rp, l_chall = decode_passkey_login_begin(raw)
        self.assertEqual(l_rp, "127.0.0.1")
        assert_frame = admin_key.make_assertion(l_state, l_chall, discoverable=True)
        st, _, sc, raw = s.req("POST", "/api/binary/auth/passkey/login/complete", assert_frame, s.base_mut)
        self.assertEqual(st, 200)
        self.assertEqual(decode_aeds(raw)[0], 18)
        parse_cookie_jar(admin_jar, sc)

        st, hdrs, _, _ = s.req("GET", "/api/v2/admin/identity/session.aeds", headers={"Cookie": cookie_header(admin_jar)})
        self.assertEqual(st, 200)
        perm_sess = hdrs["x-fsus-admin-permission-session"]
        self.assertEqual(len(perm_sess), 96)
        s.auth_hdrs = {**s.base_mut, "Cookie": cookie_header(admin_jar), "X-Fsus-Admin-Permission-Session": perm_sess}

        # Anonymous media list denied; authenticated allowed
        st, hdr, _, raw = s.req("GET", "/api/v2/media/list.aeds", headers=s.auth_hdrs)
        self.assertEqual(st, 200)
        self.assertIn("no-store", hdr.get("cache-control", ""))
        self.assertGreater(decode_aeds(raw)[0], 0)
        st, _, _, _ = s.req("GET", "/api/v2/media/list.aeds")
        self.assertIn(st, (401, 403))

    def test_04_admin_handle_rename_with_passkey_step_up(self) -> None:
        s = shared_stack()
        admin_key, _, auth = s.ensure_admin()
        old_handle = s.admin_handle
        new_handle = "lyuao_v3" if old_handle == "lyuao" else "lyuao"
        rename_cmd = encode_aeds(33079, aeds_text(old_handle) + aeds_text(new_handle) + uuid.uuid4().bytes)

        # Without step-up proof -> 428
        st, _, _, _ = s.req("POST", "/api/v2/admin/identity/handle/execute.aeds", rename_cmd, auth)
        self.assertEqual(st, 428)

        # Begin + Complete step-up bound to command fingerprint
        st, _, _, raw = s.req("POST", "/api/v2/admin/identity/handle/step-up/begin.aeds", rename_cmd, auth)
        self.assertEqual(st, 200)
        su_state, _, su_chall = decode_passkey_login_begin(raw)
        su_assert = admin_key.make_assertion(su_state, su_chall, discoverable=False)
        st, _, _, raw = s.req("POST", "/api/v2/admin/identity/handle/step-up/complete.aeds", su_assert, auth)
        self.assertEqual(st, 200)
        su_proof = decode_mfa_challenge_result_proof(raw)

        st, _, _, raw = s.req(
            "POST", "/api/v2/admin/identity/handle/execute.aeds", rename_cmd, {**auth, "X-Fsus-Mfa-Proof": su_proof}
        )
        self.assertEqual(st, 200)
        self.assertEqual(decode_aeds(raw)[0], 33080)
        s.admin_handle = new_handle

    def test_05_reader_registration_refresh_rotation_and_management(self) -> None:
        s = shared_stack()
        _, admin_jar, auth = s.ensure_admin()
        st, _, _, _ = s.req("GET", "/api/v2/identity/reader-registration/status.aeds")
        self.assertEqual(st, 200)

        _, reader_jar, _ = s.ensure_reader()
        session = "/api/v2/identity/session.aeds"
        authority = "/api/v2/identity/refresh/authority.aeds"
        passkey_hint = "x-fsus-site-passkey-available"
        st, headers, cookies, raw = s.req("GET", "/api/v2/identity/passkey/availability.aeds")
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 240))
        self.assertIn("no-store", headers.get("cache-control", ""))
        self.assertEqual(cookies, [])
        session_headers = (
            "x-fsus-access-expires-at-utc", "x-fsus-current-session", "x-fsus-site-refresh",
            "x-fsus-site-session-continuity", "x-fsus-admin-permission-session",
            "x-fsus-admin-appearance", "x-fsus-admin-site-config",
        )
        for role, jar in (("reader", reader_jar), ("admin", admin_jar)):
            with self.subTest(role=role):
                access = {name: value for name, value in jar.items() if name in ("__Host-FsusSession", "fsus-v2-session")}
                self.assertEqual(len(access), 1)
                legacy, legacy_headers, _, legacy_raw = s.req("GET", session, headers={"Cookie": cookie_header(access)})
                st, headers, cookies, raw = s.req("GET", authority, headers={"Cookie": cookie_header(jar)})
                self.assertEqual((legacy, st), (200, 200))
                frame, payload = decode_aeds(raw)
                self.assertEqual((frame, payload), decode_aeds(legacy_raw))
                self.assertEqual(frame, 32769)
                self.assertEqual({key: headers.get(key) for key in session_headers},
                                 {key: legacy_headers.get(key) for key in session_headers})
                self.assertIn("x-fsus-current-session", headers)
                self.assertEqual("x-fsus-admin-permission-session" in headers, role == "admin")
                self.assertIn("no-store", headers.get("cache-control", ""))
                self.assertNotIn(passkey_hint, headers)
                self.assertEqual(cookies, [])

        refresh = {name: value for name, value in reader_jar.items()
                   if name in ("__Secure-FsusSiteRefresh", "fsus-v2-site-refresh")}
        self.assertEqual(len(refresh), 1)
        refresh_only = {"Cookie": cookie_header(refresh)}
        for headers, expected_details in ((None, b"site_refresh_unavailable"), (refresh_only, b"")):
            with self.subTest(has_refresh=headers is not None):
                st, response_headers, cookies, raw = s.req("GET", authority, headers=headers)
                self.assertEqual(st, 401)
                self.assertIn("no-store", response_headers.get("cache-control", ""))
                self.assertEqual(response_headers.get(passkey_hint), "1" if headers is None else None)
                self.assertEqual(cookies, [])
                frame, error = decode_aeds(raw)
                self.assertEqual((frame, len(error), struct.unpack_from("<BB2xi", error)), (251, 584, (4, 2, 401)))
                self.assertEqual(error[264:520].rstrip(b"\0"), expected_details)

        st, _, _, _ = s.req("GET", "/api/v2/identity/refresh/status.aeds", headers=refresh_only)
        self.assertEqual(st, 200)
        st, _, sc, _ = s.req(
            "POST", "/api/v2/identity/refresh/rotate.aeds", b"", {**s.base_mut, "Cookie": cookie_header(reader_jar)}
        )
        self.assertEqual(st, 200)
        refresh_name, = refresh
        self.assertTrue(any(cookie.startswith(refresh_name + "=") and
                            {"Path=/api/v2/identity/refresh", "HttpOnly", "SameSite=Strict"} <= set(cookie.split("; ")[1:])
                            for cookie in sc))
        parse_cookie_jar(reader_jar, sc)
        s.reader_mut = {**s.base_mut, "Cookie": cookie_header(reader_jar)}

        st, _, _, raw = s.req("GET", "/api/v2/identity/passkeys/manage.aeds", headers={"Cookie": cookie_header(reader_jar)})
        self.assertEqual(st, 200)
        self.assertEqual(decode_aeds(raw)[0], 33055)
        st, _, _, raw = s.req("GET", "/api/v2/admin/identity/readers.aeds", headers=auth)
        self.assertEqual(st, 200)
        self.assertEqual(decode_aeds(raw)[0], 33072)

    def test_06_subscription_enroll_and_fail_closed_cancel(self) -> None:
        s = shared_stack()
        sub_frame = s.ensure_subscription()

        st, _, _, _ = s.req("POST", "/api/v2/subscription/cancel.aeds", sub_frame, s.base_mut)
        self.assertIn(st, (400, 401))

        st, _, _, _ = s.req(
            "POST",
            "/api/v2/subscription/cancel.aeds",
            sub_frame,
            {**s.base_mut, "X-Fsus-Subscription-Proof": "0" * 64},
        )
        self.assertEqual(st, 200)
        self.assertEqual(s.sql("SELECT COUNT(*) FROM public.site_subscription WHERE enabled"), "1")


if __name__ == "__main__":
    unittest.main()
