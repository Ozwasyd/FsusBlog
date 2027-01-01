"""Shared session-level E2E fixture with lazy idempotent domain prerequisites and isolated stack factory."""
from __future__ import annotations

import atexit
import contextlib
import hashlib
import json
import os
import pathlib
import shutil
import struct
import subprocess
import tempfile
import unittest
import uuid
from typing import Iterator

from tests.support.aeds_client import (
    aeds_text,
    decode_aeds,
    decode_passkey_login_begin,
    decode_passkey_register_begin,
    encode_aeds,
    make_tiny_png,
    solve_pow_challenge,
)
from tests.support.binaries import bin_path
from tests.support.http_client import cookie_header, http_req, parse_cookie_jar
from tests.support.pg_cluster import TempPgCluster, free_tcp_port
from tests.support.server_fixture import ServerFixture
from tests.support.webauthn import SoftPasskey

_TIER_RANK = {"fast": 0, "full": 1, "soak": 2, "all": 3}


def active_tier() -> str:
    raw = os.environ.get("FSUSBLOG_TEST_TIER", "fast").strip().lower()
    return raw if raw in _TIER_RANK else "fast"


def requires_tier(min_tier: str):
    cur = active_tier()
    return unittest.skipUnless(
        _TIER_RANK[cur] >= _TIER_RANK[min_tier],
        f"requires tier={min_tier} (current tier={cur})",
    )


