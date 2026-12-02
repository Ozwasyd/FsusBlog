export module fsus.test.http;

import std;
import fsus.sys;
import fsus.http.types;
import fsus.test;

export namespace fsus::test {

[[nodiscard]] inline std::span<const std::uint8_t> as_bytes(std::string_view s) noexcept {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

[[nodiscard]] inline bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
        const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
        if (ca != cb) return false;
    }
    return true;
}

[[nodiscard]] inline std::span<const std::uint8_t> resp_body_span(const http::Response& r) noexcept {
    return r.shared_body.empty() ? std::span<const std::uint8_t>(r.owned_body) : r.shared_body;
}

[[nodiscard]] inline std::optional<std::string_view> resp_header(const http::Response& r, std::string_view name) noexcept {
    for (const auto& h : r.headers) {
        if (ascii_iequals(h.name, name)) return h.value;
    }
    return std::nullopt;
}

struct RawHttpResult {
    int status = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<std::uint8_t> body;

    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const noexcept {
        for (const auto& [k, v] : headers) {
            if (ascii_iequals(k, name)) return v;
        }
        return std::nullopt;
    }
};

[[nodiscard]] inline RawHttpResult read_loopback_response(sys::BlockingSocket& sock, std::string_view method) {
    std::string hdr_buf;
    hdr_buf.reserve(512);
    while (hdr_buf.size() < 65536) {
        std::uint8_t b = 0;
        sock.read_exact(std::span<std::uint8_t>(&b, 1));
        hdr_buf.push_back(static_cast<char>(b));
        if (hdr_buf.size() >= 4 && hdr_buf.ends_with("\r\n\r\n")) break;
    }
    require(hdr_buf.ends_with("\r\n\r\n"), "HTTP loopback response header framing");

    RawHttpResult out;
    const auto line_end = hdr_buf.find("\r\n");
    const std::string_view status_line(hdr_buf.data(), line_end);
    const auto sp1 = status_line.find(' ');
    require(sp1 != std::string_view::npos, "HTTP status line space");
    const auto sp2 = status_line.find(' ', sp1 + 1);
    const std::string_view code_sv = (sp2 == std::string_view::npos)
        ? status_line.substr(sp1 + 1)
        : status_line.substr(sp1 + 1, sp2 - sp1 - 1);
    int code = 0;
    const auto [cp, ec] = std::from_chars(code_sv.data(), code_sv.data() + code_sv.size(), code);
    require(ec == std::errc{} && cp == code_sv.data() + code_sv.size(), "HTTP status parse");
    out.status = code;

    std::size_t pos = line_end + 2;
    std::size_t content_length = 0;
    while (pos < hdr_buf.size()) {
        const auto nl = hdr_buf.find("\r\n", pos);
        if (nl == std::string::npos || nl == pos) break;
        const std::string_view line(hdr_buf.data() + pos, nl - pos);
        const auto colon = line.find(':');
        if (colon != std::string_view::npos) {
            const std::string_view k = line.substr(0, colon);
            std::string_view v = line.substr(colon + 1);
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
            out.headers.emplace_back(std::string(k), std::string(v));
            if (ascii_iequals(k, "Content-Length")) {
                std::size_t cl = 0;
                (void)std::from_chars(v.data(), v.data() + v.size(), cl);
                content_length = cl;
            }
        }
        pos = nl + 2;
    }
    if (content_length > 0 && method != "HEAD") {
        out.body.resize(content_length);
        sock.read_exact(out.body);
    }
    return out;
}

[[nodiscard]] inline RawHttpResult http_loopback_request(
    std::uint16_t port,
    std::string_view method,
    std::string_view path,
    std::string_view extra_headers = {}) {
    auto sock = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 5000);
    const std::string req = std::format(
        "{} {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n{}\r\n",
        method, path, port, extra_headers);
    sock.write_all(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(req.data()), req.size()));
    return read_loopback_response(sock, method);
}

} // namespace fsus::test
