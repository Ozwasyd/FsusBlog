"""E2E Domain 06: V1 content filter (TC/SC), regional moderation policy, and RFC 9474 Blind RSA-PSS ZK anonymous comments."""
from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
import struct
from threading import Barrier
import unittest

from tests.e2e.base import isolated_stack, shared_stack
from tests.support.aeds_client import decode_aeds, encode_aeds


class V1ModerationAndZkCommentsE2ETest(unittest.TestCase):
    def test_01_content_filter_tc_sc_and_region_policy(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        art_id, _ = s.ensure_articles()
        s.ensure_sensitive_dict()

        prev_req = encode_aeds(240, json.dumps({"text": "這是一條包含違禁詞的測試", "articleId": art_id, "regionCode": "CN"}).encode())
        st, _, _, raw = s.req("POST", "/api/binary/author/moderation/replay/preview", prev_req, auth)
        self.assertEqual(st, 200)
        prev_res = json.loads(decode_aeds(raw)[1])
        self.assertTrue(prev_res["blocked"])
        self.assertGreaterEqual(len(prev_res["matchedSensitive"]), 1)

        reg_req = encode_aeds(
            240,
            json.dumps({"regionCode": "EU", "commentMode": "moderated", "requirePreModeration": True, "allowAnonymous": True}).encode(),
        )
        st, _, _, _ = s.req("POST", "/api/binary/author/moderation/runtime/region-state", reg_req, auth)
        self.assertEqual(st, 200)
        st, _, _, raw = s.req("GET", "/api/binary/author/moderation/effective-policy/EU", headers=auth)
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(decode_aeds(raw)[1])["regionCode"], "EU")

    def test_02_zk_anonymous_credential_blind_rsa_and_governance(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        _, _, reader_mut = s.ensure_reader()
        art_id, _ = s.ensure_articles()

        st, _, _, raw = s.req("GET", "/api/binary/anonymous-credential/root")
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(decode_aeds(raw)[1])["circuitId"], "fsus.anonymous.comment.v5")

        st, _, _, raw = s.req("GET", "/api/binary/anonymous-credential/circuit")
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(decode_aeds(raw)[1])["curve"], "bn254")

        st, _, _, raw = s.req("GET", "/api/binary/anonymous-credential/blind-issuer")
        self.assertEqual(st, 200)
        bi = json.loads(decode_aeds(raw)[1])
        n_int = int(bi["nHex"], 16)
        e_int = int(bi["eHex"], 16)
        mod_bytes = bi["modBytes"]
        em_bits = n_int.bit_length() - 1
        em_len = (em_bits + 7) // 8

        # Pure-Python EMSA-PSS-SHA256 + RFC 9474 blinding
        cred_msg = b"fsus.anonymous.comment.v5:epoch=1:cred=test001"
        m_hash = hashlib.sha256(cred_msg).digest()
        pss_salt = os.urandom(32)
        h_pss = hashlib.sha256(b"\x00" * 8 + m_hash + pss_salt).digest()
        db_len = em_len - 32 - 1
        db = b"\x00" * (db_len - 33) + b"\x01" + pss_salt
        mask = b"".join(hashlib.sha256(h_pss + struct.pack(">I", c)).digest() for c in range((db_len + 31) // 32))[:db_len]
        masked_db = bytearray(a ^ b for a, b in zip(db, mask))
        unused = 8 * em_len - em_bits
        if unused > 0:
            masked_db[0] &= 0xFF >> unused
        em = bytes(masked_db) + h_pss + b"\xbc"
        m_int = int.from_bytes(em, "big")
        r_blind = 133713371337
        blinded_int = (m_int * pow(r_blind, e_int, n_int)) % n_int
        blinded_hex = blinded_int.to_bytes(mod_bytes, "big").hex()

        st, _, _, raw = s.req(
            "POST", "/api/binary/anonymous-credential/blind-issue",
            encode_aeds(240, json.dumps({"blindedMessageHex": blinded_hex}).encode()), reader_mut,
        )
        self.assertEqual(st, 200)
        bi_res = json.loads(decode_aeds(raw)[1])
        z_int = int(bi_res["blindSignatureHex"], 16)
        unblinded_sig = ((z_int * pow(r_blind, -1, n_int)) % n_int).to_bytes(mod_bytes, "big").hex()

        # Credential-free invariant: Cookie on anonymous-ticket MUST fail closed with 400
        nul_hex = hashlib.sha256(b"nullifier-art1-anon1").hexdigest()
        tkt_req = encode_aeds(
            240,
            json.dumps({
                "articleId": art_id, "epoch": 1, "scope": f"comment:v1:article:{art_id}:top",
                "nullifierHash": nul_hex, "credentialMessage": cred_msg.decode(), "credentialSignatureHex": unblinded_sig,
            }).encode(),
        )
        st, _, _, _ = s.req("POST", "/api/binary/comment/anonymous-ticket", tkt_req, reader_mut)
        self.assertEqual(st, 400)

        st, _, _, raw = s.req("POST", "/api/binary/comment/anonymous-ticket", tkt_req, s.base_mut)
        self.assertEqual(st, 200)
        anon_ticket = json.loads(decode_aeds(raw)[1])["ticket"]

        anon_sub = encode_aeds(
            240,
            json.dumps({
                "ticket": anon_ticket, "body": "Zero-knowledge anonymous comment in V3!",
                "displayName": "AnonScholar", "managementPublicKeyHex": "11" * 32,
            }).encode(),
        )
        st, _, _, raw = s.req("POST", "/api/binary/comment/anonymous", anon_sub, s.base_mut)
        self.assertEqual(st, 200)
        self.assertGreater(json.loads(decode_aeds(raw)[1])["commentId"], 0)

        # Admin anonymous governance + full revocation snapshot
        st, _, _, raw = s.req("GET", "/api/binary/admin/anonymous-governance/status", headers=auth)
        self.assertEqual(st, 200)
        self.assertGreaterEqual(json.loads(decode_aeds(raw)[1])["nullifierTotal"], 1)

        st, _, _, raw = s.req(
            "POST", "/api/binary/admin/anonymous-governance/credentials/revoke",
            encode_aeds(240, json.dumps({"epoch": 1, "credentialHash": "aa" * 32}).encode()), auth,
        )
        self.assertEqual(st, 200)
        rev_res = json.loads(decode_aeds(raw)[1])
        st, _, _, _ = s.req(
            "GET", f"/api/binary/anonymous-credential/revocation/1/{rev_res['revocationVersion']}/{rev_res['revocationRoot']}/full.aeds"
        )
        self.assertEqual(st, 200)


    def test_03_blind_issuer_first_reads_share_the_persisted_key(self) -> None:
        issuer_path = "/api/binary/anonymous-credential/blind-issuer"
        with isolated_stack(prefix="fsusv3_e2e_issuer_") as s:
            self.assertEqual(s.sql("SELECT count(*) FROM public.v1_anon_blind_issuer_key"), "0")
            concurrent_readers = 4
            ready = Barrier(concurrent_readers)

            def read_issuer() -> tuple[int, dict[str, str], list[str], bytes]:
                ready.wait(timeout=5)
                return s.req("GET", issuer_path)

            with ThreadPoolExecutor(max_workers=concurrent_readers) as executor:
                pending = [executor.submit(read_issuer) for _ in range(concurrent_readers)]
                responses = [request.result() for request in pending]

            for status, headers, _, body in responses:
                self.assertEqual(status, 200)
                self.assertEqual(headers.get("cache-control"), "no-store")
                self.assertEqual(body, responses[0][3])

            frame_type, payload = decode_aeds(responses[0][3])
            self.assertEqual(frame_type, 240)
            issuer = json.loads(payload)
            persisted = json.loads(s.sql(
                "SELECT json_build_object('keyId', key_id, 'nHex', n_hex, 'eHex', e_hex) "
                "FROM public.v1_anon_blind_issuer_key WHERE active"
            ))
            self.assertEqual({k: issuer[k] for k in persisted}, persisted)
            expected_hash = hashlib.sha256(f"{issuer['nHex']}:{issuer['eHex']}".encode("ascii")).hexdigest()
            self.assertEqual(issuer["issuerPublicKeyHash"], expected_hash)

            s.restart_server()
            status, _, _, body = s.req("GET", issuer_path)
            self.assertEqual((status, body), (200, responses[0][3]))
            status, _, _, body = s.req("GET", "/api/binary/anonymous-credential/root")
            self.assertEqual(status, 200)
            self.assertEqual(json.loads(decode_aeds(body)[1])["issuerPublicKeyHash"], expected_hash)


if __name__ == "__main__":
    unittest.main()
