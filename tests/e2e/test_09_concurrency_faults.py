"""E2E Domain 09 (tier=full): Concurrency, fault-injection, single-slot pool, Vault isolation & batch indexing."""
from __future__ import annotations

import concurrent.futures
import hashlib
import http.client
import io
import json
import secrets
import socket
import struct
import subprocess
import threading
import time
import unittest
import uuid
import zipfile

from tests.e2e.base import isolated_stack, requires_tier, shared_stack
from tests.support.aeds_client import aeds_text, decode_aeds, encode_aeds
from tests.support.webauthn import p256_mul, p256_verify_raw_hex


@requires_tier("full")
class ConcurrencyAndFaultInjectionE2ETest(unittest.TestCase):
    def test_01_author_text_posting_batch(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()

        tokens = [f"BatchWord{i:03d}" for i in range(150)]
        batch_body = "## Batch Heading\n\n汉😀 " + " ".join(tokens)
        batch_draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text("Posting batch fixture") + aeds_text(batch_body)
        st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, batch_draft), auth)
        self.assertEqual(st, 200)
        batch_id, batch_rev = struct.unpack_from("<iq", decode_aeds(raw)[1])

        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            if s.sql(f"SELECT revision FROM public.author_text_document WHERE article_id={batch_id}") == str(batch_rev):
                break
            time.sleep(0.2)
        else:
            self.fail("Background author-text worker did not commit the posting batch")

        rows = s.sql(
            "SELECT ordinal, convert_from(term,'UTF8'), start_u16, end_u16, start_u8, end_u8 "
            f"FROM public.author_text_posting WHERE article_id={batch_id} AND field=2 ORDER BY ordinal"
        ).splitlines()
        expected_rows = []
        for ordinal, term in enumerate(["Batch", "Heading", "汉", *tokens]):
            start = batch_body.index(term)
            end = start + len(term)
            expected_rows.append("|".join(map(str, (
                ordinal, term.lower(),
                len(batch_body[:start].encode("utf-16-le")) // 2,
                len(batch_body[:end].encode("utf-16-le")) // 2,
                len(batch_body[:start].encode("utf-8")),
                len(batch_body[:end].encode("utf-8")),
            ))))
        self.assertEqual(rows, expected_rows)

        headings = s.sql(
            "SELECT ordinal, convert_from(term,'UTF8'), segment FROM public.author_text_posting "
            f"WHERE article_id={batch_id} AND field=4 ORDER BY ordinal"
        ).splitlines()
        self.assertEqual(headings, ["0|batch|1", "1|heading|1"])

    def test_02_property_text_posting_batch(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()

        draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text("Property batch fixture") + aeds_text("Fixture")
        st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
        self.assertEqual(st, 200)
        property_article_id = struct.unpack_from("<i", decode_aeds(raw)[1])[0]
        definition = uuid.uuid4()
        owner = uuid.UUID(s.sql(f"SELECT owner_id FROM public.article WHERE id={property_article_id}"))
        big_terms = ["汉", *(f"PropTok{i:03d}" for i in range(150))]
        first_value = "汉😀 " + " ".join(big_terms[1:])
        s.sql(
            "BEGIN; "
            f"INSERT INTO public.property_schema VALUES ('{owner}',1) ON CONFLICT DO NOTHING; "
            f"INSERT INTO public.property_definition VALUES ('{owner}','{definition}','batch_fixture',1,repeat('0',64),'{{}}'); "
            f"INSERT INTO public.property_article VALUES ({property_article_id},'{owner}',1) ON CONFLICT DO NOTHING; "
            f"INSERT INTO public.property_value VALUES ({property_article_id},'{owner}','{definition}',"
            f"to_jsonb('{first_value}'::text),'{{}}'::integer[]); "
            "COMMIT;"
        )

        def verify_property_batch(terms: list[str]) -> None:
            expected_revision = int(s.sql(f"SELECT revision FROM public.property_article WHERE article_id={property_article_id}"))
            doc = f"article_id={property_article_id} AND definition_id='{definition}'"
            raw_value = s.sql(f"SELECT data::text FROM public.property_value WHERE {doc}")
            s.sql(
                "INSERT INTO public.author_text_rebuild_job "
                "(owner_id,profile,definition_id,owner_generation,schema_revision,definition_revision,available_at) "
                f"SELECT id,4,'{definition}',generation,1,1,clock_timestamp() FROM public.blog_user WHERE id='{owner}'"
            )
            expected_digest = hashlib.sha256(raw_value.encode()).hexdigest()
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                result = s.sql(
                    "SELECT definition_revision,value_revision,encode(source_digest,'hex') "
                    f"FROM public.author_text_property_document WHERE {doc}"
                )
                if result == f"1|{expected_revision}|{expected_digest}":
                    break
                time.sleep(0.2)
            else:
                self.fail("Background worker did not commit expected property revision and digest")
            rows = s.sql(
                "SELECT ordinal, convert_from(term,'UTF8'), start_u16, end_u16, start_u8, end_u8 "
                f"FROM public.author_text_property_posting WHERE {doc} ORDER BY ordinal"
            ).splitlines()
            expected = []
            for ordinal, term in enumerate(terms):
                start = raw_value.index(term)
                end = start + len(term)
                expected.append("|".join(map(str, (
                    ordinal, term.lower(),
                    len(raw_value[:start].encode("utf-16-le")) // 2,
                    len(raw_value[:end].encode("utf-16-le")) // 2,
                    len(raw_value[:start].encode("utf-8")),
                    len(raw_value[:end].encode("utf-8")),
                ))))
            self.assertEqual(rows, expected)

        verify_property_batch(big_terms)
        s.sql(
            "BEGIN; "
            f"UPDATE public.property_value SET data=to_jsonb('CleanOnly'::text) WHERE article_id={property_article_id} AND definition_id='{definition}'; "
            f"UPDATE public.property_article SET revision=revision+1 WHERE article_id={property_article_id}; COMMIT;"
        )
        verify_property_batch(["CleanOnly"])

    def test_03_shared_h1_h2_bulk_export_queue_and_reset(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        s.ensure_articles()

        path = "/api/binary/author/content/export"
        psql = s.psql_cmd(as_superuser=True) + ["-X", "-qAt", "-v", "ON_ERROR_STOP=1"]
        curl_headers = [arg for item in auth.items() for arg in ("-H", f"{item[0]}: {item[1]}")]

        def request(http2: bool = False, timeout: float = 8) -> tuple[int, bytes, bytes]:
            port = s.h2_port if http2 else s.http_port
            result = subprocess.run(
                ["curl", "--http2-prior-knowledge" if http2 else "--http1.1",
                 "--silent", "--show-error", "--noproxy", "*", "--max-time", str(timeout),
                 "--dump-header", "-", "--write-out", "%{http_code}", *curl_headers,
                 f"http://127.0.0.1:{port}{path}"],
                capture_output=True, check=True, timeout=timeout + 1,
            )
            headers, body = result.stdout[:-3].split(b"\r\n\r\n", 1)
            return int(result.stdout[-3:]), headers.lower(), body

        def h2_frame(kind: int, flags: int, stream: int, payload: bytes = b"") -> bytes:
            return len(payload).to_bytes(3, "big") + bytes((kind, flags)) + struct.pack("!I", stream) + payload

        def hpack_string(value: str) -> bytes:
            raw = value.encode("ascii")
            n = len(raw)
            if n < 127:
                return bytes((n,)) + raw
            prefix = bytearray((127,))
            n -= 127
            while n >= 128:
                prefix.append((n & 127) | 128)
                n >>= 7
            prefix.append(n)
            return bytes(prefix) + raw

        def read_exact(peer: socket.socket, size: int) -> bytes:
            out = bytearray()
            while len(out) < size:
                chunk = peer.recv(size - len(out))
                self.assertTrue(chunk, "HTTP/2 peer closed before PING acknowledgement")
                out.extend(chunk)
            return bytes(out)

        fields = [(":method", "GET"), (":scheme", "http"), (":authority", f"127.0.0.1:{s.h2_port}"), (":path", path)]
        fields += [(k.lower(), v) for k, v in auth.items()]
        block = b"".join(b"\x00" + hpack_string(k) + hpack_string(v) for k, v in fields)
        raw_headers = "".join(f"{k}: {v}\r\n" for k, v in auth.items())
        raw_request = f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{s.http_port}\r\n{raw_headers}\r\n".encode()

        with (
            subprocess.Popen(psql, env=s.pg.env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as blocker,
            socket.create_connection(("127.0.0.1", s.http_port), timeout=3) as reset_h1,
            socket.create_connection(("127.0.0.1", s.http_port), timeout=3) as fin_h1,
        ):
            assert blocker.stdin is not None and blocker.stdout is not None
            blocker.stdin.write("BEGIN; SET LOCAL lock_timeout='3s'; LOCK TABLE public.article IN ACCESS EXCLUSIVE MODE;\n\\echo bulk-lock-ready\n")
            blocker.stdin.flush()
            self.assertEqual(blocker.stdout.readline().strip(), "bulk-lock-ready")
            with concurrent.futures.ThreadPoolExecutor(max_workers=9) as callers:
                active = [callers.submit(request, v) for v in (False, True, False)]
                try:
                    observer = (
                        "SELECT count(*) FROM pg_stat_activity WHERE usename='fsus_app' "
                        "AND wait_event_type='Lock' AND query LIKE 'SELECT a.id, a.title, a.body, a.published_revision%'"
                    )
                    deadline = time.monotonic() + 3
                    while time.monotonic() < deadline:
                        if int(s.admin_sql(observer)) == 3:
                            break
                        time.sleep(0.025)
                    else:
                        self.fail("Three mixed-protocol exports did not reach the shared workers")
                    with socket.create_connection(("127.0.0.1", s.h2_port), timeout=2) as queued_h2:
                        queued_h2.sendall(b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" + h2_frame(4, 0, 0) + h2_frame(1, 5, 1, block))
                        reset_h1.sendall(raw_request)
                        fin_h1.sendall(raw_request)
                        fin_h1.shutdown(socket.SHUT_WR)
                        waiting = [callers.submit(request, bool(i % 2)) for i in range(3)]
                        time.sleep(0.35)
                        for protocol in (False, True):
                            status, headers, _ = request(protocol, timeout=2)
                            self.assertEqual(status, 503)
                            self.assertIn(b"retry-after: 1", headers)
                        ping = b"reset-ok"
                        queued_h2.sendall(h2_frame(3, 0, 1, struct.pack("!I", 8)) + h2_frame(6, 0, 0, ping))
                        for _ in range(8):
                            head = read_exact(queued_h2, 9)
                            payload = read_exact(queued_h2, int.from_bytes(head[:3], "big"))
                            self.assertEqual(int.from_bytes(head[5:], "big"), 0)
                            if head[3:5] == b"\x06\x01" and payload == ping:
                                break
                        else:
                            self.fail("No PING ACK after cancelling queued export")
                        replacement = callers.submit(request, False)
                        waiting.append(replacement)
                        time.sleep(0.15)
                        self.assertFalse(replacement.done())
                        status, headers, _ = request(True, timeout=2)
                        self.assertEqual(status, 503)
                        self.assertIn(b"retry-after: 1", headers)
                    reset_h1.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                    reset_h1.close()
                    time.sleep(0.15)
                    replacement = callers.submit(request, True)
                    waiting.append(replacement)
                    time.sleep(0.15)
                    self.assertFalse(replacement.done())
                    status, headers, _ = request(False, timeout=2)
                    self.assertEqual(status, 503)
                    self.assertIn(b"retry-after: 1", headers)
                    self.assertEqual(int(s.admin_sql(observer)), 3)
                finally:
                    blocker.stdin.write("ROLLBACK;\n\\q\n")
                    blocker.stdin.flush()
                    self.assertEqual(blocker.wait(timeout=5), 0)
                half_closed = http.client.HTTPResponse(fin_h1)
                half_closed.begin()
                self.assertEqual(half_closed.status, 200)
                self.assertEqual(half_closed.getheader("Connection"), "close")
                with zipfile.ZipFile(io.BytesIO(half_closed.read())) as archive:
                    self.assertIn("manifest.json", archive.namelist())
                    self.assertIsNone(archive.testzip())
                for pending in active + waiting:
                    status, _, data = pending.result(timeout=5)
                    self.assertEqual(status, 200)
                    with zipfile.ZipFile(io.BytesIO(data)) as archive:
                        self.assertIn("manifest.json", archive.namelist())
                        self.assertIsNone(archive.testzip())
        for protocol in (False, True):
            self.assertEqual(request(protocol)[0], 200)

    def test_04_concurrent_publish_transparency_head_and_rollback(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()

        def head() -> dict:
            status, _, _, payload = s.req("GET", "/integrity/v2/log/head.json")
            self.assertEqual(status, 200)
            return json.loads(payload)

        before = head()
        n = 8
        tasks = []
        for i in range(n):
            title = aeds_text(f"Head contention fixture {i}")
            body = aeds_text("# Distinct drafts\n\nParallel transparency chain test.")
            draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + title + body
            st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
            self.assertEqual(st, 200)
            article, rev = struct.unpack_from("<iq", decode_aeds(raw)[1])
            idem = uuid.uuid4().bytes
            publish = struct.pack("<iq", article, rev) + idem + title + body
            tasks.append((article, encode_aeds(32771, publish)))
            if i == 0:
                stale = struct.pack("<iq", article, rev + 1) + idem + title + body
                st, _, _, _ = s.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, stale), auth)
                self.assertEqual(st, 409)
                self.assertEqual(head(), before)

        barrier = threading.Barrier(n, timeout=5)

        def publish(task: tuple[int, bytes]) -> tuple[float, float]:
            article, payload = task
            barrier.wait()
            start = time.perf_counter()
            st, _, _, _ = s.req("POST", "/api/v2/authoring/publish.aeds", payload, auth)
            end = time.perf_counter()
            self.assertEqual(st, 200, f"Concurrent publish {article} failed")
            return (start, end)

        with concurrent.futures.ThreadPoolExecutor(max_workers=n) as workers:
            sample = list(workers.map(publish, tasks))
        self.assertLess(max(st for st, _ in sample), min(en for _, en in sample))

        after = head()
        self.assertEqual(after["seq"], before["seq"] + n)
        rows = s.sql(
            "SELECT concat_ws('|', t.seq, p.article_id, encode(t.prev_sha256,'hex'), "
            "encode(t.receipt_sha256,'hex'), encode(t.entry_sha256,'hex')) "
            "FROM public.article_publication_transparency t JOIN public.article_publication p ON p.publication_id=t.publication_id "
            f"WHERE t.seq > {int(before['seq'])} ORDER BY t.seq"
        ).splitlines()
        self.assertEqual(len(rows), n)
        prev = before["entrySha256"]
        actual = set()
        for index, row in enumerate(rows, 1):
            seq, article, old, receipt, entry = row.split("|")
            self.assertEqual(int(seq), before["seq"] + index)
            self.assertEqual(old, prev)
            self.assertEqual(entry, hashlib.sha256(b"fsusblog:transparency-entry:v2" + bytes.fromhex(old + receipt)).hexdigest())
            actual.add(int(article))
            prev = entry
        self.assertEqual(actual, {article for article, _ in tasks})
        self.assertEqual(prev, after["entrySha256"])

        for article, payload in tasks:
            st, _, _, raw = s.req("GET", f"/api/binary/article/{article}.aeds")
            self.assertEqual(st, 200)
            self.assertTrue(raw)
            st, _, _, _ = s.req("POST", "/api/v2/authoring/publish.aeds", payload, auth)
            self.assertEqual(st, 200)
        self.assertEqual(head(), after)

        # A failed head write rolls back the new revision, projection, and idempotency receipt.
        draft = (struct.pack("<iq", 0, 0) + uuid.uuid4().bytes
                 + aeds_text("Head write rollback draft") + aeds_text("Earlier draft text."))
        st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
        self.assertEqual(st, 200)
        article, rev = struct.unpack_from("<iq", decode_aeds(raw)[1])
        title = "Head write rollback fixture | 汉字"
        body = "## Published Markdown\n\n" + "Long submitted body with café | 汉字.\n" * 4096
        command = uuid.uuid4()
        text = aeds_text(title) + aeds_text(body)
        payload = encode_aeds(32771, struct.pack("<iq", article, rev) + command.bytes + text)
        constraint = "e2e_reject_transparency_head"
        s.admin_sql(f"ALTER TABLE public.publication_transparency_head ADD CONSTRAINT {constraint} CHECK (seq != {int(after['seq']) + 1})")
        try:
            st, _, _, _ = s.req("POST", "/api/v2/authoring/publish.aeds", payload, auth)
            self.assertEqual(st, 500)
            self.assertEqual(head(), after)
            self.assertEqual(s.sql(f"SELECT count(*) FROM public.article_publication WHERE article_id={article}"), "0")
            self.assertEqual(s.sql(f"SELECT count(*) FROM public.article_publication_transparency WHERE seq > {int(after['seq'])}"), "0")
            self.assertEqual(s.sql(f"""
                SELECT (SELECT revision FROM public.article WHERE id={article}),
                       (SELECT count(*) FROM public.article_revision WHERE article_id={article} AND revision={rev + 1}),
                       (SELECT count(*) FROM public.article_command WHERE command_id='{command}')
            """), f"{rev}|0|0")
        finally:
            s.admin_sql(f"ALTER TABLE public.publication_transparency_head DROP CONSTRAINT IF EXISTS {constraint}")
        st, _, _, published = s.req("POST", "/api/v2/authoring/publish.aeds", payload, auth)
        self.assertEqual(st, 200)
        self.assertEqual(decode_aeds(published), (32770, struct.pack("<iq", article, rev + 1) + text + b"\x01"))
        fingerprint = hashlib.sha256(f"publish|{article}|{rev}|{title}|{body}".encode("utf-8")).hexdigest()
        self.assertEqual(s.sql(f"""
            SELECT encode(sha256(convert_to(r.title, 'UTF8')), 'hex'),
                   encode(sha256(convert_to(r.body, 'UTF8')), 'hex'),
                   encode(c.fingerprint, 'hex')
            FROM public.article a
            JOIN public.article_revision r ON r.article_id=a.id AND r.revision=a.revision
            JOIN public.article_command c ON c.article_id=r.article_id AND c.revision=r.revision
            WHERE a.id={article} AND r.revision={rev + 1} AND c.command_id='{command}'
              AND a.published_revision=r.revision AND c.published
              AND a.title=r.title AND c.title=r.title AND a.body=r.body AND c.body=r.body
        """), f"{hashlib.sha256(title.encode()).hexdigest()}|{hashlib.sha256(body.encode()).hexdigest()}|{fingerprint}")
        committed = head()
        self.assertEqual(committed["seq"], after["seq"] + 1)
        st, _, _, replay = s.req("POST", "/api/v2/authoring/publish.aeds", payload, auth)
        self.assertEqual((st, replay), (200, published))
        self.assertEqual(head(), committed)

    def test_05_scheduled_head_batch_and_manual_interleave(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()

        def head() -> dict:
            st, _, _, data = s.req("GET", "/integrity/v2/log/head.json")
            self.assertEqual(st, 200)
            return json.loads(data)

        prior = head()
        s.admin_sql("""
            DROP TRIGGER IF EXISTS e2e_track_head ON public.publication_transparency_head;
            DROP FUNCTION IF EXISTS public.e2e_track_head();
            DROP TABLE IF EXISTS public.e2e_head_writes;
            CREATE TABLE public.e2e_head_writes (tx bigint NOT NULL, seq bigint NOT NULL);
            CREATE FUNCTION public.e2e_track_head() RETURNS trigger LANGUAGE plpgsql SECURITY DEFINER
            SET search_path = pg_catalog, public AS $$
            BEGIN
                INSERT INTO public.e2e_head_writes VALUES (txid_current(), NEW.seq);
                RETURN NEW;
            END
            $$;
            CREATE TRIGGER e2e_track_head AFTER UPDATE ON public.publication_transparency_head
            FOR EACH ROW EXECUTE FUNCTION public.e2e_track_head()
        """)
        try:
            ids, plans = [], []
            for i in range(5):
                title, body = aeds_text(f"Scheduled batch fixture {i}"), aeds_text("Batch transparency fixture")
                draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + title + body
                st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
                self.assertEqual(st, 200)
                aid, rev = struct.unpack_from("<iq", decode_aeds(raw)[1])
                due = int(time.time() * 1000) + 90_000
                plan = encode_aeds(32826, struct.pack("<iq", aid, rev) + uuid.uuid4().bytes + struct.pack("<q", due))
                st, _, _, raw = s.req("POST", "/api/v2/authoring/schedule.aeds", plan, auth)
                self.assertEqual((st, decode_aeds(raw)[0]), (200, 32825))
                ids.append(aid)
                plans.append(plan)

            selection = ",".join(map(str, ids))
            self.assertEqual(head(), prior)
            self.assertEqual(s.sql(f"SELECT count(*) FROM public.article_schedule WHERE article_id IN ({selection})"), "5")

            s.admin_sql(f"""
                DROP SEQUENCE IF EXISTS public.e2e_batch_failure_seen;
                CREATE SEQUENCE public.e2e_batch_failure_seen;
                CREATE OR REPLACE FUNCTION public.e2e_reject_batch_head() RETURNS trigger LANGUAGE plpgsql SECURITY DEFINER
                SET search_path = pg_catalog, public AS $$
                BEGIN
                    IF NEW.seq = {int(prior['seq']) + 5} THEN
                        PERFORM nextval('public.e2e_batch_failure_seen');
                        RAISE EXCEPTION 'scheduled head rollback fixture';
                    END IF;
                    RETURN NEW;
                END
                $$;
                CREATE TRIGGER e2e_reject_batch_head BEFORE UPDATE ON public.publication_transparency_head
                FOR EACH ROW EXECUTE FUNCTION public.e2e_reject_batch_head()
            """)
            try:
                s.admin_sql(f"UPDATE public.article_schedule SET due_at=pg_catalog.clock_timestamp() WHERE article_id IN ({selection})")
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    if s.admin_sql("SELECT is_called FROM public.e2e_batch_failure_seen") == "t":
                        break
                    time.sleep(0.06)
                else:
                    self.fail("scheduled publication did not exercise last head failure")
                self.assertEqual(head(), prior)
                self.assertEqual(s.sql(f"SELECT count(*) FROM public.article_publication WHERE article_id IN ({selection})"), "0")
                self.assertEqual(s.sql(f"SELECT count(*) FROM public.article_schedule WHERE article_id IN ({selection})"), "5")
                self.assertEqual(s.admin_sql("SELECT count(*) FROM public.e2e_head_writes"), "0")
            finally:
                s.admin_sql("DROP TRIGGER IF EXISTS e2e_reject_batch_head ON public.publication_transparency_head")

            start = time.monotonic()
            end_head = prior
            while time.monotonic() - start < 10:
                end_head = head()
                if end_head["seq"] == prior["seq"] + 5:
                    break
                self.assertEqual(end_head, prior, "intermediate head visible before commit")
                time.sleep(0.06)
            else:
                self.fail("scheduled batch did not append five entries")

            audits = s.admin_sql("SELECT concat_ws('|', tx, seq) FROM public.e2e_head_writes ORDER BY seq").splitlines()
            writes = [tuple(map(int, v.split("|"))) for v in audits]
            self.assertEqual(len({tx for tx, _ in writes}), 1)
            self.assertEqual(len(writes), 1)
            self.assertEqual(writes[-1][1], end_head["seq"])

            key = s.signing_key_path.read_bytes()
            if len(key) != 32:
                pos = key.index(b"\x02\x01\x01\x04\x20") + 5
                key = key[pos : pos + 32]
            public = p256_mul(int.from_bytes(key, "big"))

            rows = s.sql(
                "SELECT concat_ws('|', t.seq, c.article_id, t.publication_id, c.revision, c.publication_no, f.origin, "
                "encode(c.content_sha256,'hex'), encode(c.policy_sha256,'hex'), encode(f.signature,'hex'), "
                "encode(t.prev_sha256,'hex'), encode(t.receipt_sha256,'hex'), encode(t.entry_sha256,'hex')) "
                "FROM public.article_publication_transparency t JOIN public.article_publication_proof f USING(publication_id) "
                "JOIN public.article_publication_canonical c USING(publication_id) "
                f"WHERE t.seq > {int(prior['seq'])} ORDER BY t.seq"
            ).splitlines()
            self.assertEqual(len(rows), 5)
            previous = prior["entrySha256"]
            found = set()
            for i, line in enumerate(rows, 1):
                seq, aid, pid, rev, count, origin, content, policy, sig, prev, receipt, entry = line.split("|")
                self.assertEqual(int(seq), prior["seq"] + i)
                self.assertEqual(prev, previous)
                payload = f"fsusblog:publication-proof:v2|{origin}|{aid}|{pid}|{rev}|{count}|{content}|{policy}"
                self.assertEqual(hashlib.sha256(payload.encode()).hexdigest(), receipt)
                self.assertTrue(p256_verify_raw_hex(public, payload.encode(), sig))
                self.assertEqual(hashlib.sha256(b"fsusblog:transparency-entry:v2" + bytes.fromhex(prev + receipt)).hexdigest(), entry)
                previous = entry
                found.add(int(aid))
            self.assertEqual(found, set(ids))
            self.assertEqual(previous, end_head["entrySha256"])
            self.assertTrue(p256_verify_raw_hex(public, f"fsusblog:transparency-head:v2|{end_head['origin']}|{end_head['seq']}|{previous}".encode(), end_head["signatureHex"]))

            for aid, plan in zip(ids, plans):
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    if s.req("GET", f"/api/binary/article/{aid}.aeds")[0] == 200:
                        break
                    time.sleep(0.06)
                else:
                    self.fail("scheduled article not publicly visible")
                st, _, _, _ = s.req("POST", "/api/v2/authoring/schedule.aeds", plan, auth)
                self.assertEqual(st, 200)
                self.assertEqual(head(), end_head)
            self.assertEqual(s.sql(f"SELECT count(*) FROM public.article_schedule WHERE article_id IN ({selection})"), "0")
        finally:
            s.admin_sql("""
                DROP TRIGGER IF EXISTS e2e_track_head ON public.publication_transparency_head;
                DROP FUNCTION IF EXISTS public.e2e_track_head();
                DROP TABLE IF EXISTS public.e2e_head_writes;
                DROP FUNCTION IF EXISTS public.e2e_reject_batch_head();
                DROP SEQUENCE IF EXISTS public.e2e_batch_failure_seen;
            """)

        # Scheduled/manual cross-transaction interleaving (both before and after head lock)
        psql = s.psql_cmd(as_superuser=True) + ["-v", "ON_ERROR_STOP=1", "-XqAt"]
        for before_head in (True, False):
            def make_draft(idx: int) -> tuple[int, bytes, bytes]:
                title, body = aeds_text(f"Cross-tx {before_head} {idx}"), aeds_text("Serialized head fixture")
                draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + title + body
                st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
                self.assertEqual(st, 200)
                aid, rev = struct.unpack_from("<iq", decode_aeds(raw)[1])
                cmd = struct.pack("<iq", aid, rev) + uuid.uuid4().bytes
                return aid, cmd, encode_aeds(32771, cmd + title + body)

            prev_h = head()
            drafts = [make_draft(i) for i in range(6)]
            for _, cmd, _ in drafts[:5]:
                plan = encode_aeds(32826, cmd + struct.pack("<q", int(time.time() * 1000) + 90_000))
                self.assertEqual(s.req("POST", "/api/v2/authoring/schedule.aeds", plan, auth)[0], 200)
            id_csv = ",".join(str(t[0]) for t in drafts[:5])
            table, operation, condition = (
                ("article_schedule", "DELETE", f"OLD.article_id IN ({id_csv})")
                if before_head else
                ("publication_transparency_head", "UPDATE", f"NEW.seq = {int(prev_h['seq']) + 5}")
            )
            old_or_new = "OLD" if before_head else "NEW"
            s.admin_sql(f"""
                CREATE OR REPLACE FUNCTION public.e2e_pause_batch_head() RETURNS trigger LANGUAGE plpgsql SECURITY DEFINER
                SET search_path = pg_catalog, public AS $$
                BEGIN
                    IF {condition} THEN
                        PERFORM pg_advisory_xact_lock(741951, 2);
                    END IF;
                    RETURN {old_or_new};
                END
                $$;
                CREATE TRIGGER e2e_pause_batch_head BEFORE {operation} ON public.{table}
                FOR EACH ROW EXECUTE FUNCTION public.e2e_pause_batch_head()
            """)

            def wait_sql(query: str, timeout: float, reason: str) -> None:
                until = time.monotonic() + timeout
                while time.monotonic() < until:
                    if s.admin_sql(query) == "t":
                        return
                    time.sleep(0.04)
                self.fail(reason)

            try:
                with subprocess.Popen(psql, env=s.pg.env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as gate:
                    assert gate.stdin is not None and gate.stdout is not None
                    gate.stdin.write("SELECT pg_advisory_lock(741951,2);\n\\echo held-batch-head-gate\n")
                    gate.stdin.flush()
                    gate_ready = gate.stdout.readline().strip() or gate.stdout.readline().strip()
                    self.assertEqual(gate_ready, "held-batch-head-gate")
                    try:
                        s.admin_sql(f"UPDATE public.article_schedule SET due_at=pg_catalog.clock_timestamp() WHERE article_id IN ({id_csv})")
                        wait_sql("SELECT EXISTS(SELECT FROM pg_locks WHERE locktype='advisory' AND classid=741951 AND objid=2 AND NOT granted)", 8, "background batch did not reach test gate")
                        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as workers:
                            manual = workers.submit(s.req, "POST", "/api/v2/authoring/publish.aeds", drafts[5][2], auth)
                            try:
                                if before_head:
                                    self.assertEqual(manual.result(timeout=5)[0], 200)
                                    self.assertEqual(head()["seq"], prev_h["seq"] + 1)
                                    self.assertEqual(s.sql(f"SELECT count(*) FROM public.article_publication WHERE article_id IN ({id_csv})"), "0")
                                else:
                                    wait_sql(
                                        "SELECT EXISTS(SELECT FROM pg_stat_activity WHERE usename='fsus_app' AND wait_event_type='Lock' "
                                        "AND query LIKE 'SELECT seq, entry_sha256 FROM public.publication_transparency_head%FOR UPDATE')",
                                        4, "manual publication did not wait on same head",
                                    )
                                    self.assertFalse(manual.done())
                                    self.assertEqual(head(), prev_h)
                            finally:
                                gate.stdin.write("SELECT pg_advisory_unlock(741951,2);\n\\q\n")
                                gate.stdin.flush()
                            self.assertEqual(manual.result(timeout=8)[0], 200)
                    finally:
                        if gate.poll() is None:
                            gate.stdin.close()
                        gate.wait(timeout=5)
            finally:
                s.admin_sql(f"DROP TRIGGER IF EXISTS e2e_pause_batch_head ON public.{table}; DROP FUNCTION IF EXISTS public.e2e_pause_batch_head();")

            wait_sql(f"SELECT EXISTS(SELECT FROM public.publication_transparency_head WHERE seq = {int(prev_h['seq']) + 6})", 5, "interleaved chain did not reach 6 entries")
            after_h = head()
            rows = s.sql(
                "SELECT p.article_id, encode(t.prev_sha256, 'hex'), encode(t.receipt_sha256, 'hex'), encode(t.entry_sha256, 'hex') "
                "FROM public.article_publication_transparency t JOIN public.article_publication p USING(publication_id) "
                f"WHERE t.seq > {int(prev_h['seq'])} ORDER BY t.seq"
            ).splitlines()
            order = []
            prev_sha = prev_h["entrySha256"]
            for row in rows:
                aid, pred, receipt, entry = row.split("|")
                self.assertEqual(pred, prev_sha)
                self.assertEqual(hashlib.sha256(b"fsusblog:transparency-entry:v2" + bytes.fromhex(pred + receipt)).hexdigest(), entry)
                prev_sha = entry
                order.append(int(aid))
            self.assertEqual(len(order), 6)
            self.assertEqual(prev_sha, after_h["entrySha256"])
            scheduled, manual_id = (order[1:], order[0]) if before_head else (order[:5], order[-1])
            self.assertEqual(set(scheduled), {v[0] for v in drafts[:5]})
            self.assertEqual(manual_id, drafts[5][0])

    def test_06_single_pg_slot_media_contention_and_admin_mutations(self) -> None:
        # Runs in a dedicated isolated FSUSBLOG_DB_POOL_SIZE=1 stack so it never contaminates the main E2E server
        with isolated_stack(prefix="fsusv3_slot1_", extra_env={"FSUSBLOG_DB_POOL_SIZE": "1"}) as s:
            _, _, auth = s.ensure_admin()
            s.ensure_articles()

            path = "/api/v2/media/list.aeds"
            st, _, _, expected_body = s.req("GET", path, headers=auth)
            self.assertEqual(st, 200)

            psql = s.psql_cmd(as_superuser=True) + ["-X", "-qAt", "-v", "ON_ERROR_STOP=1"]
            with subprocess.Popen(psql, env=s.pg.env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as blocker:
                assert blocker.stdin is not None and blocker.stdout is not None
                blocker.stdin.write("BEGIN; SET LOCAL lock_timeout='3s'; LOCK TABLE public.private_media IN ACCESS EXCLUSIVE MODE;\n\\echo fixture-lock-ready\n")
                blocker.stdin.flush()
                self.assertEqual(blocker.stdout.readline().strip(), "fixture-lock-ready")
                with concurrent.futures.ThreadPoolExecutor(max_workers=2) as callers:
                    first = callers.submit(s.req, "GET", path, headers=auth)
                    try:
                        observer = (
                            "SELECT EXISTS (SELECT 1 FROM pg_stat_activity "
                            "WHERE usename='fsus_app' AND wait_event_type='Lock' "
                            "AND query LIKE '%FROM public.private_media WHERE owner_id%')"
                        )
                        stop = time.monotonic() + 3
                        while time.monotonic() < stop:
                            if s.admin_sql(observer) == "t":
                                break
                            time.sleep(0.025)
                        else:
                            self.fail("First authenticated media query never pinned the only pool slot")
                        second = callers.submit(s.req, "GET", path, headers=auth)
                        rss, _, _, _ = s.req("GET", "/feed/rss.xml")
                        self.assertEqual(rss, 200)
                        self.assertFalse(first.done())
                        status, headers, _, body = second.result(timeout=5)
                        self.assertEqual(status, 503)
                        self.assertTrue(headers.get("retry-after"))
                        self.assertGreater(decode_aeds(body)[0], 0)
                        self.assertFalse(first.done())
                    finally:
                        blocker.stdin.write("ROLLBACK;\n\\q\n")
                        blocker.stdin.flush()
                        self.assertEqual(blocker.wait(timeout=5), 0)
                    self.assertEqual(first.result(timeout=5)[3], expected_body)
            st, _, _, body = s.req("GET", path, headers=auth)
            self.assertEqual(st, 200)
            self.assertEqual(body, expected_body)

            # Single-slot cache warm, integrity fix, published import, and WAF options audit
            warm = encode_aeds(240, b'{"action":"warm"}')
            self.assertIn(s.req("POST", "/api/binary/author/cache/actions", warm, s.base_mut)[0], (401, 403))
            audit_query = "SELECT count(*) FROM public.v1_audit_log WHERE action IN ('cache.action', 'integrity.fix')"
            audit_before = int(s.sql(audit_query))

            st, _, _, raw = s.req("POST", "/api/binary/author/cache/actions", warm, auth)
            self.assertEqual(st, 200)
            self.assertTrue(json.loads(decode_aeds(raw)[1])["ok"])
            st, _, _, raw = s.req("POST", "/api/binary/author/integrity/fix", encode_aeds(240, b"{}"), auth)
            self.assertEqual(st, 200)
            self.assertTrue(json.loads(decode_aeds(raw)[1])["healthy"])

            unique_title = "Single Connection Public Import"
            imported = encode_aeds(240, json.dumps({"title": unique_title, "body": "# Valid import", "published": True}).encode())
            st, _, _, raw = s.req("POST", "/api/binary/author/articles/import", imported, auth)
            self.assertEqual(st, 200)
            receipt = json.loads(decode_aeds(raw)[1])
            self.assertEqual(receipt["importedCount"], 1)
            import_id = receipt["articleIds"][0]
            st, _, _, raw = s.req("GET", f"/api/binary/article/{import_id}.aeds")
            self.assertEqual(st, 200)
            self.assertIn(unique_title.encode(), decode_aeds(raw)[1])
            self.assertEqual(int(s.sql(audit_query)), audit_before + 2)

            waf_audits = int(s.sql("SELECT count(*) FROM public.v1_audit_log WHERE action='waf.options.update'"))
            st, _, _, raw = s.req("PUT", "/api/binary/admin/security/anti-crawler/options", encode_aeds(240, b"{}"), auth)
            self.assertEqual(st, 200)
            self.assertTrue(json.loads(decode_aeds(raw)[1])["updated"])
            self.assertEqual(int(s.sql("SELECT count(*) FROM public.v1_audit_log WHERE action='waf.options.update'")), waf_audits + 1)

    def test_07_paused_pdf_export_maintenance_and_cancel(self) -> None:
        with isolated_stack(prefix="fsusv3_pdf_", pause_pdf=True) as s:
            _, _, auth = s.ensure_admin()
            art_id, _ = s.ensure_articles()
            cur_rev = int(s.sql(f"SELECT revision FROM public.article WHERE id = {art_id}"))

            pause_tid = uuid.uuid4()
            payload = encode_aeds(33044, pause_tid.bytes + struct.pack("<iqqB", art_id, cur_rev, 1, 2))
            self.assertEqual(s.req("POST", "/api/v2/authoring/document-exports/create.aeds", payload, auth)[0], 200)
            entered = None
            for _ in range(150):
                entered = next(s.data_dir.glob("pdf_scratch_*/entered"), None)
                if entered is not None:
                    break
                time.sleep(0.04)
            self.assertIsNotNone(entered, "Configured renderer did not enter pause fixture")
            assert entered is not None
            try:
                self.assertEqual(s.sql(f"SELECT state FROM public.author_document_export WHERE id = '{pause_tid}'"), "2")
                expired_proof = secrets.token_hex(32)
                s.sql(
                    "INSERT INTO public.scoped_pow_consumed VALUES "
                    f"(decode('{expired_proof}', 'hex'), clock_timestamp() - interval '1 minute')"
                )
                for _ in range(80):
                    if s.sql(f"SELECT count(*) FROM public.scoped_pow_consumed WHERE digest=decode('{expired_proof}', 'hex')") == "0":
                        break
                    time.sleep(0.04)
                else:
                    self.fail("Maintenance must run while export rendering is paused")
                self.assertFalse((entered.parent / "resume").exists())
                st, _, _, cancelled = s.req("POST", "/api/v2/authoring/document-exports/cancel.aeds", encode_aeds(33045, pause_tid.bytes), auth)
                self.assertEqual(st, 200)
                self.assertEqual(decode_aeds(cancelled)[1][37], 5)
            finally:
                (entered.parent / "resume").touch()

            follow_tid = uuid.uuid4()
            payload = encode_aeds(33044, follow_tid.bytes + struct.pack("<iqqB", art_id, cur_rev, 1, 1))
            self.assertEqual(s.req("POST", "/api/v2/authoring/document-exports/create.aeds", payload, auth)[0], 200)
            for _ in range(25):
                if s.sql(f"SELECT state FROM public.author_document_export WHERE id = '{follow_tid}'") == "3":
                    break
                time.sleep(0.25)
            else:
                self.fail("Following export did not finish after releasing renderer")
            self.assertEqual(s.sql(f"SELECT state, output IS NULL FROM public.author_document_export WHERE id = '{pause_tid}'"), "5|t")

    def test_08_background_refresh_and_vault_isolation(self) -> None:
        with isolated_stack(prefix="fsusv3_vault_", enable_vault=True) as s:
            _, _, auth = s.ensure_admin()
            art_id, _ = s.ensure_articles()

            s.sql("""
                CREATE FUNCTION public.e2e_vault_pause() RETURNS trigger LANGUAGE plpgsql AS $$
                BEGIN
                    IF NEW.title = 'Background Vault Refresh' THEN
                        PERFORM pg_advisory_xact_lock(741950, 1);
                    END IF;
                    RETURN NEW;
                END;
                $$;
                CREATE TRIGGER e2e_vault_pause BEFORE INSERT ON public.article
                FOR EACH ROW EXECUTE FUNCTION public.e2e_vault_pause();
            """)

            def wait_vault_lock(granted: bool, timeout: float) -> None:
                deadline = time.monotonic() + timeout
                while time.monotonic() < deadline:
                    if s.sql(
                        "SELECT EXISTS (SELECT 1 FROM pg_locks WHERE locktype='advisory' "
                        f"AND classid=741950 AND objid=1 AND granted={'true' if granted else 'false'})"
                    ) == "t":
                        return
                    time.sleep(0.1)
                self.fail(f"Vault test advisory lock not observed (granted={granted})")

            psql = s.psql_cmd(as_superuser=False) + ["-v", "ON_ERROR_STOP=1", "-q"]
            gate = subprocess.Popen(psql, env=s.pg.env, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True)
            try:
                assert gate.stdin is not None
                gate.stdin.write("SELECT pg_advisory_lock(741950, 1);\n")
                gate.stdin.flush()
                wait_vault_lock(True, 3)

                (s.background_vault_dir / "refresh.md").write_text(
                    "---\ntitle: Background Vault Refresh\npublished: true\n---\nVerified from automatic vault sync.\n",
                    encoding="utf-8",
                )
                wait_vault_lock(False, 13)

                # While Vault insert is stalled, scheduled article must still publish independently
                current_revision = int(s.sql(f"SELECT revision FROM public.article WHERE id = {art_id}"))
                due = int(time.time() * 1000)
                payload = struct.pack("<iq", art_id, current_revision) + uuid.uuid4().bytes + struct.pack("<q", due)
                st, _, _, schedule = s.req("POST", "/api/v2/authoring/schedule.aeds", encode_aeds(32826, payload), auth)
                self.assertEqual((st, decode_aeds(schedule)[0]), (200, 32825))
                _, scheduled_revision = struct.unpack_from("<iq", decode_aeds(schedule)[1])
                for _ in range(48):
                    st, _, _, raw = s.req("GET", f"/api/binary/article/{art_id}.aeds")
                    if st == 200:
                        detail = decode_aeds(raw)[1]
                        record_offset = struct.unpack_from("<i", detail, 12)[0]
                        published_revision = struct.unpack_from("<q", detail, record_offset + 48)[0]
                        if published_revision == scheduled_revision:
                            break
                    time.sleep(0.125)
                else:
                    self.fail("Scheduled publication did not reach public snapshot in background")

                wait_vault_lock(False, 1)
                self.assertEqual(s.sql("SELECT COUNT(*) FROM public.article WHERE title='Background Vault Refresh'"), "0")
            finally:
                if gate.stdin:
                    gate.stdin.close()
                gate.wait(timeout=5)

            # Once released, automatic vault import reaches public snapshot
            for _ in range(100):
                st, _, _, raw = s.req("GET", "/api/binary/article/list/home/1/10.aeds")
                if st == 200 and b"Background Vault Refresh" in decode_aeds(raw)[1]:
                    break
                time.sleep(0.15)
            else:
                self.fail("Periodic vault import did not reach public snapshot in background")

            # Warm signing key permission recheck + rollback integrity
            st, _, _, head_before = s.req("GET", "/integrity/v2/log/head.json")
            self.assertEqual(st, 200)
            draft_title, draft_body = aeds_text("Key permission recheck"), aeds_text("fixture")
            draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + draft_title + draft_body
            st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
            self.assertEqual(st, 200)
            draft_id, revision = struct.unpack_from("<iq", decode_aeds(raw)[1])
            command = struct.pack("<iq", draft_id, revision) + uuid.uuid4().bytes + draft_title + draft_body
            s.signing_key_path.chmod(0o640)
            try:
                st, _, _, _ = s.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, command), auth)
                self.assertEqual(st, 500)
            finally:
                s.signing_key_path.chmod(0o600)
            st, _, _, head_after = s.req("GET", "/integrity/v2/log/head.json")
            self.assertEqual((st, head_after), (200, head_before))
            self.assertEqual(s.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, command), auth)[0], 200)


if __name__ == "__main__":
    unittest.main()
