"""E2E Domain 07: 8-provider security challenges, pre-route WAF shield, anti-spoof crawler, CSP & hash-chained audit log."""
from __future__ import annotations

import hashlib
import json
import unittest

from tests.e2e.base import isolated_stack, shared_stack
from tests.support.aeds_client import decode_aeds, encode_aeds
from tests.support.server_fixture import ServerFixture


class V1ShieldChallengesAndAuditE2ETest(unittest.TestCase):
    def test_dual_stack_address_policy(self) -> None:
        with isolated_stack(prefix="fsusv3_address_policy_") as s:
            _, _, auth = s.ensure_admin()
            root = "/api/binary/admin/security/anti-crawler/"

            def post(route: str, expected: int = 200, **fields):
                payload = encode_aeds(240, json.dumps(fields).encode())
                status, _, _, raw = s.req("POST", root + route, payload, auth)
                self.assertEqual(status, expected)
                frame, body = decode_aeds(raw)
                if expected == 200:
                    self.assertEqual(frame, 240)
                    return json.loads(body)
                self.assertNotEqual(frame, 240)

            def simulate(ip: str, status: int, agent: str = "Reader") -> None:
                result = post("simulate", ip=ip, userAgent=agent)
                self.assertEqual((result["status"], result["blocked"]), (status, status != 200))

            for invalid in ("2001:::1", "10.0.0.1/33", "192.0.02.1", "::/129", "::ffff:c000:201/95",
                            "::1%lo", "[::1]", "203.0.113.1:80", "2001:db8::/64/7"):
                post("blocklist", 400, cidr=invalid)
            post("simulate", 400, ip="::1/128")
            post("simulate", 400, ip=1234)
            self.assertEqual(s.sql("SELECT count(*) FROM public.v1_waf_ip_list"), "0")

            s.sql("INSERT INTO public.v1_waf_crawler_cidr(provider, cidr, verified) VALUES "
                  "('fixture','2001:db8:1::/48',true), ('fixture','2001:db8:2::/48',false)")
            s.sql("INSERT INTO public.v1_waf_ip_list(cidr, list_kind, expires_at) VALUES "
                  "('2001:db8:3::/48','challenge',NULL), ('2001:db8:4::/48','block',now() - interval '1 second'), "
                  "('192.0.2.42/24','allow',NULL)")
            saved = post("blocklist", cidr="2001:0DB8:0005::AB/64")
            self.assertEqual(saved["cidr"], "2001:db8:5::/64")
            simulate("2001:db8:1::1", 200, "Googlebot")
            simulate("2001:db8:2::1", 403, "Googlebot")
            simulate("2001:db8:3::1", 428)
            simulate("2001:db8:4::1", 200)
            simulate("2001:db8:5::1", 403)
            simulate("2001:db8:5:1::1", 200)
            post("allowlist", cidr="2001:db8:5::1/128")
            simulate("2001:DB8:5:0::1", 200)
            simulate("2001:db8:5::2", 403)
            post("blocklist", cidr="2001:0DB8:5::1")
            simulate("2001:db8:5::1", 403)
            self.assertEqual(s.req("DELETE", root + "blocklist/2001:db8:5::1", headers=auth)[0], 200)
            self.assertEqual(s.req("DELETE", root + "blocklist/2001:db8:5::%2F64", headers=auth)[0], 200)
            simulate("2001:db8:5::1", 200)

            self.assertEqual(post("blocklist", cidr="::FFFF:C000:201/120")["cidr"], "192.0.2.0/24")
            self.assertEqual(s.sql("SELECT count(*) FROM public.v1_waf_ip_list WHERE cidr='192.0.2.42/24'"), "0")
            simulate("192.0.2.42", 403)
            simulate("::ffff:192.0.2.42", 403)
            post("allowlist", cidr="192.0.2.0/24")
            simulate("::ffff:c000:22a", 200)

            # A failed reload must roll back the write and preserve the prior snapshot.
            s.sql("INSERT INTO public.v1_waf_ip_list(cidr, list_kind) VALUES ('invalid', 'block')")
            post("blocklist", 400, cidr="192.0.2.0/24")
            simulate("192.0.2.42", 200)
            self.assertEqual(s.sql("SELECT list_kind FROM public.v1_waf_ip_list WHERE cidr='192.0.2.0/24'"), "allow")
            s.sql("DELETE FROM public.v1_waf_ip_list WHERE cidr='invalid'")

            # Native requests must ignore spoofed forwarding headers. Restart with a
            # committed rule to cover the startup path before the first admin write.
            s.sql("INSERT INTO public.v1_waf_ip_list(cidr, list_kind) VALUES ('127.0.0.1/32', 'block')")
            s.restart_server()
            status, headers, _, _ = s.req("GET", "/api/v2/identity/session.aeds",
                                          headers={"X-Forwarded-For": "192.0.2.1"})
            self.assertEqual((status, headers.get("x-fsus-waf-rule")), (403, "ip_blocklist"))

            s.server.stop()
            forwarded = {"X-Forwarded-For": "2001:db8:3::1", "X-Forwarded-Proto": "https"}
            with ServerFixture({**s.env, "FSUSBLOG_TRUST_LOOPBACK_PROXY": "1"}, port=s.http_port,
                               server_bin=s.server_bin, ready_headers=forwarded):
                path = "/api/v2/identity/session.aeds"
                self.assertEqual(s.req("GET", path)[0], 400)
                status, headers, _, _ = s.req("GET", path, headers=forwarded)
                self.assertEqual((status, headers.get("x-fsus-waf-rule")), (428, "ip_challengelist"))
                for client, expected in (("2001:0DB8:1:0::1", 401), ("2001:db8:2::1", 403)):
                    fields = {**forwarded, "X-Forwarded-For": client, "User-Agent": "Googlebot"}
                    self.assertEqual(s.req("GET", path, headers=fields)[0], expected)

    def test_reader_authority_retains_session_waf_restrictions(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        rules_path = "/api/binary/admin/security/anti-crawler/rules"
        session = "/api/v2/identity/session.aeds"
        authority = "/api/v2/identity/refresh/authority.aeds"
        for rule_id, path, action, priority in (
            ("authority-path-allow", authority, "allow", 1),
            ("legacy-session-block", session, "block", 2),
        ):
            payload = encode_aeds(240, json.dumps({
                "id": rule_id, "name": rule_id, "priority": priority, "action": action, "enabled": True,
                "match": {"pathPrefix": path, "method": "GET"},
            }).encode())
            status, _, _, body = s.req("POST", rules_path, payload, auth)
            self.assertEqual(status, 200)
            self.assertTrue(json.loads(decode_aeds(body)[1])["saved"])
            self.addCleanup(s.req, "DELETE", f"{rules_path}/{rule_id}", headers=auth)

        for path in (session, authority):
            with self.subTest(path=path):
                status, headers, _, _ = s.req("GET", path)
                self.assertEqual(status, 403)
                self.assertEqual(headers.get("x-fsus-waf-rule"), "legacy-session-block")

    def test_reader_authority_retains_passkey_availability_waf_restrictions(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        rules_path = "/api/binary/admin/security/anti-crawler/rules"
        session = "/api/v2/identity/session.aeds"
        authority = "/api/v2/identity/refresh/authority.aeds"
        availability = "/api/v2/identity/passkey/availability.aeds"
        actions = (("block", 403), ("challenge", 428), ("rate_limit", 429))
        rules = [
            ("reader-authority-allow", authority, "allow", 1, {}),
            ("reader-session-allow", session, "allow", 1, {}),
        ]
        rules.extend(
            (f"reader-passkey-{action}", availability, action, 2, {"uaContains": f"Fixture-{action}"})
            for action, _ in actions
        )
        for rule_id, path, action, priority, extra_match in rules:
            payload = encode_aeds(240, json.dumps({
                "id": rule_id, "name": rule_id, "priority": priority, "action": action, "enabled": True,
                "match": {"pathPrefix": path, "method": "GET", **extra_match},
            }).encode())
            status, _, _, body = s.req("POST", rules_path, payload, auth)
            self.assertEqual(status, 200)
            self.assertTrue(json.loads(decode_aeds(body)[1])["saved"])
            self.addCleanup(s.req, "DELETE", f"{rules_path}/{rule_id}", headers=auth)

        def denial_counts() -> tuple[int, int]:
            status, _, _, body = s.req("GET", "/api/binary/admin/security/overview", headers=auth)
            self.assertEqual(status, 200)
            data = json.loads(decode_aeds(body)[1])
            return data["requestsBlocked"], data["requestsChallenged"]

        passkey_hint = "x-fsus-site-passkey-available"
        status, headers, _, _ = s.req("GET", authority, headers={"User-Agent": "Fixture-control"})
        self.assertEqual((status, headers.get(passkey_hint)), (401, "1"))
        status, headers, _, _ = s.req("HEAD", authority, headers={"User-Agent": "Fixture-block"})
        self.assertEqual(status, 401)
        self.assertNotIn(passkey_hint, headers)
        before = denial_counts()
        for action, _ in actions:
            request_headers = {"User-Agent": f"Fixture-{action}"}
            with self.subTest(action=action):
                status, headers, cookies, body = s.req("GET", authority, headers=request_headers)
                self.assertEqual(status, 401)
                self.assertIn("no-store", headers.get("cache-control", ""))
                self.assertNotIn(passkey_hint, headers)
                self.assertEqual(cookies, [])
                frame, error = decode_aeds(body)
                self.assertEqual((frame, error[264:520].rstrip(b"\0")), (251, b"site_refresh_unavailable"))
                self.assertEqual(s.req("GET", session, headers=request_headers)[0], 401)
        self.assertEqual(denial_counts(), before)

        for action, expected in actions:
            with self.subTest(action=action):
                status, headers, _, body = s.req("GET", availability, headers={"User-Agent": f"Fixture-{action}"})
                self.assertEqual((status, decode_aeds(body)[0]), (expected, 251))
                if status == 429:
                    self.assertEqual(headers.get("retry-after"), "30")
                else:
                    self.assertEqual(headers.get("x-fsus-waf-rule"), f"reader-passkey-{action}")
        self.assertEqual(denial_counts(), (before[0] + 2, before[1] + 1))

    def test_01_eight_provider_security_challenges(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()

        # pow_sha384 (default) issue -> solve -> verify -> replay rejected (409)
        st, _, _, raw = s.req(
            "POST", "/api/binary/security/challenge",
            encode_aeds(240, json.dumps({"provider": "pow_sha384", "scope": "e2e", "difficulty": 8}).encode()), s.base_mut,
        )
        self.assertEqual(st, 200)
        pow_c = json.loads(decode_aeds(raw)[1])
        pow_nonce = 0
        while True:
            if hashlib.sha384(f"{pow_c['salt']}:{pow_nonce}".encode()).digest()[0] == 0:
                break
            pow_nonce += 1
        verify_body = encode_aeds(240, json.dumps({"challengeId": pow_c["challengeId"], "nonce": str(pow_nonce)}).encode())
        st, _, _, raw = s.req("POST", "/api/binary/security/challenge/verify", verify_body, s.base_mut)
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["verified"])
        st, _, _, _ = s.req("POST", "/api/binary/security/challenge/verify", verify_body, s.base_mut)
        self.assertEqual(st, 409)

        # pospace_argon2id_v1
        st, _, _, raw = s.req(
            "POST", "/api/binary/security/challenge",
            encode_aeds(240, json.dumps({"provider": "pospace_argon2id_v1"}).encode()), s.base_mut,
        )
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(decode_aeds(raw)[1])["memoryKiB"], 32)

        # human_read_proof_v1 (fail fast dwell -> pass full dwell)
        st, _, _, raw = s.req(
            "POST", "/api/binary/security/challenge",
            encode_aeds(240, json.dumps({"provider": "human_read_proof_v1"}).encode()), s.base_mut,
        )
        self.assertEqual(st, 200)
        hr_id = json.loads(decode_aeds(raw)[1])["challengeId"]
        st, _, _, _ = s.req(
            "POST", "/api/binary/security/challenge/verify",
            encode_aeds(240, json.dumps({"challengeId": hr_id, "dwellMs": 100, "scrollRatio": 0.05}).encode()), s.base_mut,
        )
        self.assertEqual(st, 401)
        st, _, _, raw = s.req(
            "POST", "/api/binary/security/challenge/verify",
            encode_aeds(240, json.dumps({"challengeId": hr_id, "dwellMs": 1500, "scrollRatio": 0.6}).encode()), s.base_mut,
        )
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["verified"])

        # perception_micro_interaction_v2
        st, _, _, raw = s.req(
            "POST", "/api/binary/security/challenge",
            encode_aeds(240, json.dumps({"provider": "perception_micro_interaction_v2"}).encode()), s.base_mut,
        )
        self.assertEqual(st, 200)
        mi = json.loads(decode_aeds(raw)[1])
        st, _, _, raw = s.req(
            "POST", "/api/binary/security/challenge/verify",
            encode_aeds(240, json.dumps({"challengeId": mi["challengeId"], "offsetPx": mi["targetOffsetPx"], "durationMs": 320}).encode()),
            s.base_mut,
        )
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["verified"])

        # perception_localization_v2 (ensure targets never leak in response)
        st, _, _, raw = s.req(
            "POST", "/api/binary/security/challenge",
            encode_aeds(240, json.dumps({"provider": "perception_localization_v2"}).encode()), s.base_mut,
        )
        self.assertEqual(st, 200)
        loc = json.loads(decode_aeds(raw)[1])
        self.assertIn("<svg", loc["svg"])
        self.assertNotIn("_targetX", loc)
        self.assertNotIn("_targetY", loc)

        # perception_character_v3 (+ WAV audio + cancel)
        st, _, _, raw = s.req(
            "POST", "/api/binary/security/challenge",
            encode_aeds(240, json.dumps({"provider": "perception_character_v3"}).encode()), s.base_mut,
        )
        self.assertEqual(st, 200)
        ch3 = json.loads(decode_aeds(raw)[1])
        self.assertIn("<svg", ch3["svg"])
        self.assertTrue(ch3["audioWavBase64"].startswith("UklGR"))
        st, _, _, raw = s.req(
            "POST", "/api/binary/security/challenge/cancel",
            encode_aeds(240, json.dumps({"challengeId": ch3["challengeId"]}).encode()), s.base_mut,
        )
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["cancelled"])

        # admin_passkey_step_up_v1
        st, _, _, raw = s.req(
            "POST", "/api/binary/security/challenge",
            encode_aeds(240, json.dumps({"provider": "admin_passkey_step_up_v1"}).encode()), auth,
        )
        self.assertEqual(st, 200)
        su_cid = json.loads(decode_aeds(raw)[1])["challengeId"]
        st, _, _, raw = s.req(
            "POST", "/api/binary/security/challenge/verify",
            encode_aeds(240, json.dumps({"challengeId": su_cid}).encode()), auth,
        )
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["verified"])

    def test_02_waf_shield_anti_spoof_csp_and_hash_chained_audit(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        s.ensure_articles()

        st, _, _, _ = s.req(
            "POST", "/api/security/csp-report",
            b'{"csp-report":{"violated-directive":"script-src"}}',
            {**s.base_mut, "Content-Type": "application/csp-report"},
        )
        self.assertEqual(st, 204)

        st, _, _, raw = s.req("POST", "/api/binary/admin/security/anti-crawler/crawler-ranges/sync", encode_aeds(240, b"{}"), auth)
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(decode_aeds(raw)[1])["count"], 5)

        waf_rule_req = encode_aeds(
            240,
            json.dumps({
                "id": "block-evil-ua", "name": "Block EvilScraper", "priority": 10, "action": "block", "enabled": True,
                "match": {"pathPrefix": "/api/binary/article", "uaContains": "evilscraper"},
            }).encode(),
        )
        st, _, _, raw = s.req("POST", "/api/binary/admin/security/anti-crawler/rules", waf_rule_req, auth)
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["saved"])

        try:
            st, hdrs_waf, _, _ = s.req("GET", "/api/binary/article/hot/10.aeds", headers={"User-Agent": "EvilScraper/2.0"})
            self.assertEqual(st, 403)
            self.assertEqual(hdrs_waf.get("x-fsus-waf-rule"), "block-evil-ua")
            st, _, _, _ = s.req("GET", "/api/binary/article/hot/10.aeds", headers={"User-Agent": "Mozilla/5.0"})
            self.assertEqual(st, 200)

            # Anti-spoof simulation: fake Googlebot blocked, real Googlebot 66.249.66.1 allowed
            st, _, _, raw = s.req(
                "POST", "/api/binary/admin/security/anti-crawler/simulate",
                encode_aeds(240, json.dumps({"path": "/api/binary/article/hot/10.aeds", "ip": "203.0.113.5", "userAgent": "Googlebot/2.1"}).encode()),
                auth,
            )
            self.assertEqual(st, 200)
            self.assertTrue(json.loads(decode_aeds(raw)[1])["blocked"])

            st, _, _, raw = s.req(
                "POST", "/api/binary/admin/security/anti-crawler/simulate",
                encode_aeds(240, json.dumps({"path": "/api/binary/article/hot/10.aeds", "ip": "66.249.66.1", "userAgent": "Googlebot/2.1"}).encode()),
                auth,
            )
            self.assertEqual(st, 200)
            self.assertFalse(json.loads(decode_aeds(raw)[1])["blocked"])
        finally:
            st, _, _, raw = s.req("DELETE", "/api/binary/admin/security/anti-crawler/rules/block-evil-ua", headers=auth)
            self.assertEqual(st, 200)
            self.assertTrue(json.loads(decode_aeds(raw)[1])["deleted"])

        st, _, _, _ = s.req("GET", "/api/binary/article/hot/10.aeds", headers={"User-Agent": "EvilScraper/2.0"})
        self.assertEqual(st, 200)

        st, _, _, raw = s.req("GET", "/api/binary/admin/security/overview", headers=auth)
        self.assertEqual(st, 200)
        self.assertGreaterEqual(json.loads(decode_aeds(raw)[1])["requestsBlocked"], 1)

        # Tamper-evident hash-chained + HMAC audit log & checkpoint
        st, _, _, raw = s.req("GET", "/api/binary/author/audit/summary", headers=auth)
        self.assertEqual(st, 200)
        aud_sum = json.loads(decode_aeds(raw)[1])
        self.assertGreaterEqual(aud_sum["totalEntries"], 2)
        self.assertGreaterEqual(aud_sum["latestSeq"], 2)
        self.assertEqual(len(aud_sum["tipSha384"]), 96)

        st, _, _, raw = s.req("GET", f"/api/binary/author/audit/{aud_sum['latestSeq']}/verify", headers=auth)
        self.assertEqual(st, 200)
        aud_ver = json.loads(decode_aeds(raw)[1])
        self.assertTrue(aud_ver["verified"] and aud_ver["chainValid"] and aud_ver["hmacValid"])
        self.assertEqual(aud_ver["brokenAtSeq"], 0)

        st, _, _, raw = s.req("POST", "/api/binary/author/audit/checkpoint", encode_aeds(240, b"{}"), auth)
        self.assertEqual(st, 200)
        cp_doc = json.loads(decode_aeds(raw)[1])
        cp_id = cp_doc["checkpointId"]
        cp_seq = cp_doc["seqTo"]
        self.assertGreaterEqual(cp_id, 1)

        # Phase 44: Verify checkpoint-resumed fast path, ?full=1 full sweep, and fail-closed tampered-checkpoint fallback
        st, _, _, _ = s.req(
            "POST", "/api/binary/admin/security/anti-crawler/rules",
            encode_aeds(240, json.dumps({"id": "audit-cp-probe", "name": "Probe", "priority": 999, "action": "log", "match": {"pathPrefix": "/__probe__"}}).encode()),
            auth,
        )
        self.assertEqual(st, 200)
        st, _, _, _ = s.req("DELETE", "/api/binary/admin/security/anti-crawler/rules/audit-cp-probe", headers=auth)
        self.assertEqual(st, 200)

        st, _, _, raw = s.req("GET", "/api/binary/author/audit/summary", headers=auth)
        self.assertEqual(st, 200)
        new_seq = json.loads(decode_aeds(raw)[1])["latestSeq"]
        self.assertGreater(new_seq, cp_seq)

        st, _, _, raw = s.req("GET", f"/api/binary/author/audit/{new_seq}/verify", headers=auth)
        self.assertEqual(st, 200)
        fast_ver = json.loads(decode_aeds(raw)[1])
        self.assertTrue(fast_ver["verified"] and fast_ver["chainValid"] and fast_ver["hmacValid"])
        self.assertEqual(fast_ver["resumedFromSeq"], cp_seq)
        self.assertEqual(fast_ver["checkedCount"], new_seq - cp_seq)

        st, _, _, raw = s.req("GET", f"/api/binary/author/audit/{new_seq}/verify?full=1", headers=auth)
        self.assertEqual(st, 200)
        full_ver = json.loads(decode_aeds(raw)[1])
        self.assertTrue(full_ver["verified"] and full_ver["chainValid"] and full_ver["hmacValid"])
        self.assertEqual(full_ver["resumedFromSeq"], 0)
        self.assertEqual(full_ver["checkedCount"], new_seq)

        orig_sig = s.sql(f"SELECT signature_hex FROM public.v1_audit_checkpoint WHERE id = {cp_id}")
        try:
            s.sql(f"UPDATE public.v1_audit_checkpoint SET signature_hex = repeat('0', length(signature_hex)) WHERE id = {cp_id}")
            st, _, _, raw = s.req("GET", f"/api/binary/author/audit/{new_seq}/verify", headers=auth)
            self.assertEqual(st, 200)
            tampered_ver = json.loads(decode_aeds(raw)[1])
            self.assertTrue(tampered_ver["verified"] and tampered_ver["chainValid"] and tampered_ver["hmacValid"])
            self.assertEqual(tampered_ver["resumedFromSeq"], 0, "Tampered checkpoint signature must fail closed to full sweep")
            self.assertEqual(tampered_ver["checkedCount"], new_seq)
        finally:
            s.sql(f"UPDATE public.v1_audit_checkpoint SET signature_hex = '{orig_sig}' WHERE id = {cp_id}")


if __name__ == "__main__":
    unittest.main()
