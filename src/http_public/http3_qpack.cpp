module;

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

module fsus.http3.qpack;

import std;
import fsus.types;
import fsus.http.types;
import fsus.http2.hpack;

namespace fsus::http3::qpack {
namespace {

// Exact RFC 9204 Appendix A QPACK Static Table (99 entries, 0-based index 0..98)
constexpr std::array<StaticEntry, StaticTableSize> kStaticTable{{
    {":authority", ""},                                                               // 0
    {":path", "/"},                                                                   // 1
    {"age", "0"},                                                                     // 2
    {"content-disposition", ""},                                                      // 3
    {"content-length", "0"},                                                          // 4
    {"cookie", ""},                                                                   // 5
    {"date", ""},                                                                     // 6
    {"etag", ""},                                                                     // 7
    {"if-modified-since", ""},                                                        // 8
    {"if-none-match", ""},                                                            // 9
    {"last-modified", ""},                                                            // 10
    {"link", ""},                                                                     // 11
    {"location", ""},                                                                 // 12
    {"referer", ""},                                                                  // 13
    {"set-cookie", ""},                                                               // 14
    {":method", "CONNECT"},                                                           // 15
    {":method", "DELETE"},                                                            // 16
    {":method", "GET"},                                                               // 17
    {":method", "HEAD"},                                                              // 18
    {":method", "OPTIONS"},                                                           // 19
    {":method", "POST"},                                                              // 20
    {":method", "PUT"},                                                               // 21
    {":scheme", "http"},                                                              // 22
    {":scheme", "https"},                                                             // 23
    {":status", "103"},                                                               // 24
    {":status", "200"},                                                               // 25
    {":status", "304"},                                                               // 26
    {":status", "404"},                                                               // 27
    {":status", "503"},                                                               // 28
    {"accept", "*/*"},                                                                // 29
    {"accept", "application/dns-message"},                                            // 30
    {"accept-encoding", "gzip, deflate, br"},                                         // 31
    {"accept-ranges", "bytes"},                                                       // 32
    {"access-control-allow-headers", "cache-control"},                                // 33
    {"access-control-allow-headers", "content-type"},                                 // 34
    {"access-control-allow-origin", "*"},                                             // 35
    {"cache-control", "max-age=0"},                                                   // 36
    {"cache-control", "max-age=2592000"},                                             // 37
    {"cache-control", "max-age=604800"},                                              // 38
    {"cache-control", "no-cache"},                                                    // 39
    {"cache-control", "no-store"},                                                    // 40
    {"cache-control", "public, max-age=31536000"},                                    // 41
    {"content-encoding", "br"},                                                       // 42
    {"content-encoding", "gzip"},                                                     // 43
    {"content-type", "application/dns-message"},                                      // 44
    {"content-type", "application/javascript"},                                       // 45
    {"content-type", "application/json"},                                             // 46
    {"content-type", "application/x-www-form-urlencoded"},                            // 47
    {"content-type", "image/gif"},                                                    // 48
    {"content-type", "image/jpeg"},                                                   // 49
    {"content-type", "image/png"},                                                    // 50
    {"content-type", "text/css"},                                                     // 51
    {"content-type", "text/html; charset=utf-8"},                                     // 52
    {"content-type", "text/plain"},                                                   // 53
    {"content-type", "text/plain;charset=utf-8"},                                     // 54
    {"range", "bytes=0-"},                                                            // 55
    {"strict-transport-security", "max-age=31536000"},                                // 56
    {"strict-transport-security", "max-age=31536000; includesubdomains"},             // 57
    {"strict-transport-security", "max-age=31536000; includesubdomains; preload"},    // 58
    {"vary", "accept-encoding"},                                                      // 59
    {"vary", "origin"},                                                               // 60
    {"x-content-type-options", "nosniff"},                                            // 61
    {"x-xss-protection", "1; mode=block"},                                            // 62
    {":status", "100"},                                                               // 63
    {":status", "204"},                                                               // 64
    {":status", "206"},                                                               // 65
    {":status", "302"},                                                               // 66
    {":status", "400"},                                                               // 67
    {":status", "403"},                                                               // 68
    {":status", "421"},                                                               // 69
    {":status", "425"},                                                               // 70
    {":status", "500"},                                                               // 71
    {"accept-language", ""},                                                          // 72
    {"access-control-allow-credentials", "FALSE"},                                    // 73
    {"access-control-allow-credentials", "TRUE"},                                     // 74
    {"access-control-allow-headers", "*"},                                            // 75
    {"access-control-allow-methods", "get"},                                          // 76
    {"access-control-allow-methods", "get, post, options"},                           // 77
    {"access-control-allow-methods", "options"},                                      // 78
    {"access-control-expose-headers", "content-length"},                              // 79
    {"access-control-request-headers", "content-type"},                               // 80
    {"access-control-request-method", "get"},                                         // 81
    {"access-control-request-method", "post"},                                        // 82
    {"alt-svc", "clear"},                                                             // 83
    {"authorization", ""},                                                            // 84
    {"content-security-policy", "script-src 'none'; object-src 'none'; base-uri 'none'"}, // 85
    {"early-data", "1"},                                                              // 86
    {"expect-ct", ""},                                                                // 87
    {"forwarded", ""},                                                                // 88
    {"if-range", ""},                                                                 // 89
    {"origin", ""},                                                                   // 90
    {"purpose", "prefetch"},                                                          // 91
    {"server", ""},                                                                   // 92
    {"timing-allow-origin", "*"},                                                     // 93
    {"upgrade-insecure-requests", "1"},                                               // 94
    {"user-agent", ""},                                                               // 95
    {"x-forwarded-for", ""},                                                          // 96
    {"x-frame-options", "deny"},                                                      // 97
    {"x-frame-options", "sameorigin"},                                                // 98
}};

void write_prefixed_int(std::vector<std::uint8_t>& out, std::uint8_t prefix_bits_mask,
                        unsigned prefix_len, std::uint64_t value) {
    const std::uint64_t max_prefix = (std::uint64_t{1} << prefix_len) - 1;
    if (value < max_prefix) {
        out.push_back(static_cast<std::uint8_t>(prefix_bits_mask | value));
        return;
    }
    out.push_back(static_cast<std::uint8_t>(prefix_bits_mask | max_prefix));
    value -= max_prefix;
    while (value >= 128) {
        out.push_back(static_cast<std::uint8_t>((value & 0x7Fu) | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(value));
}

void write_string_7(std::vector<std::uint8_t>& out, std::string_view value, bool allow_huffman) {
    if (allow_huffman && value.size() >= 6) {
        const std::size_t hlen = http2::hpack::huffman_encoded_len(value);
        if (hlen < value.size()) {
            write_prefixed_int(out, 0x80u, 7, hlen);
            const std::size_t pos = out.size();
            out.resize(pos + hlen);
            http2::hpack::huffman_encode_into(value, out.data() + pos);
            return;
        }
    }
    write_prefixed_int(out, 0x00u, 7, value.size());
    out.insert(out.end(),
               reinterpret_cast<const std::uint8_t*>(value.data()),
               reinterpret_cast<const std::uint8_t*>(value.data() + value.size()));
}

void write_static_indexed(std::vector<std::uint8_t>& out, std::uint32_t static_idx) {
    // RFC 9204 §4.5.2: 1 | T=1 | Index (6+)
    write_prefixed_int(out, 0xC0u, 6, static_idx);
}

void write_static_name_ref(std::vector<std::uint8_t>& out, std::uint32_t static_idx,
                           std::string_view value, bool never_index) {
    // RFC 9204 §4.5.4: 01 | N | T=1 | Name Index (4+)
    const std::uint8_t prefix = static_cast<std::uint8_t>(0x50u | (never_index ? 0x20u : 0x00u));
    write_prefixed_int(out, prefix, 4, static_idx);
    write_string_7(out, value, !never_index);
}

void write_literal_name(std::vector<std::uint8_t>& out, std::string_view name,
                        std::string_view value, bool never_index) {
    // RFC 9204 §4.5.6: 001 | N | H | Name Length (3+)
    if (!never_index && name.size() >= 6) {
        char stack_buf[256];
        std::string heap_buf;
        char* dst = stack_buf;
        if (name.size() > sizeof(stack_buf)) [[unlikely]] {
            heap_buf.resize(name.size());
            dst = heap_buf.data();
        }
        for (std::size_t i = 0; i < name.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(name[i]);
            dst[i] = static_cast<char>((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c);
        }
        const std::string_view lower_sv(dst, name.size());
        const std::size_t hlen = http2::hpack::huffman_encoded_len(lower_sv);
        if (hlen < name.size()) {
            write_prefixed_int(out, 0x28u, 3, hlen);
            const std::size_t pos = out.size();
            out.resize(pos + hlen);
            http2::hpack::huffman_encode_into(lower_sv, out.data() + pos);
            write_string_7(out, value, true);
            return;
        }
    }
    const std::uint8_t prefix = static_cast<std::uint8_t>(0x20u | (never_index ? 0x10u : 0x00u));
    write_prefixed_int(out, prefix, 3, name.size());
    for (unsigned char c : name) {
        out.push_back((c >= 'A' && c <= 'Z') ? static_cast<std::uint8_t>(c + ('a' - 'A')) : c);
    }
    write_string_7(out, value, !never_index);
}

void write_literal_name_lower(std::vector<std::uint8_t>& out, std::string_view lower_name,
                              std::string_view value, bool never_index) {
    // RFC 9204 §4.5.6: 001 | N | H | Name Length (3+)
    if (!never_index && lower_name.size() >= 6) {
        const std::size_t hlen = http2::hpack::huffman_encoded_len(lower_name);
        if (hlen < lower_name.size()) {
            write_prefixed_int(out, 0x28u, 3, hlen);
            const std::size_t pos = out.size();
            out.resize(pos + hlen);
            http2::hpack::huffman_encode_into(lower_name, out.data() + pos);
            write_string_7(out, value, true);
            return;
        }
    }
    const std::uint8_t prefix = static_cast<std::uint8_t>(0x20u | (never_index ? 0x10u : 0x00u));
    write_prefixed_int(out, prefix, 3, lower_name.size());
    const auto* nb = reinterpret_cast<const std::uint8_t*>(lower_name.data());
    out.insert(out.end(), nb, nb + lower_name.size());
    write_string_7(out, value, !never_index);
}

consteval std::array<bool, 256> build_qpack_name_lut() noexcept {
    std::array<bool, 256> t{};
    for (int c = 'a'; c <= 'z'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (int c = 'A'; c <= 'Z'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (int c = '0'; c <= '9'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (char c : std::string_view("!#$%&'*+-.^`_|~")) {
        t[static_cast<unsigned char>(c)] = true;
    }
    return t;
}

alignas(64) constexpr auto kQpackNameLut = build_qpack_name_lut();

bool valid_header_name(std::string_view name) noexcept {
    if (name.empty() || name.front() == ':') return false;
    for (unsigned char c : name) {
        if (!kQpackNameLut[c]) return false;
    }
    return true;
}

bool valid_header_value(std::string_view value) noexcept {
#if defined(__x86_64__)
    if (value.size() >= 32 && fsus::detail::has_avx2())
        return fsus::detail::valid_text_avx2(value, fsus::detail::ByteRule::FieldValue);
#endif
    while (value.size() >= 16) {
#if defined(__aarch64__) && defined(__clang__)
        using Bytes = std::uint8_t __attribute__((ext_vector_type(16)));
        Bytes bytes;
        std::memcpy(&bytes, value.data(), sizeof bytes);
        if (__builtin_reduce_or(((bytes < 0x20) & (bytes != '\t')) | (bytes == 0x7f)) != 0) return false;
#elif defined(__x86_64__) || defined(_M_X64)
        const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(value.data()));
        const auto threshold = _mm_set1_epi8(0x1f);
        const auto control = _mm_cmpeq_epi8(_mm_max_epu8(bytes, threshold), threshold);
        const auto tab = _mm_cmpeq_epi8(bytes, _mm_set1_epi8('\t'));
        const auto del = _mm_cmpeq_epi8(bytes, _mm_set1_epi8(0x7f));
        if (_mm_movemask_epi8(_mm_or_si128(_mm_andnot_si128(tab, control), del))) return false;
#else
        break;
#endif
        value.remove_prefix(16);
    }
    for (unsigned char c : value) {
        if ((c < 0x20u && c != '\t') || c == 0x7fu) return false;
    }
    return true;
}

std::optional<std::uint32_t> status_static_index(int status) noexcept {
    switch (status) {
        case 100: return 63;
        case 103: return 24;
        case 200: return 25;
        case 204: return 64;
        case 206: return 65;
        case 302: return 66;
        case 304: return 26;
        case 400: return 67;
        case 403: return 68;
        case 404: return 27;
        case 421: return 69;
        case 425: return 70;
        case 500: return 71;
        case 503: return 28;
        default: return std::nullopt;
    }
}

// Fast O(1) lookup for response header static table match (exact pair or name-only index).
struct StaticMatch {
    int exact_idx = -1;
    int name_idx = -1;
};

StaticMatch match_static_header(std::string_view name, std::string_view value) noexcept {
    switch (name.size()) {
        case 3:
            if (http::ascii_iequals(name, "age")) return {value == "0" ? 2 : -1, 2};
            break;
        case 4:
            if (http::ascii_iequals(name, "date")) return {-1, 6};
            if (http::ascii_iequals(name, "etag")) return {-1, 7};
            if (http::ascii_iequals(name, "link")) return {-1, 11};
            if (http::ascii_iequals(name, "vary")) {
                if (value == "accept-encoding") return {59, 59};
                if (value == "origin") return {60, 59};
                return {-1, 59};
            }
            break;
        case 6:
            if (http::ascii_iequals(name, "cookie")) return {-1, 5};
            if (http::ascii_iequals(name, "origin")) return {-1, 90};
            if (http::ascii_iequals(name, "server")) return {-1, 92};
            if (http::ascii_iequals(name, "accept")) {
                if (value == "*/*") return {29, 29};
                return {-1, 29};
            }
            break;
        case 7:
            if (http::ascii_iequals(name, "alt-svc")) return {value == "clear" ? 83 : -1, 83};
            if (http::ascii_iequals(name, "referer")) return {-1, 13};
            break;
        case 8:
            if (http::ascii_iequals(name, "location")) return {-1, 12};
            break;
        case 10:
            if (http::ascii_iequals(name, "set-cookie")) return {-1, 14};
            if (http::ascii_iequals(name, "user-agent")) return {-1, 95};
            if (http::ascii_iequals(name, "early-data")) return {value == "1" ? 86 : -1, 86};
            break;
        case 12:
            if (http::ascii_iequals(name, "content-type")) {
                if (value == "text/html; charset=utf-8") return {52, 44};
                if (value == "application/json") return {46, 44};
                if (value == "text/plain") return {53, 44};
                if (value == "text/plain;charset=utf-8") return {54, 44};
                if (value == "text/css") return {51, 44};
                if (value == "application/javascript") return {45, 44};
                if (value == "image/png") return {50, 44};
                if (value == "image/jpeg") return {49, 44};
                if (value == "image/gif") return {48, 44};
                return {-1, 44};
            }
            break;
        case 13:
            if (http::ascii_iequals(name, "cache-control")) {
                if (value == "no-store") return {40, 36};
                if (value == "no-cache") return {39, 36};
                if (value == "max-age=0") return {36, 36};
                if (value == "public, max-age=31536000") return {41, 36};
                if (value == "max-age=604800") return {38, 36};
                if (value == "max-age=2592000") return {37, 36};
                return {-1, 36};
            }
            if (http::ascii_iequals(name, "last-modified")) return {-1, 10};
            if (http::ascii_iequals(name, "accept-ranges")) return {value == "bytes" ? 32 : -1, 32};
            if (http::ascii_iequals(name, "if-none-match")) return {-1, 9};
            if (http::ascii_iequals(name, "authorization")) return {-1, 84};
            break;
        case 14:
            if (http::ascii_iequals(name, "content-length")) return {value == "0" ? 4 : -1, 4};
            break;
        case 15:
            if (http::ascii_iequals(name, "x-frame-options")) {
                if (value == "deny") return {97, 97};
                if (value == "sameorigin") return {98, 97};
                return {-1, 97};
            }
            if (http::ascii_iequals(name, "accept-encoding")) {
                if (value == "gzip, deflate, br") return {31, 31};
                return {-1, 31};
            }
            if (http::ascii_iequals(name, "x-forwarded-for")) return {-1, 96};
            break;
        case 16:
            if (http::ascii_iequals(name, "content-encoding")) {
                if (value == "gzip") return {43, 42};
                if (value == "br") return {42, 42};
                return {-1, 42};
            }
            break;
        case 19:
            if (http::ascii_iequals(name, "content-disposition")) return {-1, 3};
            break;
        case 22:
            if (http::ascii_iequals(name, "x-content-type-options")) {
                return {value == "nosniff" ? 61 : -1, 61};
            }
            break;
        case 23:
            if (http::ascii_iequals(name, "content-security-policy")) return {-1, 85};
            break;
        case 25:
            if (http::ascii_iequals(name, "strict-transport-security")) {
                if (value == "max-age=31536000") return {56, 56};
                if (value == "max-age=31536000; includesubdomains") return {57, 56};
                if (value == "max-age=31536000; includesubdomains; preload") return {58, 56};
                return {-1, 56};
            }
            break;
        case 27:
            if (http::ascii_iequals(name, "access-control-allow-origin")) {
                return {value == "*" ? 35 : -1, 35};
            }
            break;
        default:
            break;
    }
    return {};
}

struct Cursor {
    std::span<const std::uint8_t> bytes;
    std::size_t pos = 0;

    bool read_prefixed_int(unsigned prefix_bits, std::uint32_t& out) noexcept {
        if (pos >= bytes.size()) return false;
        const std::uint32_t mask = (std::uint32_t{1} << prefix_bits) - 1;
        out = bytes[pos++] & mask;
        if (out != mask) return true;
        for (unsigned shift = 0; shift <= 28 && pos < bytes.size(); shift += 7) {
            const std::uint8_t b = bytes[pos++];
            const std::uint32_t chunk = b & 0x7Fu;
            if (chunk > ((std::numeric_limits<std::uint32_t>::max() - out) >> shift)) return false;
            out += chunk << shift;
            if ((b & 0x80u) == 0) return true;
        }
        return false;
    }

    DecodeStatus read_string(unsigned len_prefix_bits, bool huffman, std::string& dst, std::size_t limit) {
        std::uint32_t len = 0;
        if (!read_prefixed_int(len_prefix_bits, len) || len > bytes.size() - pos) {
            return DecodeStatus::DecompressionFailed;
        }
        const auto raw = bytes.subspan(pos, len);
        pos += len;
        if (!huffman) {
            if (len > limit) return DecodeStatus::LimitExceeded;
            http::assign_if_changed(dst, std::string_view(reinterpret_cast<const char*>(raw.data()), len));
            return DecodeStatus::Ok;
        }
        const auto hs = http2::hpack::huffman_decode(raw, dst, limit);
        if (hs == http2::hpack::DecodeStatus::Ok) return DecodeStatus::Ok;
        if (hs == http2::hpack::DecodeStatus::LimitExceeded) return DecodeStatus::LimitExceeded;
        return DecodeStatus::DecompressionFailed;
    }
};

struct PreencodedSecurityHeaders {
    std::vector<std::uint8_t> wire;
    std::size_t list_bytes = 0;
    std::size_t field_count = 5;
};

const PreencodedSecurityHeaders& static_security_headers_block() {
    static const PreencodedSecurityHeaders block = [] {
        PreencodedSecurityHeaders b;
        b.wire.reserve(320);
        // 1. x-content-type-options: nosniff (1-byte static index 61!)
        write_static_indexed(b.wire, 61);
        b.list_bytes += 32 + 22 + 7;
        // 2. x-frame-options: DENY (static name ref 97 + exact uppercase "DENY" matching H1/H2)
        write_static_name_ref(b.wire, 97, "DENY", false);
        b.list_bytes += 32 + 15 + 4;
        // 3. referrer-policy: same-origin
        write_literal_name(b.wire, "referrer-policy", "same-origin", false);
        b.list_bytes += 32 + 15 + 11;
        // 4. permissions-policy: camera=(), microphone=(), geolocation=()
        constexpr std::string_view perm = "camera=(), microphone=(), geolocation=()";
        write_literal_name(b.wire, "permissions-policy", perm, false);
        b.list_bytes += 32 + 18 + perm.size();
        // 5. content-security-policy: kStaticCspHeader (static name ref 85)
        write_static_name_ref(b.wire, 85, http::kStaticCspHeader, false);
        b.list_bytes += 32 + 23 + http::kStaticCspHeader.size();
        return b;
    }();
    return block;
}

const PreencodedSecurityHeaders& static_security_headers_with_hsts_block() {
    static const PreencodedSecurityHeaders block = [] {
        PreencodedSecurityHeaders b = static_security_headers_block();
        write_static_name_ref(b.wire, 56, http::kStaticHstsHeader, false);
        b.list_bytes += 32 + 25 + http::kStaticHstsHeader.size();
        b.field_count += 1;
        return b;
    }();
    return block;
}

} // namespace

std::span<const StaticEntry, StaticTableSize> static_table() noexcept {
    return kStaticTable;
}

DecodeStatus decode_field_section(
    std::span<const std::uint8_t> block,
    std::vector<Header>& output,
    std::size_t max_header_list_bytes) {
    if (block.size() > MaxBlockBytes) {
        output.clear();
        return DecodeStatus::LimitExceeded;
    }
    if (block.size() < 2) {
        output.clear();
        return DecodeStatus::DecompressionFailed;
    }

    Cursor in{block};
    // RFC 9204 §4.5.1: Encoded Field Section Prefix (Required Insert Count + Sign/Delta Base)
    std::uint32_t encoded_ric = 0;
    if (!in.read_prefixed_int(8, encoded_ric) || encoded_ric != 0) {
        // Dynamic table capacity is 0: any non-zero Required Insert Count is a QPACK error.
        output.clear();
        return DecodeStatus::DecompressionFailed;
    }
    std::uint32_t delta_base = 0;
    if (!in.read_prefixed_int(7, delta_base)) {
        output.clear();
        return DecodeStatus::DecompressionFailed;
    }
    (void)delta_base;

    const std::size_t prev_cnt = output.size();
    std::size_t out_cnt = 0;
    std::size_t remaining = max_header_list_bytes;
    auto fail = [&](DecodeStatus st) {
        output.clear();
        return st;
    };

    while (in.pos < in.bytes.size()) {
        if (out_cnt >= MaxFields || remaining < 32) return fail(DecodeStatus::LimitExceeded);
        remaining -= 32;

        const std::uint8_t first = in.bytes[in.pos];
        Header& h = (out_cnt < prev_cnt) ? output[out_cnt] : output.emplace_back();
        h.never_index = false;

        if ((first & 0x80u) != 0) {
            // Indexed Field Line: 1 | T | Index(6+)
            const bool is_static = (first & 0x40u) != 0;
            std::uint32_t idx = 0;
            if (!is_static || !in.read_prefixed_int(6, idx) || idx >= StaticTableSize) {
                return fail(DecodeStatus::DecompressionFailed);
            }
            const auto& entry = kStaticTable[idx];
            if (entry.name.size() + entry.value.size() > remaining) {
                return fail(DecodeStatus::LimitExceeded);
            }
            remaining -= entry.name.size() + entry.value.size();
            http::assign_if_changed(h.name, entry.name);
            http::assign_if_changed(h.value, entry.value);
        } else if ((first & 0xC0u) == 0x40u) {
            // Literal Field Line With Name Reference: 01 | N | T | NameIndex(4+)
            const bool never_index = (first & 0x20u) != 0;
            const bool is_static = (first & 0x10u) != 0;
            std::uint32_t idx = 0;
            if (!is_static || !in.read_prefixed_int(4, idx) || idx >= StaticTableSize) {
                return fail(DecodeStatus::DecompressionFailed);
            }
            const auto& entry = kStaticTable[idx];
            if (entry.name.size() > remaining) return fail(DecodeStatus::LimitExceeded);
            remaining -= entry.name.size();
            http::assign_if_changed(h.name, entry.name);
            h.never_index = never_index;

            if (in.pos >= in.bytes.size()) return fail(DecodeStatus::DecompressionFailed);
            const bool val_huff = (in.bytes[in.pos] & 0x80u) != 0;
            const auto st = in.read_string(7, val_huff, h.value, remaining);
            if (st != DecodeStatus::Ok) return fail(st);
            remaining -= h.value.size();
        } else if ((first & 0xE0u) == 0x20u) {
            // Literal Field Line With Literal Name: 001 | N | H | NameLen(3+)
            h.never_index = (first & 0x10u) != 0;
            const bool name_huff = (first & 0x08u) != 0;
            const auto nst = in.read_string(3, name_huff, h.name, remaining);
            if (nst != DecodeStatus::Ok) return fail(nst);
            remaining -= h.name.size();

            if (in.pos >= in.bytes.size()) return fail(DecodeStatus::DecompressionFailed);
            const bool val_huff = (in.bytes[in.pos] & 0x80u) != 0;
            const auto vst = in.read_string(7, val_huff, h.value, remaining);
            if (vst != DecodeStatus::Ok) return fail(vst);
            remaining -= h.value.size();
        } else {
            // 0001xxxx (Post-Base Indexed) or 0000xxxx (Post-Base Literal) require dynamic table
            return fail(DecodeStatus::DecompressionFailed);
        }

        ++out_cnt;
    }
    if (out_cnt < prev_cnt) output.resize(out_cnt);

    return DecodeStatus::Ok;
}

bool ResponseEncoder::begin(int status) {
    out_.clear();
    if (out_.capacity() < 512) out_.reserve(512);
    started_ = false;
    remaining_ = MaxHeaderListBytes;
    fields_ = 0;
    if (status < 100 || status > 999) return false;

    // Field Section Prefix: Required Insert Count = 0, S = 0, Delta Base = 0
    out_.push_back(0x00u);
    out_.push_back(0x00u);

    constexpr std::size_t status_cost = 32 + 7 + 3;
    if (remaining_ < status_cost) return false;
    remaining_ -= status_cost;
    fields_ = 1;

    if (auto idx = status_static_index(status)) {
        write_static_indexed(out_, *idx);
    } else {
        char digits[4]{
            static_cast<char>('0' + (status / 100)),
            static_cast<char>('0' + ((status / 10) % 10)),
            static_cast<char>('0' + (status % 10)),
            '\0'
        };
        write_static_name_ref(out_, 25, std::string_view(digits, 3), false);
    }
    started_ = true;
    return true;
}

bool ResponseEncoder::append(std::string_view name, std::string_view value, bool never_index) {
    if (!started_ || fields_ >= MaxFields) return false;
    if (!valid_header_name(name) || !valid_header_value(value)) return false;

    const std::size_t cost = 32 + name.size() + value.size();
    if (cost > remaining_) return false;
    remaining_ -= cost;
    ++fields_;

    if (http::ascii_iequals(name, "set-cookie") || http::ascii_iequals(name, "authorization")) {
        never_index = true;
    }

    const auto m = match_static_header(name, value);
    if (!never_index && m.exact_idx >= 0) {
        write_static_indexed(out_, static_cast<std::uint32_t>(m.exact_idx));
    } else if (m.name_idx >= 0) {
        write_static_name_ref(out_, static_cast<std::uint32_t>(m.name_idx), value, never_index);
    } else {
        write_literal_name(out_, name, value, never_index);
    }
    return true;
}

bool ResponseEncoder::append_known_lower(std::string_view lower_name, std::string_view value, bool never_index) {
    if (!started_ || fields_ >= MaxFields || lower_name.empty()) return false;
    if (!valid_header_value(value)) return false;

    const std::size_t cost = 32 + lower_name.size() + value.size();
    if (cost > remaining_) return false;
    remaining_ -= cost;
    ++fields_;

    const auto m = match_static_header(lower_name, value);
    if (!never_index && m.exact_idx >= 0) {
        write_static_indexed(out_, static_cast<std::uint32_t>(m.exact_idx));
    } else if (m.name_idx >= 0) {
        write_static_name_ref(out_, static_cast<std::uint32_t>(m.name_idx), value, never_index);
    } else {
        write_literal_name_lower(out_, lower_name, value, never_index);
    }
    return true;
}

bool ResponseEncoder::append_fast_header(int static_name_idx, std::string_view lower_name, std::string_view value, bool never_index) {
    if (!started_ || fields_ >= MaxFields || lower_name.empty()) return false;
    if (!valid_header_value(value)) return false;

    const std::size_t cost = 32 + lower_name.size() + value.size();
    if (cost > remaining_) return false;
    remaining_ -= cost;
    ++fields_;

    if (!never_index && static_name_idx >= 0) {
        // Fast exact-value checks for high-frequency static entries & pre-encoded common values
        if (static_name_idx == 43 && value == "gzip") [[likely]] {
            write_static_indexed(out_, 43u);
            return true;
        }
        if (static_name_idx == 59 && value == "Accept-Encoding") [[likely]] {
            static const std::vector<std::uint8_t> kVaryAe = [] {
                std::vector<std::uint8_t> tmp;
                write_static_name_ref(tmp, 59u, "Accept-Encoding", false);
                return tmp;
            }();
            out_.insert(out_.end(), kVaryAe.begin(), kVaryAe.end());
            return true;
        }
        if (static_name_idx == 36) {
            if (value == "no-store") { write_static_indexed(out_, 40u); return true; }
            if (value == "no-cache") { write_static_indexed(out_, 39u); return true; }
            if (value == "max-age=0") { write_static_indexed(out_, 36u); return true; }
            if (value == "public, max-age=31536000") { write_static_indexed(out_, 41u); return true; }
            if (value == "public, max-age=31536000, immutable") {
                static const std::vector<std::uint8_t> kImm = [] {
                    std::vector<std::uint8_t> tmp;
                    write_static_name_ref(tmp, 36u, "public, max-age=31536000, immutable", false);
                    return tmp;
                }();
                out_.insert(out_.end(), kImm.begin(), kImm.end());
                return true;
            }
            if (value == "public, max-age=60, stale-while-revalidate=300") {
                static const std::vector<std::uint8_t> kSwr = [] {
                    std::vector<std::uint8_t> tmp;
                    write_static_name_ref(tmp, 36u, "public, max-age=60, stale-while-revalidate=300", false);
                    return tmp;
                }();
                out_.insert(out_.end(), kSwr.begin(), kSwr.end());
                return true;
            }
            if (value == "private, no-store") {
                static const std::vector<std::uint8_t> kPriv = [] {
                    std::vector<std::uint8_t> tmp;
                    write_static_name_ref(tmp, 36u, "private, no-store", false);
                    return tmp;
                }();
                out_.insert(out_.end(), kPriv.begin(), kPriv.end());
                return true;
            }
        }
        write_static_name_ref(out_, static_cast<std::uint32_t>(static_name_idx), value, false);
        return true;
    }
    if (static_name_idx >= 0) {
        write_static_name_ref(out_, static_cast<std::uint32_t>(static_name_idx), value, never_index);
    } else {
        write_literal_name_lower(out_, lower_name, value, never_index);
    }
    return true;
}

namespace {

struct QpackFixedCt {
    std::array<std::uint8_t, 56> wire{};
    std::uint8_t wire_len = 0;
    std::uint8_t list_cost = 0;
};

const auto& qpack_fixed_ct_table() {
    static const auto kTable = [] {
        std::array<QpackFixedCt, http2::hpack::kKnownContentTypes.size()> arr{};
        for (std::size_t i = 0; i < http2::hpack::kKnownContentTypes.size(); ++i) {
            const std::string_view v = http2::hpack::kKnownContentTypes[i];
            std::vector<std::uint8_t> tmp;
            if (v == "text/html; charset=utf-8") write_static_indexed(tmp, 52);
            else if (v == "image/png") write_static_indexed(tmp, 50);
            else if (v == "image/jpeg") write_static_indexed(tmp, 49);
            else if (v == "image/gif") write_static_indexed(tmp, 48);
            else write_static_name_ref(tmp, 44, v, false);
            arr[i].list_cost = static_cast<std::uint8_t>(32 + 12 + v.size());
            arr[i].wire_len = static_cast<std::uint8_t>(tmp.size());
            std::memcpy(arr[i].wire.data(), tmp.data(), tmp.size());
        }
        return arr;
    }();
    return kTable;
}

struct QpackLiteralPrefix {
    std::array<std::uint8_t, 36> bytes{};
    std::uint8_t len = 0;
};

QpackLiteralPrefix build_qpack_name_prefix(std::string_view lower_name) {
    QpackLiteralPrefix p{};
    std::vector<std::uint8_t> tmp;
    const std::size_t hlen = http2::hpack::huffman_encoded_len(lower_name);
    if (lower_name.size() >= 6 && hlen < lower_name.size()) {
        write_prefixed_int(tmp, 0x28u, 3, hlen);
        const std::size_t pos = tmp.size();
        tmp.resize(pos + hlen);
        http2::hpack::huffman_encode_into(lower_name, tmp.data() + pos);
    } else {
        write_prefixed_int(tmp, 0x20u, 3, lower_name.size());
        const auto* nb = reinterpret_cast<const std::uint8_t*>(lower_name.data());
        tmp.insert(tmp.end(), nb, nb + lower_name.size());
    }
    p.len = static_cast<std::uint8_t>(tmp.size());
    std::memcpy(p.bytes.data(), tmp.data(), tmp.size());
    return p;
}

} // namespace

bool ResponseEncoder::append_content_type_known(http2::hpack::KnownContentType kind) {
    const auto idx = static_cast<std::size_t>(kind);
    if (!started_ || fields_ >= MaxFields || idx >= http2::hpack::kKnownContentTypes.size()) return false;
    const auto& f = qpack_fixed_ct_table()[idx];
    if (f.list_cost > remaining_) return false;
    remaining_ -= f.list_cost;
    ++fields_;
    out_.insert(out_.end(), f.wire.data(), f.wire.data() + f.wire_len);
    return true;
}

bool ResponseEncoder::append_content_type(std::string_view type) {
    if (!started_ || fields_ >= MaxFields) return false;
    const auto& table = qpack_fixed_ct_table();
    for (std::size_t i = 0; i < http2::hpack::kKnownContentTypes.size(); ++i) {
        if (type == http2::hpack::kKnownContentTypes[i]) {
            const auto& f = table[i];
            if (f.list_cost > remaining_) return false;
            remaining_ -= f.list_cost;
            ++fields_;
            out_.insert(out_.end(), f.wire.data(), f.wire.data() + f.wire_len);
            return true;
        }
    }
    return append_known_lower("content-type", type);
}

bool ResponseEncoder::append_trace_id(std::string_view trace_id) {
    constexpr std::string_view kName = "x-fsus-trace-id";
    if (trace_id.size() != 32) [[unlikely]] {
        return append_known_lower(kName, trace_id);
    }
    constexpr std::size_t cost = 32 + kName.size() + 32;
    if (!started_ || fields_ >= MaxFields || remaining_ < cost) return false;

    static const QpackLiteralPrefix kPrefix = build_qpack_name_prefix(kName);
    std::array<std::uint8_t, 36 + 1 + 32> field;
    std::size_t hlen = 0;
    if (!http2::hpack::huffman_encode_hex32(trace_id, field.data() + kPrefix.len + 1, hlen)) [[unlikely]] {
        return append_known_lower(kName, trace_id);
    }
    std::memcpy(field.data(), kPrefix.bytes.data(), kPrefix.len);
    field[kPrefix.len] = static_cast<std::uint8_t>(0x80u | hlen);
    out_.insert(out_.end(), field.data(), field.data() + kPrefix.len + 1 + hlen);
    remaining_ -= cost;
    ++fields_;
    return true;
}

bool ResponseEncoder::append_search_index_generation(std::string_view value) {
    constexpr std::string_view kName = "x-fsus-search-index-generation";
    constexpr std::size_t name_cost = 32 + kName.size();
    if (!started_ || fields_ >= MaxFields || remaining_ < name_cost ||
        value.size() > remaining_ - name_cost || !valid_header_value(value)) return false;

    static const QpackLiteralPrefix kPrefix = build_qpack_name_prefix(kName);
    out_.insert(out_.end(), kPrefix.bytes.data(), kPrefix.bytes.data() + kPrefix.len);
    write_string_7(out_, value, true);
    remaining_ -= name_cost + value.size();
    ++fields_;
    return true;
}

bool ResponseEncoder::append_public_article_media(std::string_view value) {
    constexpr std::string_view kName = "x-fsus-public-article-media";
    constexpr std::size_t name_cost = 32 + kName.size();
    if (!started_ || fields_ >= MaxFields || remaining_ < name_cost ||
        value.size() > remaining_ - name_cost) return false;

    static const QpackLiteralPrefix kPrefix = build_qpack_name_prefix(kName);
    if (value == "1" || value == "0") [[likely]] {
        out_.insert(out_.end(), kPrefix.bytes.data(), kPrefix.bytes.data() + kPrefix.len);
        out_.push_back(1u);
        out_.push_back(static_cast<std::uint8_t>(value[0]));
        remaining_ -= name_cost + 1;
        ++fields_;
        return true;
    }
    if (!valid_header_value(value)) return false;
    out_.insert(out_.end(), kPrefix.bytes.data(), kPrefix.bytes.data() + kPrefix.len);
    write_string_7(out_, value, true);
    remaining_ -= name_cost + value.size();
    ++fields_;
    return true;
}

bool ResponseEncoder::append_preencoded(std::span<const std::uint8_t> wire, std::size_t list_bytes) {
    if (!started_ || fields_ >= MaxFields || remaining_ < list_bytes) return false;
    out_.insert(out_.end(), wire.begin(), wire.end());
    remaining_ -= list_bytes;
    ++fields_;
    return true;
}

PreencodedHeader ResponseEncoder::preencode_known_lower(std::string_view lower_name, std::string_view value) {
    PreencodedHeader out{};
    if (lower_name.empty() || !valid_header_value(value)) return out;
    out.wire.reserve(lower_name.size() + value.size() + 8);
    ResponseEncoder enc(out.wire);
    if (!enc.begin(200)) return {};
    const std::size_t w0 = out.wire.size();
    const std::size_t l0 = enc.header_list_bytes();
    if (!enc.append_known_lower(lower_name, value)) return {};
    out.wire.erase(out.wire.begin(), out.wire.begin() + static_cast<std::ptrdiff_t>(w0));
    out.list_bytes = enc.header_list_bytes() - l0;
    return out;
}

bool ResponseEncoder::append_content_length(std::size_t size) {
    if (!started_ || fields_ >= MaxFields) return false;
    if (size == 0) {
        constexpr std::size_t cost = 32 + 14 + 1;
        if (cost > remaining_) return false;
        remaining_ -= cost;
        ++fields_;
        out_.push_back(0xC4u); // Static table index 4: ("content-length", "0")
        return true;
    }
    char digits[24];
    const auto [last, ec] = std::to_chars(digits, digits + sizeof(digits), size);
    if (ec != std::errc{}) return false;
    const std::size_t dlen = static_cast<std::size_t>(last - digits);
    const std::size_t cost = 32 + 14 + dlen;
    if (cost > remaining_) return false;
    remaining_ -= cost;
    ++fields_;
    out_.push_back(0x54u); // Literal with static name ref 4 ("content-length"): 01 | N=0 | T=1 | 4
    out_.push_back(static_cast<std::uint8_t>(dlen));
    out_.insert(out_.end(),
                reinterpret_cast<const std::uint8_t*>(digits),
                reinterpret_cast<const std::uint8_t*>(last));
    return true;
}

bool ResponseEncoder::append_static_security_headers() {
    if (!started_) return false;
    const auto& b = static_security_headers_block();
    if (fields_ + b.field_count > MaxFields || b.list_bytes > remaining_) return false;
    remaining_ -= b.list_bytes;
    fields_ += b.field_count;
    out_.insert(out_.end(), b.wire.begin(), b.wire.end());
    return true;
}

bool ResponseEncoder::append_static_security_headers_with_hsts() {
    if (!started_) return false;
    const auto& b = static_security_headers_with_hsts_block();
    if (fields_ + b.field_count > MaxFields || b.list_bytes > remaining_) return false;
    remaining_ -= b.list_bytes;
    fields_ += b.field_count;
    out_.insert(out_.end(), b.wire.begin(), b.wire.end());
    return true;
}

bool RequestEncoder::begin(std::string_view method, std::string_view scheme,
                           std::string_view authority, std::string_view path) {
    out_.clear();
    started_ = false;
    if (method.empty() || scheme.empty() || authority.empty() || path.empty()) return false;
    out_.push_back(0x00u);
    out_.push_back(0x00u);

    // :method
    if (method == "GET") write_static_indexed(out_, 17);
    else if (method == "POST") write_static_indexed(out_, 20);
    else if (method == "HEAD") write_static_indexed(out_, 18);
    else if (method == "PUT") write_static_indexed(out_, 21);
    else if (method == "DELETE") write_static_indexed(out_, 16);
    else if (method == "OPTIONS") write_static_indexed(out_, 19);
    else write_static_name_ref(out_, 17, method, false);

    // :scheme
    if (scheme == "https") write_static_indexed(out_, 23);
    else if (scheme == "http") write_static_indexed(out_, 22);
    else write_static_name_ref(out_, 23, scheme, false);

    // :authority
    write_static_name_ref(out_, 0, authority, false);

    // :path
    if (path == "/") write_static_indexed(out_, 1);
    else write_static_name_ref(out_, 1, path, false);

    started_ = true;
    return true;
}

bool RequestEncoder::append(std::string_view name, std::string_view value, bool never_index) {
    if (!started_ || !valid_header_name(name) || !valid_header_value(value)) return false;
    if (http::ascii_iequals(name, "cookie") || http::ascii_iequals(name, "authorization")) {
        never_index = true;
    }
    const auto m = match_static_header(name, value);
    if (!never_index && m.exact_idx >= 0) {
        write_static_indexed(out_, static_cast<std::uint32_t>(m.exact_idx));
    } else if (m.name_idx >= 0) {
        write_static_name_ref(out_, static_cast<std::uint32_t>(m.name_idx), value, never_index);
    } else {
        write_literal_name(out_, name, value, never_index);
    }
    return true;
}

} // namespace fsus::http3::qpack
