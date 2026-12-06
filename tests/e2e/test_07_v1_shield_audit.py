"""E2E Domain 07: 8-provider security challenges, pre-route WAF shield, anti-spoof crawler, CSP & hash-chained audit log."""
from __future__ import annotations

import hashlib
import json
import unittest

from tests.e2e.base import shared_stack
from tests.support.aeds_client import decode_aeds, encode_aeds


class V1ShieldChallengesAndAuditE2ETest(unittest.TestCase):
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
