"""E2E Domain 11: Per-article piecewise waveform backdrop lifecycle, ARD6, SSR SVG, proof v4 & rollback."""
from __future__ import annotations

import hashlib
import json
import struct
import time
import unittest
import uuid

from tests.e2e.base import shared_stack
from tests.support.aeds_client import aeds_text, decode_aeds, encode_aeds

FRAME_DRAFT = 32770
FRAME_DRAFT_COMMAND = 32771
FRAME_ARTICLE_DETAIL = 2
FRAME_ARTICLE_BACKDROP = 33087
FRAME_ARTICLE_BACKDROP_COMMAND = 33088
FRAME_SCHEDULE_COMMAND = 32826

ARD6_MAGIC = 0x41524436
FBP1_MAGIC = 0x31504246


def make_fbp1_pack(tone: int = 1, intensity: int = 204, mobile_vb: tuple[int, int, int, int] = (920, 40, 620, 420)) -> bytes:
    out = bytearray()
    out += struct.pack("<IBBBBHHHHH", FBP1_MAGIC, 1, tone, intensity, 0, *mobile_vb, 2)
    # Path 0: opacity 255, 2 subpaths (C^-1 jump)
    out += struct.pack("<BB", 255, 2)
    out += struct.pack("<HHH", 1, 5461, 5461)
    out += struct.pack("<HHHHHH", 10922, 16384, 16384, 21845, 21845, 27306)
    out += struct.pack("<HHH", 1, 32768, 32768)
    out += struct.pack("<HHHHHH", 40000, 40000, 50000, 50000, 60074, 60074)
    # Path 1: opacity 128, 1 subpath
    out += struct.pack("<BB", 128, 1)
    out += struct.pack("<HHH", 1, 0, 0)
    out += struct.pack("<HHHHHH", 16384, 16384, 49151, 49151, 65535, 65535)
    return bytes(out)


def encode_backdrop_cmd(
    article_id: int,
    expected_revision: int,
    enabled: bool,
    source_json: str,
    baked_pack: bytes,
    command_id: bytes | None = None,
    schema_version: int | None = None,
) -> bytes:
    cid = command_id or uuid.uuid4().bytes
    sv = (1 if enabled else 0) if schema_version is None else schema_version
    payload = (
        struct.pack("<iq", article_id, expected_revision)
        + cid
        + struct.pack("<Bi", 1 if enabled else 0, sv)
        + aeds_text(source_json)
        + struct.pack("<i", len(baked_pack))
        + baked_pack
    )
    return encode_aeds(FRAME_ARTICLE_BACKDROP_COMMAND, payload)


def decode_backdrop_state(frame: bytes) -> tuple[int, int, bool, int, str, bytes]:
    ftype, pay = decode_aeds(frame)
    assert ftype == FRAME_ARTICLE_BACKDROP, f"expected ArticleBackdrop ({FRAME_ARTICLE_BACKDROP}), got {ftype}"
    aid, rev, enabled_b, sv = struct.unpack_from("<iqBi", pay, 0)
    off = 17
    src_len = struct.unpack_from("<i", pay, off)[0]
    off += 4
    src = pay[off:off + src_len].decode("utf-8")
    off += src_len
    pack_len = struct.unpack_from("<i", pay, off)[0]
    off += 4
    pack = pay[off:off + pack_len]
    assert off + pack_len == len(pay)
    return aid, rev, enabled_b == 1, sv, src, pack


def decode_ard6_detail(frame: bytes) -> tuple[int, bytes]:
    ftype, pay = decode_aeds(frame)
    assert ftype == FRAME_ARTICLE_DETAIL
    magic, version = struct.unpack_from("<II", pay, 0)
    assert magic == ARD6_MAGIC and version == 6
    record_off, record_size = struct.unpack_from("<ii", pay, 12)
    assert record_size == 124
    pub_id = struct.unpack_from("<q", pay, record_off + 60)[0]
    blob_off = struct.unpack_from("<i", pay, 36)[0]
    bd_off, bd_len = struct.unpack_from("<ii", pay, record_off + 116)
    return pub_id, pay[blob_off + bd_off:blob_off + bd_off + bd_len]


