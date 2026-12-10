"""E2E Domain 06: V1 content filter (TC/SC), regional moderation policy, and PQ ML-DSA-65 + SHA-384 mix-pool anonymous comments."""
from __future__ import annotations

import base64
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
import struct
from threading import Barrier
import time
import unittest

from tests.e2e.base import isolated_stack, shared_stack
from tests.support.aeds_client import (
    aeds_text,
    decode_aeds,
    decode_mfa_challenge_result_proof,
    decode_passkey_login_begin,
    encode_aeds,
)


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

    def test_02_pq_anonymous_credential_mix_pool_and_governance(self) -> None:
        s = shared_stack()
        admin_key, _, auth = s.ensure_admin()
        _, _, reader_mut = s.ensure_reader()
        art_id, _ = s.ensure_articles()

        st, _, _, raw = s.req("GET", "/api/binary/anonymous-credential/root")
        self.assertEqual(st, 200)
        root_doc = json.loads(decode_aeds(raw)[1])
        self.assertEqual(root_doc["circuitId"], "fsus.anonymous.comment.mldsa65.v1")
        self.assertEqual(root_doc["algorithm"], "ML_DSA_65")
        self.assertEqual(root_doc["hashAlgorithm"], "SHA-384")

        st, _, _, raw = s.req("GET", "/api/binary/anonymous-credential/circuit")
        self.assertEqual(st, 200)
        circ_doc = json.loads(decode_aeds(raw)[1])
        self.assertEqual(circ_doc["proofSystem"], "ML-DSA-65-Mixed")
        self.assertEqual(circ_doc["signatureAlgorithm"], "ML_DSA_65")
        self.assertEqual(circ_doc["hashAlgorithm"], "SHA-384")

        st, _, _, raw = s.req("GET", "/api/binary/anonymous-credential/issuer")
        self.assertEqual(st, 200)
        issuer = json.loads(decode_aeds(raw)[1])
        self.assertEqual(issuer["algorithm"], "ML_DSA_65")
        self.assertEqual(issuer["publicKeyBytes"], 1952)
        self.assertEqual(issuer["signatureBytes"], 3309)

        # Phase 1: Authenticated enqueue into batch/time-window mix pool
        claim_secret = os.urandom(32)
        claim_tag_hex = hashlib.sha384(claim_secret).hexdigest()
        cred_token_hex = os.urandom(32).hex()
        st, _, _, raw = s.req(
            "POST", "/api/binary/anonymous-credential/request",
            encode_aeds(240, json.dumps({
                "claimTagHex": claim_tag_hex,
                "credentialTokenHex": cred_token_hex,
                "epoch": 1,
            }).encode()),
            reader_mut,
        )
        self.assertEqual(st, 200, raw)
        req_res = json.loads(decode_aeds(raw)[1])
        self.assertTrue(req_res["queued"])

        # Phase 2: Credential-free anonymous collect (Cookie MUST fail closed with 400!)
        collect_frame = encode_aeds(240, json.dumps({"claimSecretHex": claim_secret.hex()}).encode())
        st, _, _, _ = s.req("POST", "/api/binary/anonymous-credential/collect", collect_frame, reader_mut)
        self.assertEqual(st, 400)

        collected = None
        for _ in range(40):
            st, _, _, raw = s.req("POST", "/api/binary/anonymous-credential/collect", collect_frame, s.base_mut)
            if st == 200:
                doc = json.loads(decode_aeds(raw)[1])
                if doc.get("ready"):
                    collected = doc
                    break
            time.sleep(0.05)
        self.assertIsNotNone(collected, "Mix pool did not release signed ML-DSA-65 credential")
        assert collected is not None
        self.assertEqual(collected["algorithm"], "ML_DSA_65")
        cred_msg = collected["credentialMessage"]
        cred_sig_b64 = collected["credentialSignatureB64"]
        sig_bytes = base64.urlsafe_b64decode(cred_sig_b64 + "=" * (-len(cred_sig_b64) % 4))
        self.assertEqual(len(sig_bytes), 3309)

        # Burn-on-read: second collect must report ready=False and mix queue must be drained
        st, _, _, raw = s.req("POST", "/api/binary/anonymous-credential/collect", collect_frame, s.base_mut)
        self.assertEqual(st, 200)
        self.assertFalse(json.loads(decode_aeds(raw)[1])["ready"])
        self.assertEqual(s.sql("SELECT count(*) FROM public.v1_anon_mix_queue"), "0")

        # Phase 3: Credential-free anonymous ticket (Cookie MUST fail closed with 400!)
        nul_hex = hashlib.sha384(f"fsus:anon-nullifier:1:{art_id}:{cred_msg}".encode()).hexdigest()
        tkt_req = encode_aeds(
            240,
            json.dumps({
                "articleId": art_id, "epoch": 1, "scope": f"comment:v1:article:{art_id}:top",
                "nullifierHash": nul_hex, "credentialMessage": cred_msg, "credentialSignatureB64": cred_sig_b64,
            }).encode(),
        )
        st, _, _, _ = s.req("POST", "/api/binary/comment/anonymous-ticket", tkt_req, reader_mut)
        self.assertEqual(st, 400)

        st, _, _, raw = s.req("POST", "/api/binary/comment/anonymous-ticket", tkt_req, s.base_mut)
        self.assertEqual(st, 200, raw)
        anon_ticket = json.loads(decode_aeds(raw)[1])["ticket"]

        anon_sub = encode_aeds(
            240,
            json.dumps({
                "ticket": anon_ticket, "body": "Post-quantum ML-DSA-65 anonymous comment in V3!",
                "displayName": "AnonScholarPQ", "managementPublicKeyHex": "11" * 1952,
            }).encode(),
        )
        st, _, _, raw = s.req("POST", "/api/binary/comment/anonymous", anon_sub, s.base_mut)
        self.assertEqual(st, 200, raw)
        anon_res = json.loads(decode_aeds(raw)[1])
        anon_cid = int(anon_res["commentId"])
        self.assertGreater(anon_cid, 0)
        self.assertEqual(anon_res["moderationStatus"], 0)
        self.assertEqual(
            s.sql(f"SELECT count(*) FROM public.comment_submit_command WHERE article_id = {art_id} AND comment_id = {anon_cid}"),
            "0",
        )

        # Admin moderation lifecycle on anonymous comment (must not require comment_submit_command)
        st, _, _, raw = s.req(
            "POST", "/api/v2/admin/identity/comments/claim.aeds",
            encode_aeds(32867, struct.pack("<iq", art_id, anon_cid)), auth,
        )
        self.assertEqual(st, 200, raw)
        self.assertEqual(decode_aeds(raw)[0], 32868)
        cl_pay = decode_aeds(raw)[1]
        _, _, cver = struct.unpack_from("<iqq", cl_pay, 0)
        tok_len = struct.unpack_from("<I", cl_pay, 20)[0]
        claim_tok = cl_pay[24 : 24 + tok_len].decode("utf-8")
        cl_gen, cl_ver = struct.unpack_from("<qq", cl_pay, 24 + tok_len)

        mod_intent = encode_aeds(32866, struct.pack("<iqii", art_id, anon_cid, 0, 1) + aeds_text("Approved anonymous comment"))
        st, _, _, raw = s.req("POST", "/api/v2/admin/identity/comments/step-up/begin.aeds", mod_intent, auth)
        self.assertEqual(st, 200, raw)
        su_s, _, su_c = decode_passkey_login_begin(raw)
        st, _, _, raw = s.req(
            "POST", "/api/v2/admin/identity/step-up/passkey/complete.aeds",
            admin_key.make_assertion(su_s, su_c, discoverable=False), auth,
        )
        self.assertEqual(st, 200, raw)
        mod_mfa = decode_mfa_challenge_result_proof(raw)

        mod_dec = encode_aeds(
            32869,
            struct.pack("<iqii", art_id, anon_cid, 0, 1)
            + aeds_text("Approved anonymous comment")
            + struct.pack("<q", cver)
            + aeds_text(claim_tok)
            + struct.pack("<qq", cl_gen, cl_ver),
        )
        st, _, _, raw = s.req(
            "POST", "/api/v2/admin/identity/comments/decision.aeds",
            mod_dec, {**auth, "X-Fsus-Mfa-Proof": mod_mfa},
        )
        self.assertEqual(st, 200, raw)
        self.assertEqual(
            s.sql(f"SELECT moderation_status FROM public.comment WHERE article_id = {art_id} AND id = {anon_cid}"),
            "1",
        )
        self.assertEqual(
            s.sql(f"SELECT count(*) FROM public.admin_comment_moderation WHERE article_id = {art_id} AND comment_id = {anon_cid}"),
            "1",
        )
        st, _, _, raw = s.req("GET", f"/api/binary/comment/{art_id}/context/{anon_cid}")
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 210))

        # Admin anonymous governance + full revocation snapshot (96-hex SHA-384 credentialHash)
        st, _, _, raw = s.req("GET", "/api/binary/admin/anonymous-governance/status", headers=auth)
        self.assertEqual(st, 200)
        self.assertGreaterEqual(json.loads(decode_aeds(raw)[1])["nullifierTotal"], 1)

        st, _, _, raw = s.req(
            "POST", "/api/binary/admin/anonymous-governance/credentials/revoke",
            encode_aeds(240, json.dumps({"epoch": 1, "credentialHash": "aa" * 48}).encode()), auth,
        )
        self.assertEqual(st, 200)
        rev_res = json.loads(decode_aeds(raw)[1])
        st, _, _, _ = s.req(
            "GET", f"/api/binary/anonymous-credential/revocation/1/{rev_res['revocationVersion']}/{rev_res['revocationRoot']}/full.aeds"
        )
        self.assertEqual(st, 200)

    def test_03_pq_issuer_first_reads_share_the_persisted_key(self) -> None:
        issuer_path = "/api/binary/anonymous-credential/issuer"
        with isolated_stack(prefix="fsusv3_e2e_issuer_") as s:
            self.assertEqual(s.sql("SELECT count(*) FROM public.v1_anon_issuer_key"), "0")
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
            pk_b64 = issuer["publicKeyB64"]
            pk_bytes = base64.urlsafe_b64decode(pk_b64 + "=" * (-len(pk_b64) % 4))
            self.assertEqual(len(pk_bytes), 1952)
            persisted = json.loads(s.sql(
                "SELECT json_build_object('keyId', key_id, 'algorithm', algorithm, 'issuerPublicKeyHash', encode(public_key_digest, 'hex')) "
                "FROM public.v1_anon_issuer_key WHERE active"
            ))
            self.assertEqual({k: issuer[k] for k in persisted}, persisted)
            expected_hash = hashlib.sha384(pk_bytes).hexdigest()
            self.assertEqual(issuer["issuerPublicKeyHash"], expected_hash)

            s.restart_server()
            status, _, _, body = s.req("GET", issuer_path)
            self.assertEqual((status, body), (200, responses[0][3]))
            status, _, _, body = s.req("GET", "/api/binary/anonymous-credential/root")
            self.assertEqual(status, 200)
            self.assertEqual(json.loads(decode_aeds(body)[1])["issuerPublicKeyHash"], expected_hash)

    def test_04_builtin_default_dictionaries_seeded_and_active(self) -> None:
        with isolated_stack(prefix="fsusv3_e2e_defdict_") as s:
            _, _, auth = s.ensure_admin()

            # The dictionary listing reads the snapshot directly, before any route can load it.
            # Seeded rules must already be compiled when the listener becomes ready.
            st, _, _, raw = s.req("GET", "/api/binary/author/moderation/dictionaries", headers=auth)
            self.assertEqual(st, 200, raw)
            listing = json.loads(decode_aeds(raw)[1])
            self.assertGreater(listing["generation"], 0)
            dicts = {d["id"]: d for d in listing["dictionaries"]}
            self.assertIn("default-sensitive", dicts)
            self.assertIn("default-ad", dicts)
            self.assertTrue(dicts["default-sensitive"]["enabled"])
            self.assertTrue(dicts["default-ad"]["enabled"])
            self.assertEqual(dicts["default-sensitive"]["kind"], "sensitive")
            self.assertEqual(dicts["default-ad"]["kind"], "ad")
            self.assertGreaterEqual(dicts["default-sensitive"]["wordCount"], 7000)
            self.assertGreaterEqual(dicts["default-ad"]["wordCount"], 50)

            st, _, _, raw = s.req("GET", "/api/binary/author/moderation/overview", headers=auth)
            self.assertEqual(st, 200, raw)
            ov = json.loads(decode_aeds(raw)[1])
            self.assertEqual(ov["generation"], listing["generation"])
            self.assertEqual(ov["enabledDictionaries"], 2)
            self.assertEqual(ov["pendingComments"], int(s.sql(
                "SELECT COUNT(*) FROM public.comment WHERE moderation_status = 0 AND NOT deleted")))
            self.assertEqual(ov["regionPolicyCount"], int(s.sql(
                "SELECT COUNT(*) FROM public.v1_region_legal_policy")))
            self.assertGreaterEqual(ov["sensitiveWordCount"], 7000)
            self.assertGreaterEqual(ov["adWordCount"], 50)

            # Sensitive hit (including TC->SC folding) -> hard blocked.
            st, _, _, raw = s.req(
                "POST", "/api/binary/author/moderation/replay/preview",
                encode_aeds(240, json.dumps({"text": "違規測試：出售雷管配方", "regionCode": "CN"}).encode()),
                auth,
            )
            self.assertEqual(st, 200, raw)
            sens_res = json.loads(decode_aeds(raw)[1])
            self.assertTrue(sens_res["blocked"])
            self.assertGreaterEqual(len(sens_res["matchedSensitive"]), 1)

            # Ad hit -> flagged for pre-moderation, not hard-blocked by keyword filter.
            st, _, _, raw = s.req(
                "POST", "/api/binary/author/moderation/replay/preview",
                encode_aeds(240, json.dumps({"text": "欢迎联系我私聊赚钱，日入过千", "regionCode": "GLOBAL"}).encode()),
                auth,
            )
            self.assertEqual(st, 200, raw)
            ad_res = json.loads(decode_aeds(raw)[1])
            self.assertFalse(ad_res["blocked"])
            self.assertTrue(ad_res["requiresModeration"])
            self.assertGreaterEqual(len(ad_res["matchedAd"]), 1)

            # Benign technical Chinese/English comment -> clean pass.
            st, _, _, raw = s.req(
                "POST", "/api/binary/author/moderation/replay/preview",
                encode_aeds(240, json.dumps({"text": "我在北京写 C++23 gcd 与前端 JS 代理代码，非常安全可靠。", "regionCode": "GLOBAL"}).encode()),
                auth,
            )
            self.assertEqual(st, 200, raw)
            clean_res = json.loads(decode_aeds(raw)[1])
            self.assertFalse(clean_res["blocked"])
            self.assertEqual(clean_res["matchedSensitive"], [])
            self.assertEqual(clean_res["matchedAd"], [])

            # Toggling global runtime switches must share compiled automata without losing dictionary terms.
            st, _, _, raw = s.req(
                "POST", "/api/binary/author/moderation/runtime/global-state",
                encode_aeds(240, json.dumps({
                    "globalCommentsEnabled": True,
                    "globalAnonymousEnabled": True,
                    "globalPreModeration": False,
                }).encode()),
                auth,
            )
            self.assertEqual(st, 200, raw)
            st, _, _, raw = s.req("GET", "/api/binary/author/moderation/runtime/status", headers=auth)
            self.assertEqual(st, 200, raw)
            rt = json.loads(decode_aeds(raw)[1])
            self.assertFalse(rt["globalPreModeration"])
            self.assertEqual(rt["sensitiveTerms"], ov["sensitiveWordCount"])
            self.assertEqual(rt["adTerms"], ov["adWordCount"])

    def test_05_moderation_requires_a_confirmed_dictionary_commit(self) -> None:
        with isolated_stack(prefix="fsusv3_e2e_filter_commit_") as s:
            _, _, auth = s.ensure_admin()
            s.admin_sql(
                "CREATE TABLE public.test_allowed_dictionary (id text PRIMARY KEY); "
                "INSERT INTO public.test_allowed_dictionary VALUES ('test-approved'); "
                "ALTER TABLE public.v1_filter_dictionary_version "
                "ADD CONSTRAINT test_dictionary_commit_guard FOREIGN KEY (dict_id) "
                "REFERENCES public.test_allowed_dictionary (id) DEFERRABLE INITIALLY DEFERRED NOT VALID"
            )
            root = "/api/binary/author/moderation"

            def reload_dictionary(dictionary_id: str, term: str) -> tuple[int, bytes]:
                body = encode_aeds(240, json.dumps({"id": dictionary_id, "content": term}).encode())
                status, _, _, response = s.req("POST", f"{root}/dictionaries/reload", body, auth)
                return status, response

            status, added = reload_dictionary("test-approved", "approvedfixtureterm")
            self.assertEqual(status, 200, added)
            committed = json.loads(decode_aeds(added)[1])

            status, rejected = reload_dictionary("test-rejected", "rejectedfixtureterm")
            self.assertEqual(status, 500, rejected)
            self.assertEqual(s.sql(
                "SELECT count(*) FROM public.v1_filter_dictionary WHERE id = 'test-rejected'"
            ), "0")

            status, _, _, raw = s.req("GET", f"{root}/runtime/status", headers=auth)
            self.assertEqual(status, 200, raw)
            current = json.loads(decode_aeds(raw)[1])
            self.assertEqual(current["filterGeneration"], committed["generation"])
            self.assertEqual(current["sensitiveTerms"], committed["sensitiveTerms"])

            status, _, _, raw = s.req("POST", f"{root}/replay/preview", encode_aeds(240, json.dumps({
                "text": "approvedfixtureterm rejectedfixtureterm",
            }).encode()), auth)
            self.assertEqual(status, 200, raw)
            self.assertEqual(json.loads(decode_aeds(raw)[1])["matchedSensitive"], ["approvedfixtureterm"])

            s.admin_sql(
                "INSERT INTO public.test_allowed_dictionary VALUES ('test-unconfirmed'); "
                "CREATE FUNCTION public.test_report_unknown_completion() RETURNS trigger LANGUAGE plpgsql AS $$ "
                "BEGIN RAISE SQLSTATE '40003' USING MESSAGE = 'Fixture completion status unknown'; END; $$; "
                "CREATE CONSTRAINT TRIGGER test_unconfirmed_dictionary_commit "
                "AFTER INSERT ON public.v1_filter_dictionary_version DEFERRABLE INITIALLY DEFERRED "
                "FOR EACH ROW WHEN (NEW.dict_id = 'test-unconfirmed') "
                "EXECUTE FUNCTION public.test_report_unknown_completion()"
            )
            status, unconfirmed = reload_dictionary("test-unconfirmed", "unknownfixtureterm")
            self.assertEqual(status, 500, unconfirmed)
            status, _, _, raw = s.req("GET", f"{root}/runtime/status", headers=auth)
            self.assertEqual(status, 503, raw)
            status, _, _, raw = s.req("POST", f"{root}/replay/preview", encode_aeds(240, b'{"text":"fixture"}'), auth)
            self.assertEqual(status, 503, raw)

            s.admin_sql(
                "DROP TRIGGER test_unconfirmed_dictionary_commit ON public.v1_filter_dictionary_version; "
                "DROP FUNCTION public.test_report_unknown_completion()"
            )
            s.restart_server()
            status, _, _, raw = s.req("GET", f"{root}/runtime/status", headers=auth)
            self.assertEqual(status, 200, raw)
            self.assertEqual(json.loads(decode_aeds(raw)[1])["sensitiveTerms"], committed["sensitiveTerms"])


if __name__ == "__main__":
    unittest.main()