class E2EStack:
    """Isolated PostgreSQL 18 + fsusblog-cli + fsusblog-server stack with lazy prerequisite setup."""

    def __init__(
        self,
        *,
        prefix: str = "fsusv3_e2e_",
        extra_env: dict[str, str] | None = None,
        pause_pdf: bool = False,
        enable_vault: bool = False,
        hostname: str = "127.0.0.1",
        bin_dir: pathlib.Path | None = None,
    ) -> None:
        self.pg = TempPgCluster(prefix=prefix, db_name="fsusblog_v3", auth_mode="scram")
        try:
            self._start(extra_env, pause_pdf, enable_vault, hostname, bin_dir)
        except BaseException:
            self.close()
            raise

    def _start(self, extra_env: dict[str, str] | None, pause_pdf: bool, enable_vault: bool,
               hostname: str, bin_dir: pathlib.Path | None) -> None:
        self.pg.start()
        assert self.pg.tmp_root is not None
        self.tmpdir = self.pg.tmp_root
        self.data_dir = self.tmpdir / "data"
        self.data_dir.mkdir(parents=True, exist_ok=True)
        binaries = bin_dir or bin_path("fsusblog-cli").parent
        self.cli_bin = binaries / "fsusblog-cli"
        self.server_bin = binaries / "fsusblog-server"

        self.env = self.pg.env.copy()
        self.env["FSUSBLOG_DB"] = self.pg.kv_conn_string()
        for line in subprocess.run(
            [str(self.cli_bin), "init-secrets"], env=self.env, check=True, capture_output=True, text=True
        ).stdout.strip().splitlines():
            k, v = line.split("=", 1)
            self.env[k] = v

        apply_out = self.pg.apply_schema(cli_bin=self.cli_bin)
        assert apply_out["applied"] is True and apply_out["tableCount"] == 195, f"Unexpected tableCount: {apply_out}"

        self.op_out = self.cli_json("operator", "lyuao")
        self.boot_out = self.cli_json("admin-identity", "bootstrap", "lyuao")

        self.signing_key_path = self.tmpdir / "signing_key.pkcs8"
        tr_en_out = self.cli_json("publication-transparency", "enable", "key-v1", "--key-out", str(self.signing_key_path))
        assert tr_en_out["registeredInDb"] is True and self.signing_key_path.exists()

        self.appearance_dir = self.tmpdir / "appearance"
        self.appearance_dir.mkdir(parents=True, exist_ok=True)
        theme_css = b":root { --fsus-accent: #1a56db; }\nbody { font-feature-settings: 'cv02'; }\n"
        (self.appearance_dir / "minimal.css").write_bytes(theme_css)
        self.theme_digest = hashlib.sha384(theme_css).hexdigest()

        self.checkpoints_dir = self.tmpdir / "checkpoints"
        self.checkpoints_dir.mkdir(parents=True, exist_ok=True)

        self.http_port = free_tcp_port()
        self.h2_port = self.http_port
        self.hostname = hostname
        self.origin = f"http://{hostname}:{self.http_port}"
        self.env.pop("FSUSBLOG_H2_LOOPBACK_PORT", None)
        self.env.pop("FSUSBLOG_H2_SHARED_LOOPBACK", None)
        self.env["FSUSBLOG_PUBLIC_ORIGIN"] = self.origin
        self.env["FSUSBLOG_DATA_DIR"] = str(self.data_dir.resolve())
        self.env["FSUSBLOG_ARTICLE_READ_PROOF"] = "1"
        self.traffic_regions_path = self.tmpdir / "traffic-regions.csv"
        self.traffic_regions_path.write_text(
            "127.0.0.0/8,CN-SH\n198.51.100.0/24,SG\n203.0.113.0/24,US\n2001:db8::/32,JP\n",
            encoding="utf-8",
        )
        self.env["FSUSBLOG_SITE_TRAFFIC"] = "1"
        self.env["FSUSBLOG_SITE_TRAFFIC_COLLECT"] = "1"
        self.env["FSUSBLOG_SITE_TRAFFIC_REGIONS"] = str(self.traffic_regions_path)
        self.env["FSUSBLOG_SITE_PERSISTENT_REFRESH"] = "1"
        self.env["FSUSBLOG_READER_REGISTRATION"] = "1"
        self.env["FSUSBLOG_PASSKEY_RP_ID"] = hostname
        self.env["FSUSBLOG_SITE_PAGES"] = "1"
        self.env["FSUSBLOG_SIGNING_KEY_ID"] = "key-v1"
        self.env["FSUSBLOG_SIGNING_KEY_PATH"] = str(self.signing_key_path)
        self.env["FSUSBLOG_INTEGRITY_KEYS_JSON"] = tr_en_out["integrityKeysJson"]
        self.env["FSUSBLOG_APPEARANCE_ROOT"] = str(self.appearance_dir)
        self.env["FSUSBLOG_CHECKPOINT_ARCHIVE_PATH"] = str(self.checkpoints_dir)
        self.env["FSUSBLOG_ANON_MIX_WINDOW_MS"] = "50"
        self.env["FSUSBLOG_ANON_MIX_MIN_BATCH"] = "1"
        self.env["FSUSBLOG_ARGON2_MEMORY_KIB"] = "8192"
        self.env["FSUSBLOG_ARGON2_TIME_COST"] = "1"

        self.background_vault_dir = self.tmpdir / "asynchronous-vault"
        if enable_vault:
            self.background_vault_dir.mkdir(parents=True, exist_ok=True)
            self.env["FSUSBLOG_VAULT_DIR"] = str(self.background_vault_dir.resolve())

        if pause_pdf:
            tool_root = self.tmpdir.resolve() / "test-pdf-tool"
            (tool_root / "bin").mkdir(parents=True)
            (tool_root / "fonts").mkdir()
            (tool_root / "fonts" / "NotoSansCJKsc-Regular.otf").touch()
            renderer = tool_root / "render.c"
            renderer.write_text(
                r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int argc, char **argv) {
#if defined(__linux__)
    const char *font_config = getenv("FONTCONFIG_FILE");
    if (argc != 2 || !font_config || strcmp(font_config, "/render/fonts.conf") != 0) return 4;
    if (!getenv("FSUSBLOG_PDF_TOOL_SHA256")) return 4;
#else
    if (argc != 5 || !argv[4][0]) return 4;
#endif
    if (!strstr(argv[1], "/data/pdf-render.py")) return 4;
    char b[4096];
    while (read(STDIN_FILENO, b, sizeof b) > 0) {}
    FILE *mark = fopen("entered", "w");
    if (!mark) return 2;
    fclose(mark);
    for (int i = 0; i < 350; ++i) {
        if (access("resume", F_OK) == 0) {
            puts("FSUS-PDF-1");
            puts("controlled-export-test-output");
            return 0;
        }
        usleep(20000);
    }
    return 3;
}
""",
                encoding="utf-8",
            )
            subprocess.run(["cc", str(renderer), "-o", str(tool_root / "bin" / "python3")], check=True)
            self.env["FSUSBLOG_PDF_TOOL_ROOT"] = str(tool_root)
            self.env["FSUSBLOG_PDF_TOOL_SHA256"] = "1" * 64

        if extra_env:
            self.env.update(extra_env)

        self.base_mut = {
            "Content-Type": "application/octet-stream",
            "Origin": self.origin,
            "Sec-Fetch-Site": "same-origin",
        }
        self.server = ServerFixture(self.env, port=self.http_port, server_bin=self.server_bin)
        self.server.start()

        # Lazy state caches so individual test modules can run standalone or together
        self.admin_key: SoftPasskey | None = None
        self.admin_jar: dict[str, str] = {}
        self.auth_hdrs: dict[str, str] = {}
        self.admin_handle: str = "lyuao"

        self.reader_key: SoftPasskey | None = None
        self.reader_jar: dict[str, str] = {}
        self.reader_mut: dict[str, str] = {}

        self.cat_id: int = 0
        self.tag_ids: list[int] = []
        self.art_id: int = 0
        self.art_title: str = "FsusBlogV3 纯标准库 C++23 模块化特殊化引擎"
        self.art_body: str = (
            "## 架构下探\n\n"
            + ("零外部依赖 C++23 模块引擎实测，融合 ARMv8 硬件加密、Block-Max WAND 检索与 PG18 二进制线协议。\n" * 8)
        )
        self.authored_summary: str = "An explicit snapshot summary, not part of the article body."
        self.art_rev: int = 0
        self.pub_id: int = 0
        self.art2_id: int = 0
        self.art2_title: str = "Block-Max WAND 与 PostgreSQL 18 批量查询实战"
        self.art2_body: str = "## 检索加速\n\n通过 64-doc 块剪枝与窗口函数消除 N+1 往返。\n"
        self.art2_rev: int = 0

        self.media_uuid: uuid.UUID | None = None
        self.media_uuid_bytes: bytes = b""
        self.media_list_raw: bytes = b""
        self.sensitive_dict_loaded: bool = False
        self.subscription_enrolled: bool = False

    def close(self) -> None:
        if getattr(self, "server", None) is not None:
            self.server.stop()
        if getattr(self, "pg", None) is not None:
            self.pg.stop()

    def cli_json(self, *args: str) -> dict:
        out = subprocess.run(
            [str(self.cli_bin), *args], env=self.env, check=True, capture_output=True, text=True
        ).stdout
        return json.loads(out)

    def sql(self, query: str) -> str:
        return self.pg.psql_scalar(query, as_superuser=False)

    def admin_sql(self, query: str) -> str:
        return self.pg.psql_scalar(query, as_superuser=True)

    def psql_cmd(self, *, as_superuser: bool = False) -> list[str]:
        return self.pg.psql_cmd(as_superuser=as_superuser)

    def req(
        self,
        method: str,
        path: str,
        body: bytes | None = None,
        headers: dict[str, str] | None = None,
        *,
        timeout: float = 10.0,
    ) -> tuple[int, dict[str, str], list[str], bytes]:
        if self.hostname != "127.0.0.1":
            headers = {"Host": f"{self.hostname}:{self.http_port}", **(headers or {})}
        return http_req(self.http_port, method, path, body=body, headers=headers, timeout=timeout)

    def ensure_admin(self) -> tuple[SoftPasskey, dict[str, str], dict[str, str]]:
        if self.admin_key is not None and self.auth_hdrs:
            return self.admin_key, self.admin_jar, self.auth_hdrs
        jar: dict[str, str] = {}
        key = SoftPasskey(self.hostname, self.origin)
        st, _, sc, raw = self.req(
            "POST", "/api/v2/identity/passkey/register/begin.aeds",
            encode_aeds(32768, aeds_text(self.boot_out["ticket"])), self.base_mut,
        )
        assert st == 200, f"PasskeyProvisionBegin failed: {st}"
        parse_cookie_jar(jar, sc)
        state_tok, rp_id, admin_uh, chall = decode_passkey_register_begin(raw)
        assert rp_id == self.hostname
        reg_frame = key.make_registration(state_tok, chall, admin_uh)
        st, _, sc, raw = self.req(
            "POST", "/api/v2/identity/passkey/register/complete.aeds",
            reg_frame, {**self.base_mut, "Cookie": cookie_header(jar)},
        )
        assert st == 200 and decode_aeds(raw)[0] == 240, f"PasskeyProvisionComplete failed: {st}"
        parse_cookie_jar(jar, sc)

        st, _, _, raw = self.req("POST", "/api/binary/auth/passkey/login/begin", b"", self.base_mut)
        assert st == 200
        l_state, l_rp, l_chall = decode_passkey_login_begin(raw)
        assert l_rp == self.hostname
        assert_frame = key.make_assertion(l_state, l_chall, discoverable=True)
        st, _, sc, raw = self.req("POST", "/api/binary/auth/passkey/login/complete", assert_frame, self.base_mut)
        assert st == 200 and decode_aeds(raw)[0] == 18, f"PasskeyLoginComplete failed: {st}"
        parse_cookie_jar(jar, sc)

        st, hdrs, _, raw = self.req("GET", "/api/v2/admin/identity/session.aeds", headers={"Cookie": cookie_header(jar)})
        assert st == 200 and decode_aeds(raw)[0] == 32830
        perm_sess = hdrs.get("x-fsus-admin-permission-session", "")
        assert len(perm_sess) == 96
        assert "'wasm-unsafe-eval'" in hdrs.get("content-security-policy", "")

        self.admin_key = key
        self.admin_jar = jar
        self.auth_hdrs = {
            **self.base_mut,
            "Cookie": cookie_header(jar),
            "X-Fsus-Admin-Permission-Session": perm_sess,
        }
        return self.admin_key, self.admin_jar, self.auth_hdrs

    def ensure_reader(self) -> tuple[SoftPasskey, dict[str, str], dict[str, str]]:
        if self.reader_key is not None and self.reader_mut:
            return self.reader_key, self.reader_jar, self.reader_mut
        jar: dict[str, str] = {}
        key = SoftPasskey(self.hostname, self.origin)
        empty_ok = encode_aeds(240, struct.pack("<I", 1))
        st, _, sc, raw = self.req(
            "POST", "/api/v2/identity/reader-registration/pow.aeds", empty_ok,
            {**self.base_mut, "X-Fsus-Pow-Client-Nonce": "0123456789abcdef0123456789abcdef"},
        )
        assert st == 200
        parse_cookie_jar(jar, sc)
        pow_hdr = solve_pow_challenge(raw)
        st, _, sc, raw = self.req(
            "POST", "/api/v2/identity/reader-registration/begin.aeds", empty_ok,
            {**self.base_mut, "Cookie": cookie_header(jar), "X-Fsus-Pow-Proof": pow_hdr},
        )
        assert st == 200, f"ReaderRegistrationBegin failed: {st}"
        r_state, _, r_uh, r_chall = decode_passkey_register_begin(raw)
        r_reg = key.make_registration(r_state, r_chall, r_uh)
        st, _, sc, raw = self.req(
            "POST", "/api/v2/identity/reader-registration/complete.aeds",
            r_reg, {**self.base_mut, "Cookie": cookie_header(jar)},
        )
        assert st == 200 and decode_aeds(raw)[0] == 240
        parse_cookie_jar(jar, sc)

        st, _, _, raw = self.req("POST", "/api/binary/auth/passkey/login/begin", b"", self.base_mut)
        assert st == 200
        rl_state, _, rl_chall = decode_passkey_login_begin(raw)
        rl_assert = key.make_assertion(rl_state, rl_chall, remember_me=True, discoverable=True)
        st, rhdrs, sc, _ = self.req("POST", "/api/binary/auth/passkey/login/complete", rl_assert, self.base_mut)
        assert st == 200 and rhdrs.get("x-fsus-site-refresh") == "persistent"
        jar.clear()
        parse_cookie_jar(jar, sc)

        self.reader_key = key
        self.reader_jar = jar
        self.reader_mut = {**self.base_mut, "Cookie": cookie_header(jar)}
        return self.reader_key, self.reader_jar, self.reader_mut

    def ensure_articles(self) -> tuple[int, int]:
        if self.art_id > 0 and self.art2_id > 0:
            return self.art_id, self.art2_id
        _, _, auth = self.ensure_admin()

        cat_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text("系统内核") + aeds_text("底层性能优化")
        st, _, _, raw = self.req("POST", "/api/v2/admin/identity/taxonomy/categories/create.aeds", encode_aeds(33058, cat_pay), auth)
        assert st == 200 and decode_aeds(raw)[0] == 33059
        self.cat_id = struct.unpack_from("<i", decode_aeds(raw)[1], 0)[0]

        self.tag_ids = []
        for tname in ("C++23", "WAND", "PostgreSQL18"):
            tag_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(tname) + aeds_text("desc")
            st, _, _, raw = self.req("POST", "/api/v2/admin/identity/taxonomy/tags/create.aeds", encode_aeds(33060, tag_pay), auth)
            assert st == 200 and decode_aeds(raw)[0] == 32945
            self.tag_ids.append(struct.unpack_from("<i", decode_aeds(raw)[1], 0)[0])

        save_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(self.art_title) + aeds_text(self.art_body)
        st, _, _, raw = self.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, save_pay), auth)
        assert st == 200
        self.art_id, cur_rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)

        tax_pay = (
            struct.pack("<iq", self.art_id, cur_rev)
            + uuid.uuid4().bytes
            + struct.pack("<ii", self.cat_id, len(self.tag_ids))
            + struct.pack(f"<{len(self.tag_ids)}i", *self.tag_ids)
        )
        st, _, _, raw = self.req("POST", "/api/v2/authoring/taxonomy/assign.aeds", encode_aeds(32791, tax_pay), auth)
        assert st == 200
        cur_rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)[1]

        summary_pay = struct.pack("<iq", self.art_id, cur_rev) + uuid.uuid4().bytes + aeds_text(self.authored_summary)
        st, _, _, raw = self.req("POST", "/api/v2/authoring/summary.aeds", encode_aeds(33016, summary_pay), auth)
        assert st == 200
        cur_rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)[1]

        pub_pay = struct.pack("<iq", self.art_id, cur_rev) + uuid.uuid4().bytes + aeds_text(self.art_title) + aeds_text(self.art_body)
        st, _, _, raw = self.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, pub_pay), auth)
        assert st == 200
        self.art_rev = int(self.sql(f"SELECT revision FROM public.article WHERE id = {self.art_id}"))
        self.pub_id = int(self.sql(f"SELECT publication_id FROM public.article_publication WHERE article_id = {self.art_id}"))

        save2 = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(self.art2_title) + aeds_text(self.art2_body)
        st, _, _, raw = self.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, save2), auth)
        assert st == 200
        self.art2_id, rev2 = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)
        tax2 = struct.pack("<iq", self.art2_id, rev2) + uuid.uuid4().bytes + struct.pack("<ii", self.cat_id, 1) + struct.pack("<i", self.tag_ids[0])
        st, _, _, raw = self.req("POST", "/api/v2/authoring/taxonomy/assign.aeds", encode_aeds(32791, tax2), auth)
        assert st == 200
        rev2 = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)[1]
        pub2 = struct.pack("<iq", self.art2_id, rev2) + uuid.uuid4().bytes + aeds_text(self.art2_title) + aeds_text(self.art2_body)
        st, _, _, raw = self.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, pub2), auth)
        assert st == 200
        self.art2_rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)[1]
        return self.art_id, self.art2_id

    def ensure_media_attached(self) -> uuid.UUID:
        if self.media_uuid is not None:
            return self.media_uuid
        _, admin_jar, auth = self.ensure_admin()
        self.ensure_articles()
        png_bytes = make_tiny_png()
        st, _, _, raw = self.req(
            "POST", "/api/v2/media/upload.aeds?name=cover.png", png_bytes,
            {
                "Content-Type": "image/png",
                "Origin": self.origin,
                "Sec-Fetch-Site": "same-origin",
                "Cookie": cookie_header(admin_jar),
                "X-Fsus-Client-Mutation-Id": str(uuid.uuid4()),
            },
        )
        assert st == 200 and decode_aeds(raw)[0] == 32795
        m_pay = decode_aeds(raw)[1]
        self.media_uuid_bytes = m_pay[9:25]
        self.media_uuid = uuid.UUID(bytes=self.media_uuid_bytes)
        self.media_list_raw = raw

        cur_rev = int(self.sql(f"SELECT revision FROM public.article WHERE id = {self.art_id}"))
        att_pay = struct.pack("<iq", self.art_id, cur_rev) + uuid.uuid4().bytes + self.media_uuid_bytes + b"\x01"
        st, _, _, raw = self.req("POST", "/api/v2/authoring/draft/media.aeds", encode_aeds(32871, att_pay), auth)
        assert st == 200 and decode_aeds(raw)[0] == 32770
        self.art_rev = int(self.sql(f"SELECT revision FROM public.article WHERE id = {self.art_id}"))
        return self.media_uuid

    def ensure_sensitive_dict(self) -> None:
        if self.sensitive_dict_loaded:
            return
        _, _, auth = self.ensure_admin()
        dict_body = encode_aeds(
            240,
            json.dumps({"id": "sens-v1", "kind": "sensitive", "name": "Sensitive", "content": "违禁词\nspamtoken"}).encode(),
        )
        st, _, _, raw = self.req("POST", "/api/binary/author/moderation/dictionaries/reload", dict_body, auth)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["reloaded"] is True
        self.sensitive_dict_loaded = True

    def ensure_subscription(self) -> bytes:
        sub_frame = encode_aeds(32890, aeds_text("reader@example.com") + struct.pack("<i", 2))
        if not self.subscription_enrolled:
            st, _, _, _ = self.req("POST", "/api/v2/subscription/enroll.aeds", sub_frame, self.base_mut)
            assert st == 200
            self.subscription_enrolled = True
        return sub_frame

    def restart_server(self, *, extra_env: dict[str, str] | None = None, pop_env: tuple[str, ...] = ()) -> None:
        self.server.stop()
        next_env = self.env.copy()
        for key in pop_env:
            next_env.pop(key, None)
        if extra_env:
            next_env.update(extra_env)
        self.server = ServerFixture(next_env, port=self.http_port, server_bin=self.server_bin)
        self.server.start()


_SHARED_STACK: E2EStack | None = None


def shared_stack() -> E2EStack:
    global _SHARED_STACK
    if _SHARED_STACK is None:
        _SHARED_STACK = E2EStack(prefix="fsusv3_e2e_shared_")
        atexit.register(_close_shared_stack)
    return _SHARED_STACK


def _close_shared_stack() -> None:
    global _SHARED_STACK
    if _SHARED_STACK is not None:
        _SHARED_STACK.close()
        _SHARED_STACK = None


@contextlib.contextmanager
def isolated_stack(
    *,
    prefix: str = "fsusv3_e2e_iso_",
    extra_env: dict[str, str] | None = None,
    pause_pdf: bool = False,
    enable_vault: bool = False,
    hostname: str = "127.0.0.1",
    bin_dir: pathlib.Path | None = None,
) -> Iterator[E2EStack]:
    stack = E2EStack(prefix=prefix, extra_env=extra_env, pause_pdf=pause_pdf, enable_vault=enable_vault,
                     hostname=hostname, bin_dir=bin_dir)
    try:
        yield stack
    finally:
        stack.close()