class ArticleBackdropE2ETest(unittest.TestCase):
    def test_01_backdrop_authoring_carry_forward_publish_proof_v4_and_clear(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        pack = make_fbp1_pack(tone=1, intensity=204)
        pack_sha = hashlib.sha384(pack).hexdigest()
        source_json = json.dumps({
            "schema_version": 1,
            "tone": "academic-blue",
            "intensity": 0.8,
            "mobileViewBox": [920, 40, 620, 420],
            "tolerance": 0.45,
            "groups": [{
                "id": "g1",
                "label": "Group 1",
                "beamCount": 2,
                "frame": "screen",
                "opacityExpr": "1",
                "anchors": [{"x": 220, "y": 40}, {"x": 220, "y": 960}],
                "boundaries": [],
                "segments": [{"empty": False, "dx": "v * 40", "dy": "0"}],
            }],
        })

        # 1. Create a fresh draft and verify backdrop starts disabled
        save_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text("Backdrop E2E") + aeds_text("Initial body.")
        st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(FRAME_DRAFT_COMMAND, save_pay), auth)
        self.assertEqual(st, 200)
        aid, rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)

        st, _, _, raw_get = s.req("GET", f"/api/v2/authoring/draft/{aid}/backdrop.aeds?revision={rev}", b"", auth)
        self.assertEqual(st, 200)
        got_aid, got_rev, enabled, sv, src, got_pack = decode_backdrop_state(raw_get)
        self.assertEqual((got_aid, got_rev, enabled, sv, src, got_pack), (aid, rev, False, 0, "", b""))

        # 2. Fail-closed rejections: unauthenticated, corrupted FBP1 magic, >5120B pack, invalid schema_version
        st_unauth, _, _, _ = s.req("GET", f"/api/v2/authoring/draft/{aid}/backdrop.aeds?revision={rev}")
        self.assertIn(st_unauth, (401, 403))

        bad_pack = bytearray(pack)
        bad_pack[0] ^= 0xFF
        st_bad, _, _, _ = s.req(
            "POST", "/api/v2/authoring/draft/backdrop.aeds",
            encode_backdrop_cmd(aid, rev, True, source_json, bytes(bad_pack)), auth,
        )
        self.assertEqual(st_bad, 400)

        st_big, _, _, _ = s.req(
            "POST", "/api/v2/authoring/draft/backdrop.aeds",
            encode_backdrop_cmd(aid, rev, True, source_json, b"\x00" * 5121), auth,
        )
        self.assertEqual(st_big, 400)

        st_sv, _, _, _ = s.req(
            "POST", "/api/v2/authoring/draft/backdrop.aeds",
            encode_backdrop_cmd(aid, rev, True, source_json, pack, schema_version=2), auth,
        )
        self.assertEqual(st_sv, 400)

        # 3. Save valid backdrop + verify idempotency replay
        cmd_id = uuid.uuid4().bytes
        cmd_frame = encode_backdrop_cmd(aid, rev, True, source_json, pack, command_id=cmd_id)
        st, _, _, raw_save = s.req("POST", "/api/v2/authoring/draft/backdrop.aeds", cmd_frame, auth)
        self.assertEqual(st, 200)
        _, rev2 = struct.unpack_from("<iq", decode_aeds(raw_save)[1], 0)
        self.assertEqual(rev2, rev + 1)

        st_rep, _, _, raw_rep = s.req("POST", "/api/v2/authoring/draft/backdrop.aeds", cmd_frame, auth)
        self.assertEqual(st_rep, 200)
        _, rev2_rep = struct.unpack_from("<iq", decode_aeds(raw_rep)[1], 0)
        self.assertEqual(rev2_rep, rev2)

        st, _, _, raw_get2 = s.req("GET", f"/api/v2/authoring/draft/{aid}/backdrop.aeds?revision={rev2}", b"", auth)
        self.assertEqual(st, 200)
        _, _, en2, sv2, src2, pack2 = decode_backdrop_state(raw_get2)
        self.assertTrue(en2)
        self.assertEqual(sv2, 1)
        self.assertEqual(json.loads(src2), json.loads(source_json))
        self.assertEqual(pack2, pack)

        # 4. Edit Markdown body and verify backdrop carries forward automatically to rev3
        edit_pay = struct.pack("<iq", aid, rev2) + uuid.uuid4().bytes + aeds_text("Backdrop E2E Updated") + aeds_text("Updated prose paragraph.")
        st, _, _, raw_edit = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(FRAME_DRAFT_COMMAND, edit_pay), auth)
        self.assertEqual(st, 200)
        _, rev3 = struct.unpack_from("<iq", decode_aeds(raw_edit)[1], 0)
        self.assertEqual(rev3, rev2 + 1)

        st, _, _, raw_get3 = s.req("GET", f"/api/v2/authoring/draft/{aid}/backdrop.aeds?revision={rev3}", b"", auth)
        self.assertEqual(st, 200)
        _, _, en3, _, _, pack3 = decode_backdrop_state(raw_get3)
        self.assertTrue(en3)
        self.assertEqual(pack3, pack)

        # 5. Publish and verify ARD6, ArticleList isolation, SSR SVG, rights.json v4, and CLI canonical verify
        pub_pay = struct.pack("<iq", aid, rev3) + uuid.uuid4().bytes + aeds_text("Backdrop E2E Updated") + aeds_text("Updated prose paragraph.")
        st, _, _, raw_pub = s.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(FRAME_DRAFT_COMMAND, pub_pay), auth)
        self.assertEqual(st, 200)
        _, rev4 = struct.unpack_from("<iq", decode_aeds(raw_pub)[1], 0)

        st, _, _, raw_det = s.req("GET", f"/api/binary/article/{aid}.aeds")
        self.assertEqual(st, 200)
        pub_id1, got_bd1 = decode_ard6_detail(raw_det)
        self.assertEqual(got_bd1, pack)

        st, _, _, raw_list = s.req("GET", "/api/v2/public/index.aeds")
        self.assertEqual(st, 200)
        self.assertNotIn(b"FBP1", raw_list, "Public article index/list must never carry backdrop packs")

        st, _, _, ssr_html = s.req("GET", f"/article/{aid}")
        self.assertEqual(st, 200)
        html_str = ssr_html.decode("utf-8")
        self.assertIn('class="article-backdrop"', html_str)
        self.assertIn('data-backdrop-tone="academic-blue"', html_str)
        self.assertIn('data-mobile-viewbox="920 40 620 420"', html_str)
        self.assertIn('vector-effect="non-scaling-stroke"', html_str)
        self.assertIn('d="M0 0 C160 200 320 300 480 400 M800 500 C1011.9 632.4 1304.9 815.5 1600 1000"', html_str)

        st, _, _, rights_raw = s.req("GET", f"/integrity/v2/article/{aid}/{pub_id1}/rights.json")
        self.assertEqual(st, 200)
        rights = json.loads(rights_raw)
        self.assertEqual(rights.get("canonicalVersion"), 4)
        self.assertEqual(rights.get("backdropSha384"), pack_sha)

        ver = s.cli_json("publication-canonical", "verify")
        self.assertTrue(ver.get("ok"), f"publication-canonical verify failed: {ver}")

        # 6. Clear backdrop on next draft revision, republish, and confirm old publication row stays frozen
        clear_cmd = encode_backdrop_cmd(aid, rev4, False, "", b"")
        st, _, _, raw_clr = s.req("POST", "/api/v2/authoring/draft/backdrop.aeds", clear_cmd, auth)
        self.assertEqual(st, 200)
        _, rev5 = struct.unpack_from("<iq", decode_aeds(raw_clr)[1], 0)

        pub2_pay = struct.pack("<iq", aid, rev5) + uuid.uuid4().bytes + aeds_text("Backdrop E2E Cleared") + aeds_text("No backdrop now.")
        st, _, _, _ = s.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(FRAME_DRAFT_COMMAND, pub2_pay), auth)
        self.assertEqual(st, 200)

        st, _, _, raw_det2 = s.req("GET", f"/api/binary/article/{aid}.aeds")
        self.assertEqual(st, 200)
        pub_id2, got_bd2 = decode_ard6_detail(raw_det2)
        self.assertEqual(got_bd2, b"")

        st, _, _, ssr_html2 = s.req("GET", f"/article/{aid}")
        self.assertEqual(st, 200)
        self.assertNotIn('class="article-backdrop"', ssr_html2.decode("utf-8"))

        st, _, _, rights2_raw = s.req("GET", f"/integrity/v2/article/{aid}/{pub_id2}/rights.json")
        self.assertEqual(st, 200)
        rights2 = json.loads(rights2_raw)
        self.assertEqual(rights2.get("canonicalVersion"), 4)
        self.assertIsNone(rights2.get("backdropSha384"))

        frozen_count = int(s.sql(
            f"SELECT count(*) FROM public.article_publication_backdrop b "
            f"JOIN public.article_publication_canonical c USING(publication_id) WHERE c.article_id = {aid}"
        ))
        self.assertEqual(frozen_count, 1, "Historical publication backdrop remains frozen while newer publication has none")

        ver2 = s.cli_json("publication-canonical", "verify")
        self.assertTrue(ver2.get("ok"), f"publication-canonical verify after clear failed: {ver2}")

    def test_02_scheduled_publication_freezes_backdrop(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        pack = make_fbp1_pack(tone=0, intensity=230, mobile_vb=(120, 80, 700, 460))
        pack_sha = hashlib.sha384(pack).hexdigest()
        source_json = json.dumps({
            "schema_version": 1,
            "tone": "neutral",
            "intensity": 0.9,
            "mobileViewBox": [120, 80, 700, 460],
            "tolerance": 0.45,
            "groups": [{
                "id": "g1",
                "label": "Group 1",
                "beamCount": 2,
                "frame": "screen",
                "opacityExpr": "1",
                "anchors": [{"x": 200, "y": 40}, {"x": 200, "y": 960}],
                "boundaries": [],
                "segments": [{"empty": False, "dx": "v * 35", "dy": "0"}],
            }],
        })

        save_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text("Scheduled Backdrop") + aeds_text("Scheduled body.")
        st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(FRAME_DRAFT_COMMAND, save_pay), auth)
        self.assertEqual(st, 200)
        aid, rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)

        st, _, _, raw_bd = s.req(
            "POST", "/api/v2/authoring/draft/backdrop.aeds",
            encode_backdrop_cmd(aid, rev, True, source_json, pack), auth,
        )
        self.assertEqual(st, 200)
        _, rev2 = struct.unpack_from("<iq", decode_aeds(raw_bd)[1], 0)

        due_ms = int((time.time() + 1.0) * 1000)
        sched_pay = struct.pack("<iq", aid, rev2) + uuid.uuid4().bytes + struct.pack("<q", due_ms)
        st, _, _, _ = s.req("POST", "/api/v2/authoring/schedule.aeds", encode_aeds(FRAME_SCHEDULE_COMMAND, sched_pay), auth)
        self.assertEqual(st, 200)

        deadline = time.monotonic() + 8.0
        det_raw = b""
        while time.monotonic() < deadline:
            st, _, _, det_raw = s.req("GET", f"/api/binary/article/{aid}.aeds")
            if st == 200:
                break
            time.sleep(0.1)
        else:
            self.fail("Scheduled article with backdrop did not publish in time")

        sched_pub_id, sched_bd = decode_ard6_detail(det_raw)
        self.assertEqual(sched_bd, pack)
        st, _, _, rights_raw = s.req("GET", f"/integrity/v2/article/{aid}/{sched_pub_id}/rights.json")
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(rights_raw).get("backdropSha384"), pack_sha)
        ver = s.cli_json("publication-canonical", "verify")
        self.assertTrue(ver.get("ok"), f"publication-canonical verify after schedule failed: {ver}")


if __name__ == "__main__":
    unittest.main()
