"""Loopback HTTP/1.1 client and CookieJar helpers for E2E tests (stdlib only)."""
from __future__ import annotations

import http.client


def http_req(
    port: int,
    method: str,
    path: str,
    body: bytes | None = None,
    headers: dict[str, str] | None = None,
    *,
    timeout: float = 10.0,
) -> tuple[int, dict[str, str], list[str], bytes]:
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    hdrs = dict(headers or {})
    if body is not None and "Content-Length" not in hdrs:
        hdrs["Content-Length"] = str(len(body))
    conn.request(method, path, body=body, headers=hdrs)
    resp = conn.getresponse()
    data = resp.read()
    out_headers: dict[str, str] = {}
    set_cookies: list[str] = []
    for k, v in resp.getheaders():
        if k.lower() == "set-cookie":
            set_cookies.append(v)
        out_headers[k.lower()] = v
    conn.close()
    return resp.status, out_headers, set_cookies, data


def parse_cookie_jar(jar: dict[str, str], set_cookies: list[str]) -> None:
    for sc in set_cookies:
        pair = sc.split(";", 1)[0]
        if "=" not in pair:
            continue
        k, v = pair.split("=", 1)
        if "max-age=0" in sc.lower() or not v:
            jar.pop(k, None)
        else:
            jar[k] = v


def cookie_header(jar: dict[str, str]) -> str:
    return "; ".join(f"{k}={v}" for k, v in jar.items())
