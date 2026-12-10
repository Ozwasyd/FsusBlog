"""E2E Domain 03: Comment visibility, cursor pagination, moderation Step-Up, author actions, PoW policy & admin direct comments."""
from __future__ import annotations

import json
import struct
import unittest
import uuid

from tests.e2e.base import shared_stack
from tests.support.aeds_client import (
    aeds_text,
    decode_aeds,
    decode_mfa_challenge_result_proof,
    decode_passkey_login_begin,
    encode_aeds,
    solve_pow_challenge,
)
from tests.support.http_client import cookie_header


class CommentsAndModerationE2ETest(unittest.TestCase):
    def test_01_bounded_comment_roots_visibility_and_cursors(self) -> None:
        s = shared_stack()
        art_id, art2_id = s.ensure_articles()

        # Idempotently seed visibility fixture comments with distinct IDs
        s.sql(f"""
            DELETE FROM public.comment_blocked_region WHERE article_id IN ({art_id}, {art2_id}) AND comment_id IN (103, 200);
            DELETE FROM public.comment WHERE (article_id = {art_id} AND id IN (101, 102, 103, 200, 201, 202, 203, 204))
                                          OR (article_id = {art2_id} AND id BETWEEN 300 AND 321);
            INSERT INTO public.comment
              (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, moderation_status, deleted,
               body, author_mode, display_name, display_language, created_at)
            VALUES
              ({art_id}, 101, NULL, 101, NULL, NULL, 0, 1, false, 'Root comment 1', 3, 'Alice', 'zh-CN', pg_catalog.clock_timestamp()),
              ({art_id}, 102, NULL, 102, NULL, NULL, 0, 1, false, 'Root comment 2', 3, 'Bob', 'zh-CN', pg_catalog.clock_timestamp()),
              ({art_id}, 103, NULL, 103, NULL, NULL, 0, 1, false, 'Root comment 3', 3, 'Carol', 'zh-CN', pg_catalog.clock_timestamp()),
              ({art_id}, 201, 101, 101, 0, 101, 1, 1, false, 'Reply 1', 3, 'Replier', 'zh-CN', pg_catalog.clock_timestamp()),
              ({art_id}, 202, 101, 101, 0, 101, 1, 1, false, 'Reply 2', 3, 'Replier', 'zh-CN', pg_catalog.clock_timestamp()),
              ({art_id}, 203, 101, 101, 0, 101, 1, 1, false, 'Reply 3', 3, 'Replier', 'zh-CN', pg_catalog.clock_timestamp()),
              ({art_id}, 204, 101, 101, 0, 101, 1, 1, false, 'Reply 4', 3, 'Replier', 'zh-CN', pg_catalog.clock_timestamp()),
              ({art_id}, 200, 101, 101, 0, 101, 1, 1, false, 'Blocked reply', 3, 'Replier', 'zh-CN', pg_catalog.clock_timestamp());
            UPDATE public.comment SET deleted = true WHERE article_id={art_id} AND id=102;
            INSERT INTO public.comment_blocked_region (article_id, comment_id, region_code)
              VALUES ({art_id}, 103, 'ZZ'), ({art_id}, 200, 'ZZ');
            INSERT INTO public.comment
              (article_id, id, root_id, depth, moderation_status, deleted, body, author_mode, display_name, display_language, created_at)
              SELECT {art2_id}, i, i, 0, 1, false, 'Cursor root ' || i || '.', 3, 'Fixture', 'en', clock_timestamp()
              FROM generate_series(300, 321) i;
        """)

        st, _, _, raw = s.req("GET", f"/api/binary/comment/{art_id}")
        self.assertEqual(st, 200)
        ctype, cpay = decode_aeds(raw)
        self.assertEqual(ctype, 208)
        self.assertIn(b"Root comment 1", cpay)
        self.assertIn(b"Reply 1", cpay)
        self.assertIn(b"Reply 3", cpay)
        self.assertNotIn(b"Reply 4", cpay)
        self.assertEqual(struct.unpack_from("<q?i", cpay), (0, False, 2))
        for hidden in (b"Root comment 2", b"Root comment 3", b"Blocked reply"):
            self.assertNotIn(hidden, cpay)
        root2 = struct.calcsize("<q?i")
        self.assertEqual(struct.unpack_from("<q", cpay, root2)[0], 102)
        self.assertEqual(cpay[root2 + 40], 1)
        root1 = root2 + 64 + struct.unpack_from("<i", cpay, root2 + 60)[0] + 4
        self.assertEqual(struct.unpack_from("<q", cpay, root1)[0], 101)
        self.assertEqual(struct.unpack_from("<i", cpay, root1 + 36)[0], 3)
        self.assertEqual(cpay[root1 + 41], 1)

        for query, expected, visible, hidden in (
            ("", (302, True, 20), b"Cursor root 302.", b"Cursor root 301."),
            ("?cursor=302", (0, False, 2), b"Cursor root 301.", b"Cursor root 302."),
            ("?cursor=-1", (0, False, 0), None, b"Cursor root "),
        ):
            st, _, _, raw = s.req("GET", f"/api/binary/comment/{art2_id}{query}")
            ctype, cpay = decode_aeds(raw)
            self.assertEqual(st, 200)
            self.assertEqual(ctype, 208)
            self.assertEqual(struct.unpack_from("<q?i", cpay), expected)
            self.assertNotIn(hidden, cpay)
            if visible is not None:
                self.assertIn(visible, cpay)

        for target, article, expected, included, excluded in (
            (202, art_id, (202, 101, 1, 2, False, True, False, True),
             (b"Reply 1", b"Reply 2", b"Reply 3"), (b"Reply 4", b"Blocked reply")),
            (302, art2_id, (302, 302, 0, 2, False, True, True, True),
             (b"Cursor root 301.", b"Cursor root 302.", b"Cursor root 303."), (b"Cursor root 300.", b"Cursor root 304.")),
            (200, art_id, (0, 0, 0, 0, True, False, False, False), (), (b"Blocked reply",)),
            (102, art_id, (0, 0, 0, 0, True, False, False, False), (), (b"Root comment 2",)),
        ):
            st, _, _, raw = s.req("GET", f"/api/binary/comment/{article}/context/{target}?window=2")
            ctype, body = decode_aeds(raw)
            self.assertEqual((st, ctype), (200, 210))
            self.assertEqual(struct.unpack_from("<qqii????", body), expected)
            for item in included:
                self.assertIn(item, body)
            for item in excluded:
                self.assertNotIn(item, body)

        for parent, count in ((101, 4), (201, 0)):
            st, _, _, raw = s.req("GET", f"/api/binary/comment/{art_id}/children/{parent}")
            ctype, body = decode_aeds(raw)
            self.assertEqual((st, ctype), (200, 209))
            self.assertEqual(struct.unpack_from("<qqqii", body), (parent, 101, 0, count, 0))
            self.assertNotIn(b"Blocked reply", body)
            if parent == 101:
                self.assertIn(b"Reply 4", body)

        st, _, _, _ = s.req("GET", f"/api/binary/comment/{art_id}/children/999999")
        self.assertEqual(st, 404)

        st, _, _, raw = s.req("GET", f"/api/binary/comment/{art_id}/thread/101?cursor=202")
        ctype, body = decode_aeds(raw)
        self.assertEqual((st, ctype), (200, 8))
        self.assertEqual(struct.unpack_from("<qq?i", body), (101, 0, False, 2))
        self.assertIn(b"Reply 3", body)
        self.assertIn(b"Reply 4", body)
        self.assertNotIn(b"Reply 2", body)

    def test_02_reader_submit_moderation_step_up_report_and_author_lifecycle(self) -> None:
        s = shared_stack()
        admin_key, _, auth = s.ensure_admin()
        _, _, reader_mut = s.ensure_reader()
        art_id, _ = s.ensure_articles()

        st, _, _, raw = s.req(
            "POST", "/api/v2/comments/pow-challenge.aeds", b"",
            {**reader_mut, "X-Fsus-Pow-Client-Nonce": "0123456789abcdef0123456789abcdef"},
        )
        self.assertEqual(st, 200)
        c_pow = solve_pow_challenge(raw)
        c_sub = encode_aeds(
            32792,
            struct.pack("<iq", art_id, s.pub_id) + uuid.uuid4().bytes + b"\x01"
            + aeds_text("ReaderOne") + aeds_text("Phase 3 comment body!"),
        )
        st, _, _, raw = s.req("POST", "/api/v2/comments/submit.aeds", c_sub, {**reader_mut, "X-Fsus-Pow-Proof": c_pow})
        self.assertEqual(st, 200)
        self.assertEqual(decode_aeds(raw)[0], 32793)
        _, new_cid, _, _ = struct.unpack_from("<iqib", decode_aeds(raw)[1], 0)

        # Claim -> Step-Up -> Decision (without step-up -> 428)
        st, _, _, raw = s.req("POST", "/api/v2/admin/identity/comments/claim.aeds", encode_aeds(32867, struct.pack("<iq", art_id, new_cid)), auth)
        self.assertEqual(st, 200)
        self.assertEqual(decode_aeds(raw)[0], 32868)
        cl_pay = decode_aeds(raw)[1]
        _, _, cver = struct.unpack_from("<iqq", cl_pay, 0)
        tok_len = struct.unpack_from("<I", cl_pay, 20)[0]
        claim_tok = cl_pay[24 : 24 + tok_len].decode("utf-8")
        cl_gen, cl_ver = struct.unpack_from("<qq", cl_pay, 24 + tok_len)

        mod_dec = encode_aeds(
            32869,
            struct.pack("<iqii", art_id, new_cid, 0, 1)
            + aeds_text("Looks clean")
            + struct.pack("<q", cver)
            + aeds_text(claim_tok)
            + struct.pack("<qq", cl_gen, cl_ver),
        )
        st, _, _, _ = s.req("POST", "/api/v2/admin/identity/comments/decision.aeds", mod_dec, auth)
        self.assertEqual(st, 428)

        mod_intent = encode_aeds(32866, struct.pack("<iqii", art_id, new_cid, 0, 1) + aeds_text("Looks clean"))
        st, _, _, raw = s.req("POST", "/api/v2/admin/identity/comments/step-up/begin.aeds", mod_intent, auth)
        self.assertEqual(st, 200)
        su_s, _, su_c = decode_passkey_login_begin(raw)
        st, _, _, raw = s.req(
            "POST", "/api/v2/admin/identity/step-up/passkey/complete.aeds",
            admin_key.make_assertion(su_s, su_c, discoverable=False), auth,
        )
        self.assertEqual(st, 200)
        mod_mfa = decode_mfa_challenge_result_proof(raw)
        st, _, _, _ = s.req("POST", "/api/v2/admin/identity/comments/decision.aeds", mod_dec, {**auth, "X-Fsus-Mfa-Proof": mod_mfa})
        self.assertEqual(st, 200)

        # Context / Thread / Children / Report / Author Edit & Delete
        for path, ftype in (
            (f"/api/binary/comment/{art_id}/context/{new_cid}", 210),
            (f"/api/binary/comment/{art_id}/thread/{new_cid}", 8),
            (f"/api/binary/comment/{art_id}/children/{new_cid}", 209),
        ):
            st, _, _, raw = s.req("GET", path)
            self.assertEqual((st, decode_aeds(raw)[0]), (200, ftype))

        rep_req = encode_aeds(223, json.dumps({"reasonCode": "spam", "detail": "test report"}).encode())
        st, _, _, raw = s.req("POST", f"/api/v2/comments/{art_id}/{new_cid}/report.aeds", rep_req, reader_mut)
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 224))

        elig_req = encode_aeds(32940, struct.pack("<iq", 1, new_cid))
        st, _, _, raw = s.req("POST", f"/api/v2/comments/{art_id}/author/eligibility.aeds", elig_req, reader_mut)
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 32941))

        st, _, _, raw = s.req("POST", f"/api/binary/comment/{new_cid}/author/challenge", encode_aeds(215, b'{"purpose":"edit"}'), reader_mut)
        self.assertEqual(st, 200)
        edit_ch = json.loads(decode_aeds(raw)[1])["challenge"]
        st, _, _, raw = s.req(
            "POST", f"/api/binary/comment/{new_cid}/author/edit",
            encode_aeds(217, json.dumps({"challenge": edit_ch, "content": "Edited Phase 3 comment!"}).encode()), reader_mut,
        )
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(decode_aeds(raw)[1])["code"], "ok")

        st, _, _, raw = s.req("POST", f"/api/binary/comment/{new_cid}/author/challenge", encode_aeds(215, b'{"purpose":"delete"}'), reader_mut)
        self.assertEqual(st, 200)
        del_ch = json.loads(decode_aeds(raw)[1])["challenge"]
        st, _, _, raw = s.req(
            "POST", f"/api/binary/comment/{new_cid}/author/delete",
            encode_aeds(219, json.dumps({"challenge": del_ch}).encode()), reader_mut,
        )
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(decode_aeds(raw)[1])["code"], "ok")

    def test_03_root_comment_pow_policy_and_admin_direct_comment(self) -> None:
        s = shared_stack()
        admin_key, admin_jar, auth = s.ensure_admin()
        art_id, _ = s.ensure_articles()

        st, _, _, raw = s.req("GET", "/api/v2/admin/identity/operations/risk-readiness/root-comment-proof.aeds", headers=auth)
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 33008))
        ppay = decode_aeds(raw)[1]
        p_gen = struct.unpack_from("<q", ppay, 0)[0]
        p_dlen = struct.unpack_from("<I", ppay, 8)[0]
        p_dig = ppay[12 : 12 + p_dlen].decode("utf-8")
        pow_cmd = encode_aeds(33009, struct.pack("<q", p_gen) + aeds_text(p_dig) + struct.pack("<ib", 90, 0))
        st, _, _, raw = s.req("POST", "/api/v2/admin/identity/operations/risk-readiness/root-comment-proof/step-up/begin.aeds", pow_cmd, auth)
        self.assertEqual(st, 200)
        su_s, _, su_c = decode_passkey_login_begin(raw)
        st, _, _, raw = s.req(
            "POST", "/api/v2/admin/identity/operations/risk-readiness/root-comment-proof/step-up/complete.aeds",
            admin_key.make_assertion(su_s, su_c, discoverable=False), auth,
        )
        self.assertEqual(st, 200)
        pow_mfa = decode_mfa_challenge_result_proof(raw)
        st, _, _, raw = s.req(
            "POST", "/api/v2/admin/identity/operations/risk-readiness/root-comment-proof/apply.aeds",
            pow_cmd, {**auth, "X-Fsus-Mfa-Proof": pow_mfa},
        )
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 33008))

        # Admin PoW-exempt direct public comment + frozen official author badge
        pub_gen = int(s.sql(f"SELECT publication_id FROM public.article_publication WHERE article_id={art_id}"))
        st, elig_hdrs, _, _ = s.req(
            "GET", f"/api/v2/comments/eligibility/{art_id}.aeds?publication={pub_gen}",
            headers={"Cookie": cookie_header(admin_jar)},
        )
        self.assertEqual(st, 200)
        self.assertEqual(elig_hdrs.get("x-fsus-comment-pow-exempt"), "1")
        direct_body = encode_aeds(
            32792,
            struct.pack("<iq", art_id, pub_gen) + uuid.uuid4().bytes + b"\x01"
            + aeds_text(s.admin_handle) + aeds_text("Direct official admin note without PoW."),
        )
        st, _, _, raw = s.req("POST", "/api/v2/comments/submit.aeds", direct_body, auth)
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 32793))
        self.assertEqual(decode_aeds(raw)[1][12], 1, "Admin direct comment must publish immediately")
        st, _, _, raw = s.req("GET", f"/api/binary/comment/{art_id}")
        self.assertEqual(st, 200)
        self.assertIn(b"author", decode_aeds(raw)[1])


if __name__ == "__main__":
    unittest.main()
