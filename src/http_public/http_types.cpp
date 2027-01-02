module;
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif
#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__SSE4_2__)
#include <nmmintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif
#if defined(__x86_64__)
#include <immintrin.h>
#include <cpuid.h>
#endif
module fsus.http.types;

import std;
import fsus.types;
import fsus.sys;
import fsus.secure_mem;
import fsus.aeds;
import fsus.http2.hpack;

namespace fsus::http {

namespace {

consteval std::array<std::uint8_t, 256> build_ascii_lower_lut() noexcept {
    std::array<std::uint8_t, 256> t{};
    for (std::size_t i = 0; i < 256; ++i) {
        t[i] = static_cast<std::uint8_t>((i >= 'A' && i <= 'Z') ? (i - 'A' + 'a') : i);
    }
    return t;
}

alignas(64) constexpr auto AsciiLowerLut = build_ascii_lower_lut();

[[nodiscard]] std::string format_http_date(std::int64_t unix_ms) {
    auto sec = std::chrono::floor<std::chrono::seconds>(std::chrono::milliseconds{unix_ms});
    std::chrono::sys_seconds tp{sec};
    return std::format("{:%a, %d %b %Y %H:%M:%S} GMT", tp);
}

[[nodiscard]] inline bool query_token_needs_decode(std::string_view token) noexcept {
    return token.find('%') != std::string_view::npos || token.find('+') != std::string_view::npos;
}

void parse_query_string(std::string_view raw, QueryParams& out) {
    out.clear();
    std::size_t pos = 0;
    while (pos < raw.size() && out.size() < 64) {
        std::size_t amp = raw.find('&', pos);
        std::string_view pair = (amp == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, amp - pos);
        if (!pair.empty()) {
            std::size_t eq = pair.find('=');
            std::string_view k = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
            std::string_view v = (eq == std::string_view::npos) ? std::string_view{} : pair.substr(eq + 1);
            out.push(raw, k, v);
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
}

// Ordinary printable-ASCII paths (including single-dot extensions like .aeds/.js/.css)
// need neither URL decoding nor traversal checks when free of CTLs/SP/DEL and "..".
[[nodiscard]] inline bool plain_request_path(std::string_view target) noexcept {
    bool has_dot = false;
    const auto plain_word = [&](const char* p) noexcept {
        constexpr auto ones = 0x0101010101010101ULL;
        constexpr auto high = ones * 128;
        const auto has_zero = [](std::uint64_t word) noexcept {
            return ((word - ones) & ~word & high) != 0;
        };
        std::uint64_t word;
        std::memcpy(&word, p, sizeof word);
        // Reject non-ASCII (>=0x80), DEL (0x7F), and CTL/SP (<=0x20, incl. NUL/CR/LF/TAB) borrow-free:
        if (((word | (word + ones)) & high) != 0 ||
            (((word | high) - ones * 0x21) & high) != high ||
            has_zero(word ^ (ones * '?')) ||
            has_zero(word ^ (ones * '%'))) {
            return false;
        }
        if (has_zero(word ^ (ones * '.'))) has_dot = true;
        return true;
    };
    if (target.size() < 8) {
        for (char c : target) {
            const auto uc = static_cast<unsigned char>(c);
            if (uc <= 0x20u || uc >= 0x7Fu || c == '?' || c == '%') return false;
            if (c == '.') has_dot = true;
        }
    } else {
        const auto* p = target.data();
        const auto* last = p + target.size() - 8;
        for (; p < last; p += 8) {
            if (!plain_word(p)) return false;
        }
        if (!plain_word(last)) return false;
    }
    return !has_dot || target.find("..") == std::string_view::npos;
}

} // namespace

namespace {

[[nodiscard]] inline bool swar_iequals8(std::uint64_t wa, std::uint64_t wb) noexcept {
    if (wa == wb) [[likely]] return true;
    const std::uint64_t diff = wa ^ wb;
    if ((diff & ~0x2020202020202020ULL) != 0) return false;
    const std::uint64_t low = wa | 0x2020202020202020ULL;
    const std::uint64_t low7 = low & 0x7F7F7F7F7F7F7F7FULL;
    const std::uint64_t ge_a = (low7 + 0x1F1F1F1F1F1F1F1FULL) & 0x8080808080808080ULL;
    const std::uint64_t gt_z = (low7 + 0x0505050505050505ULL) & 0x8080808080808080ULL;
    const std::uint64_t not_letter = (~ge_a | gt_z | (low & 0x8080808080808080ULL)) & 0x8080808080808080ULL;
    return ((diff << 2) & not_letter) == 0;
}

[[nodiscard]] inline bool swar_iequals4(std::uint32_t wa, std::uint32_t wb) noexcept {
    if (wa == wb) [[likely]] return true;
    const std::uint32_t diff = wa ^ wb;
    if ((diff & ~0x20202020U) != 0) return false;
    const std::uint32_t low = wa | 0x20202020U;
    const std::uint32_t low7 = low & 0x7F7F7F7FU;
    const std::uint32_t ge_a = (low7 + 0x1F1F1F1FU) & 0x80808080U;
    const std::uint32_t gt_z = (low7 + 0x05050505U) & 0x80808080U;
    const std::uint32_t not_letter = (~ge_a | gt_z | (low & 0x80808080U)) & 0x80808080U;
    return ((diff << 2) & not_letter) == 0;
}

} // namespace

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    const std::size_t n = a.size();
    if (n != b.size()) return false;
    const auto* pa = reinterpret_cast<const std::uint8_t*>(a.data());
    const auto* pb = reinterpret_cast<const std::uint8_t*>(b.data());
    if (n >= 8) {
        std::size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            std::uint64_t wa, wb;
            std::memcpy(&wa, pa + i, 8);
            std::memcpy(&wb, pb + i, 8);
            if (!swar_iequals8(wa, wb)) return false;
        }
        if (i < n) {
            std::uint64_t wa, wb;
            std::memcpy(&wa, pa + (n - 8), 8);
            std::memcpy(&wb, pb + (n - 8), 8);
            return swar_iequals8(wa, wb);
        }
        return true;
    }
    if (n >= 4) {
        std::uint32_t wa, wb;
        std::memcpy(&wa, pa, 4);
        std::memcpy(&wb, pb, 4);
        if (!swar_iequals4(wa, wb)) return false;
        if (n > 4) {
            std::memcpy(&wa, pa + (n - 4), 4);
            std::memcpy(&wb, pb + (n - 4), 4);
            return swar_iequals4(wa, wb);
        }
        return true;
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (AsciiLowerLut[pa[i]] != AsciiLowerLut[pb[i]]) return false;
    }
    return true;
}

std::string_view trim_ows(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
    return sv;
}

void parse_cookies(std::string_view raw, CookieParams& out) {
    out.append_header(raw);
}

void QueryParams::push(std::string_view raw_query, std::string_view key, std::string_view value) {
    if (entries_.size() >= 64 || decoded_.size() > 250) return;
    Entry entry;
    const auto store = [&](std::string_view token, std::uint16_t& off, std::uint16_t& len, std::uint8_t& decoded) {
        if (query_token_needs_decode(token) || raw_query.size() > 65535 ||
            (!token.empty() && (token.data() < raw_query.data() ||
                                token.data() + token.size() > raw_query.data() + raw_query.size()))) {
            auto decoded_token = url_decode(token, true);
            if (!decoded_token) return false;
            decoded = static_cast<std::uint8_t>(decoded_.size());
            decoded_.push_back(std::move(*decoded_token));
            return true;
        }
        if (!token.empty() && !is_valid_utf8_no_nul(token)) return false;
        off = token.empty() ? 0 : static_cast<std::uint16_t>(token.data() - raw_query.data());
        len = static_cast<std::uint16_t>(token.size());
        return true;
    };
    if (!store(key, entry.key_off, entry.key_len, entry.key_decoded)) return;
    if (!store(value, entry.val_off, entry.val_len, entry.val_decoded)) return;
    entries_.push_back(entry);
}

void CookieParams::append_header(std::string_view raw) {
    if (raw.empty() || entries_.size() >= 64) return;
    if (!source_.empty()) source_.append("; ");
    const auto base = source_.size();
    source_.append(raw);
    if (source_.size() > 65535) {
        source_.resize(base == 0 ? 0 : base - 2);
        return;
    }
    const std::string_view block(source_.data() + base, raw.size());
    std::size_t pos = 0;
    while (pos < block.size() && entries_.size() < 64) {
        std::size_t semi = block.find(';', pos);
        std::string_view pair = trim_ows((semi == std::string_view::npos) ? block.substr(pos) : block.substr(pos, semi - pos));
        if (auto eq = pair.find('='); eq != std::string_view::npos && eq > 0) {
            std::string_view k = trim_ows(pair.substr(0, eq));
            std::string_view v = trim_ows(pair.substr(eq + 1));
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
            Entry entry;
            entry.name_off = static_cast<std::uint16_t>(k.data() - source_.data());
            entry.name_len = static_cast<std::uint16_t>(k.size());
            entry.val_off = static_cast<std::uint16_t>(v.empty() ? 0 : v.data() - source_.data());
            entry.val_len = static_cast<std::uint16_t>(v.size());
            entries_.push_back(entry);
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
}

void assign_request_method(std::string_view m_str, Request& out_req) {
    assign_if_changed(out_req.raw_method, m_str);
    switch (m_str.size()) {
        case 3:
            if (m_str == "GET") out_req.method = Method::Get;
            else if (m_str == "PUT") out_req.method = Method::Put;
            else out_req.method = Method::Other;
            break;
        case 4:
            if (m_str == "POST") out_req.method = Method::Post;
            else if (m_str == "HEAD") out_req.method = Method::Head;
            else out_req.method = Method::Other;
            break;
        case 6:
            out_req.method = (m_str == "DELETE") ? Method::Delete : Method::Other;
            break;
        case 7:
            out_req.method = (m_str == "OPTIONS") ? Method::Options : Method::Other;
            break;
        default:
            out_req.method = Method::Other;
            break;
    }
}

[[nodiscard]] inline bool same_bytes(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
}

void assign_query_if_changed(Request& out_req, std::string_view raw_query) {
    if (!out_req.query_params.empty() && same_bytes(out_req.raw_query, raw_query)) return;
    assign_if_changed(out_req.raw_query, raw_query);
    parse_query_string(out_req.raw_query, out_req.query_params);
}

void clear_query(Request& out_req) noexcept {
    out_req.raw_query.clear();
    out_req.query_params.clear();
}

bool assign_request_target(std::string_view target, Request& out_req) {
    if (plain_request_path(target)) [[likely]] {
        assign_if_changed(out_req.path, target);
        clear_query(out_req);
        return true;
    }
    for (unsigned char uc : target) {
        if (uc < 0x20u || uc == 0x7Fu) [[unlikely]] return false;
    }
    if (auto qpos = target.find('?'); qpos != std::string_view::npos) {
        std::string_view raw_p = target.substr(0, qpos);
        if (std::memchr(raw_p.data(), '%', raw_p.size()) == nullptr) [[likely]] {
            if (!is_valid_utf8_no_nul(raw_p)) [[unlikely]] return false;
            assign_if_changed(out_req.path, raw_p);
        } else {
            auto dec_path = url_decode(raw_p, false);
            if (!dec_path) return false;
            out_req.path = std::move(*dec_path);
        }
        assign_query_if_changed(out_req, target.substr(qpos + 1));
    } else {
        if (std::memchr(target.data(), '%', target.size()) == nullptr) [[likely]] {
            if (!is_valid_utf8_no_nul(target)) [[unlikely]] return false;
            assign_if_changed(out_req.path, target);
        } else {
            auto dec_path = url_decode(target, false);
            if (!dec_path) return false;
            out_req.path = std::move(*dec_path);
        }
        clear_query(out_req);
    }

    if (out_req.path.contains("/../") || out_req.path.ends_with("/..")) [[unlikely]] return false;
    return true;
}

std::optional<std::string> url_decode(std::string_view encoded, bool plus_as_space) {
#if defined(__x86_64__)
    // Ordinary long paths do not need a byte-at-a-time copy. Keep the
    // original decoder for any escape or query-space transformation.
    if (encoded.size() >= 64 && fsus::detail::has_avx2()) {
        const auto special = plus_as_space
            ? fsus::detail::find_any_avx2(encoded.data(), 0, encoded.size(), '%', '+')
            : fsus::detail::find_any_avx2(encoded.data(), 0, encoded.size(), '%');
        if (special == encoded.size()) {
            if (!is_valid_utf8_no_nul(encoded)) return std::nullopt;
            return std::string(encoded);
        }
    }
#endif
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        char c = encoded[i];
        if (c == '%') {
            if (i + 2 >= encoded.size()) return std::nullopt;
            int hi = hex(encoded[i + 1]);
            int lo = hex(encoded[i + 2]);
            if (hi < 0 || lo < 0) return std::nullopt;
            char decoded = static_cast<char>((hi << 4) | lo);
            if (decoded == '\0') return std::nullopt;
            out.push_back(decoded);
            i += 2;
        } else if (plus_as_space && c == '+') {
            out.push_back(' ');
        } else {
            if (c == '\0') return std::nullopt;
            out.push_back(c);
        }
    }
    if (!is_valid_utf8(out)) return std::nullopt;
    return out;
}

#if defined(__x86_64__)
__attribute__((target("avx2")))
static std::string html_escape_runs_avx2(std::string_view raw) {
    std::string out;
    std::size_t start = 0;
    auto emit = [&](std::size_t pos) {
        if (start == 0) out.reserve(raw.size() + 16);
        out.append(raw.data() + start, pos - start);
        switch (raw[pos]) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
        }
        start = pos + 1;
    };
    std::size_t i = 0;
    for (; raw.size() - i >= 32; i += 32) {
        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(raw.data() + i));
        const auto hit = _mm256_cmpeq_epi8(v, _mm256_set1_epi8('&')) |
                         _mm256_cmpeq_epi8(v, _mm256_set1_epi8('<')) |
                         _mm256_cmpeq_epi8(v, _mm256_set1_epi8('>')) |
                         _mm256_cmpeq_epi8(v, _mm256_set1_epi8('"')) |
                         _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\''));
        auto mask = static_cast<std::uint32_t>(_mm256_movemask_epi8(hit));
        while (mask != 0) {
            emit(i + std::countr_zero(mask));
            mask &= mask - 1;
        }
    }
    for (; i < raw.size(); ++i) {
        const char ch = raw[i];
        if (ch == '&' || ch == '<' || ch == '>' || ch == '"' || ch == '\'') emit(i);
    }
    if (start == 0) return std::string(raw);
    out.append(raw.data() + start, raw.size() - start);
    return out;
}

[[nodiscard]] static bool html_escape_use_avx512() noexcept {
    static const bool enabled = []() noexcept -> bool {
        unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
        if (__get_cpuid(0, &eax, &ebx, &ecx, &edx) &&
            ebx == 0x68747541u && edx == 0x69746e65u && ecx == 0x444d4163u) {
            return false;
        }
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx512f") != 0 && __builtin_cpu_supports("avx512bw") != 0;
    }();
    return enabled;
}

static void html_escape_emit(std::string& out, std::string_view raw, std::size_t& start, std::size_t pos) {
    if (start == 0) out.reserve(raw.size() + 16);
    out.append(raw.data() + start, pos - start);
    switch (raw[pos]) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
    }
    start = pos + 1;
}

__attribute__((target("avx512f,avx512bw,avx2")))
static std::string html_escape_runs_avx512(std::string_view raw) {
    std::string out;
    std::size_t start = 0;
    std::size_t i = 0;
    for (; raw.size() - i >= 64; i += 64) {
        const auto v = _mm512_loadu_si512(raw.data() + i);
        auto mask = _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('&')) |
                    _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('<')) |
                    _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('>')) |
                    _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('"')) |
                    _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('\''));
        while (mask != 0) {
            html_escape_emit(out, raw, start, i + static_cast<std::size_t>(std::countr_zero(mask)));
            mask &= mask - 1;
        }
    }
    for (; raw.size() - i >= 32; i += 32) {
        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(raw.data() + i));
        const auto hit = _mm256_cmpeq_epi8(v, _mm256_set1_epi8('&')) |
                         _mm256_cmpeq_epi8(v, _mm256_set1_epi8('<')) |
                         _mm256_cmpeq_epi8(v, _mm256_set1_epi8('>')) |
                         _mm256_cmpeq_epi8(v, _mm256_set1_epi8('"')) |
                         _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\''));
        auto mask = static_cast<std::uint32_t>(_mm256_movemask_epi8(hit));
        while (mask != 0) {
            html_escape_emit(out, raw, start, i + static_cast<std::size_t>(std::countr_zero(mask)));
            mask &= mask - 1;
        }
    }
    for (; i < raw.size(); ++i) {
        const char ch = raw[i];
        if (ch == '&' || ch == '<' || ch == '>' || ch == '"' || ch == '\'') html_escape_emit(out, raw, start, i);
    }
    _mm256_zeroupper();
    if (start == 0) return std::string(raw);
    out.append(raw.data() + start, raw.size() - start);
    return out;
}
#endif

std::string html_escape(std::string_view raw) {
#if defined(__x86_64__)
    if (raw.size() >= 256 && html_escape_use_avx512()) return html_escape_runs_avx512(raw);
    if (raw.size() >= 64 && fsus::detail::has_avx2()) return html_escape_runs_avx2(raw);
#endif
    std::string out;
    out.reserve(raw.size() + 16);
    for (char c : raw) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

namespace {

[[nodiscard]] inline int classify_fast_header(std::string_view name) noexcept {
    switch (name.size()) {
        case 4:
            if (ascii_iequals(name, "Host")) return 0;
            return -1;
        case 5:
            if (ascii_iequals(name, "Range")) return 1;
            return -1;
        case 6:
            if (ascii_iequals(name, "Cookie")) return 2;
            if (ascii_iequals(name, "Origin")) return 3;
            return -1;
        case 7:
            if (ascii_iequals(name, "Referer")) return 4;
            if (ascii_iequals(name, "Upgrade")) return 16;
            return -1;
        case 10:
            if (ascii_iequals(name, "User-Agent")) return 5;
            if (ascii_iequals(name, "Early-Data")) return 6;
            return -1;
        case 12:
            if (ascii_iequals(name, "Content-Type")) return 7;
            return -1;
        case 13:
            if (ascii_iequals(name, "If-None-Match")) return 8;
            if (ascii_iequals(name, "Authorization")) return 9;
            return -1;
        case 14:
            if (ascii_iequals(name, "Content-Length")) return 10;
            if (ascii_iequals(name, "Sec-Fetch-Site")) return 17;
            return -1;
        case 15:
            if (ascii_iequals(name, "Accept-Encoding")) return 11;
            if (ascii_iequals(name, "Accept-Language")) return 12;
            if (ascii_iequals(name, "X-Forwarded-For")) return 13;
            return -1;
        case 17:
            if (ascii_iequals(name, "X-Forwarded-Proto")) return 14;
            return -1;
        case 25:
            if (ascii_iequals(name, "X-Fsus-Client-Mutation-Id")) return 15;
            return -1;
        default:
            return -1;
    }
}

} // namespace

namespace {

// At most one wiped, idle allocation per receiving thread. A normal
// reservation can reuse it only at the matching geometric boundary.
thread_local std::variant<std::vector<std::uint8_t>, std::string> spare_upload;

template<class Storage>
void grow_upload(Storage& current, std::size_t need, std::size_t target) {
    if (target >= 64 * 1024) {
        auto* spare = std::get_if<Storage>(&spare_upload);
        // String capacities include implementation-specific allocation rounding.
        // Framed uploads must stay within the exact connection budget.
        constexpr std::size_t rounding = std::is_same_v<Storage, std::string> ? 63 : 0;
        if (spare && spare->capacity() >= need && spare->capacity() <= target + rounding) {
            spare->assign(current.begin(), current.end());
            current = std::move(*spare);
            return;
        }
    }
    current.reserve(target);
}

} // namespace

void OwnedBody::grow_data(Bytes& data, std::size_t need, std::size_t target) {
    grow_upload(data, need, target);
}

bool OwnedBody::try_adopt_spare_upload(std::size_t declared_len, std::size_t incoming_bytes) noexcept {
    auto* v = std::get_if<Bytes>(&storage_);
    if (!v || v->size() + incoming_bytes < 256 * 1024 || v->size() >= declared_len ||
        declared_len > 2 * 1024 * 1024 || v->capacity() >= declared_len) return false;
    auto* spare = std::get_if<Bytes>(&spare_upload);
    if (!spare || spare->capacity() != declared_len) return false;
    spare->assign(v->begin(), v->end());
    sec::secure_zero(v->data(), v->size());
    *v = std::move(*spare);
    return true;
}

void OwnedBody::grow_input(std::string& input, std::size_t need, std::size_t target) {
    grow_upload(input, need, target);
}

bool Http1UploadSlot::try_take(int fd, std::string& input, std::size_t limit) {
    // Never reserve on the strength of a Content-Length. This path moves
    // only a wiped allocation of the same size, after receiving body bytes.
    if (fd_ >= 0 || fd < 0 || input.size() < 256 * 1024 || input.size() >= limit ||
        limit > 2 * 1024 * 1024) return false;
    auto* spare = std::get_if<std::string>(&spare_upload);
    if (!spare || spare->capacity() < limit || spare->capacity() > limit + 63) return false;
    spare->assign(input.data(), input.size());
    sec::secure_zero(input.data(), input.size());
    input = std::move(*spare);
    fd_ = fd;
    return true;
}

void OwnedBody::recycle_large() noexcept {
    if (size() >= 64 * 1024 && capacity() <= 2 * 1024 * 1024 + 64) {
        std::visit([](auto& data) {
            sec::secure_zero(data.data(), data.size());
            data.clear();
        }, storage_);
        spare_upload = std::move(storage_);
    }
    storage_.emplace<Bytes>();
}

void Request::index_header_slot(std::string_view name, std::size_t idx) noexcept {
    const int slot = classify_fast_header(name);
    if (slot >= 0) set_fast_header_slot(static_cast<std::size_t>(slot), idx);
}

void Request::add_header(std::string&& name, std::string&& value) {
    const std::size_t idx = headers.size();
    index_header_slot(name, idx);
    headers.emplace_back(std::move(name), std::move(value));
}

void Request::add_header_sv(std::string_view name, std::string_view value) {
    const std::size_t idx = headers.size();
    index_header_slot(name, idx);
    headers.emplace_back(std::string(name), std::string(value));
}

std::optional<std::string_view> Request::header_slow(std::string_view name) const noexcept {
    for (const auto& h : headers) {
        if (ascii_iequals(h.name, name)) return h.value;
    }
    return std::nullopt;
}

std::optional<std::string_view> Request::header_indexed(std::string_view name) const noexcept {
    if (fast_hdr_indexed_) [[likely]] {
        const int slot = classify_fast_header(name);
        if (slot >= 0) {
            const auto entry = fast_headers_[static_cast<std::size_t>(slot)];
            if (entry.count && entry.first < headers.size()) return headers[entry.first].value;
            return std::nullopt;
        }
    }
    return header_slow(name);
}

bool Request::accepts_gzip() const noexcept {
    if (accepts_gzip_cached_ >= 0) [[likely]] {
        return accepts_gzip_cached_ != 0;
    }
    std::string_view sv;
    if (fast_hdr_indexed_) [[likely]] {
        const auto entry = fast_headers_[11];
        if (!entry.count || entry.first >= headers.size()) {
            accepts_gzip_cached_ = 0;
            return false;
        }
        sv = headers[entry.first].value;
    } else {
        auto ae = header("Accept-Encoding");
        if (!ae) {
            accepts_gzip_cached_ = 0;
            return false;
        }
        sv = *ae;
    }
    if (sv.empty()) {
        accepts_gzip_cached_ = 0;
        return false;
    }
    // Zero-loop fast path for standard browser/client Accept-Encoding strings
    if (sv == "gzip" || sv == "gzip, deflate" || sv == "gzip, deflate, br" ||
        sv == "gzip, deflate, br, zstd" || sv == "br, gzip" || sv == "zstd, br, gzip") [[likely]] {
        accepts_gzip_cached_ = 1;
        return true;
    }
    while (!sv.empty()) {
        auto comma = sv.find(',');
        std::string_view item = trim_ows(comma == std::string_view::npos ? sv : sv.substr(0, comma));
        std::string_view enc = item;
        bool rejected = false;
        if (auto semi = item.find(';'); semi != std::string_view::npos) {
            enc = trim_ows(item.substr(0, semi));
            const auto weight = trim_ows(item.substr(semi + 1));
            if (weight.size() >= 3 && ascii_iequals(weight.substr(0, 3), "q=0")) {
                const auto suffix = weight.substr(3);
                rejected = !suffix.starts_with('.') || suffix.find_first_not_of('0', 1) == std::string_view::npos;
            }
        }
        if (!rejected && (ascii_iequals(enc, "gzip") || ascii_iequals(enc, "x-gzip"))) {
            accepts_gzip_cached_ = 1;
            return true;
        }
        if (comma == std::string_view::npos) break;
        sv.remove_prefix(comma + 1);
    }
    accepts_gzip_cached_ = 0;
    return false;
}

Request::HeaderMatch Request::match_header_slow(std::string_view name) const noexcept {
    HeaderMatch match;
    for (const auto& h : headers) {
        if (ascii_iequals(h.name, name) && match.count++ == 0) match.first = h.value;
    }
    return match;
}

Request::HeaderMatch Request::match_header_indexed(std::string_view name) const noexcept {
    if (fast_hdr_indexed_) [[likely]] {
        if (const int slot = classify_fast_header(name); slot >= 0) {
            const auto entry = fast_headers_[static_cast<std::size_t>(slot)];
            if (entry.count && entry.first < headers.size()) return {headers[entry.first].value, entry.count};
            return {};
        }
    }
    return match_header_slow(name);
}

std::optional<std::string_view> Request::cookie(std::string_view name) const noexcept {
    return cookies.find(name);
}

std::optional<std::string_view> Request::route_param(std::string_view name) const noexcept {
    return route_params.find(name, path);
}

std::optional<std::int32_t> Request::route_i32(std::string_view name) const {
    auto sv = route_param(name);
    if (!sv || sv->empty()) return std::nullopt;
    std::int32_t val = 0;
    auto [ptr, ec] = std::from_chars(sv->data(), sv->data() + sv->size(), val);
    if (ec != std::errc{} || ptr != sv->data() + sv->size()) return std::nullopt;
    return val;
}

std::optional<std::string_view> Request::query_bounded(std::string_view name, std::size_t max_chars) const {
    std::optional<std::string_view> found;
    for (std::size_t i = 0; i < query_params.size(); ++i) {
        if (query_params.key(i, raw_query) == name) {
            const auto v = query_params.value(i, raw_query);
            if (found.has_value()) throw BadHttpRequestError("Duplicate query parameter.");
            if (utf8_codepoints(v) > max_chars) throw BadHttpRequestError("Query parameter exceeds length limit.");
            found = v;
        }
    }
    return found;
}

std::optional<std::string_view> Request::read_list_cursor() const {
    auto c = query_bounded("cursor", wire::layouts::ArticleListCursorMaxBytes);
    if (!c || c->empty()) return std::nullopt;
    if (!is_base64url_chars(*c)) throw PublicListError::invalid_cursor();
    return c;
}

std::optional<std::string_view> Request::read_search_cursor() const {
    auto c = query_bounded("cursor", wire::limits::PublicSearchCursorMaxBytes);
    if (!c || c->empty()) return std::nullopt;
    if (!is_base64url_chars(*c)) throw PublicSearchError::invalid_cursor();
    return c;
}

std::span<const std::uint8_t> Request::require_aeds_body(std::size_t max_bytes) const {
    auto ct = header("Content-Type");
    if (!ct.has_value()) throw BadHttpRequestError("Expected Content-Type: application/octet-stream.", 415);
    std::string_view media = *ct;
    if (auto semi = media.find(';'); semi != std::string_view::npos) media = media.substr(0, semi);
    media = trim_ows(media);
    if (!ascii_iequals(media, wire::Aeds::ContentType)) {
        throw BadHttpRequestError("Expected Content-Type: application/octet-stream.", 415);
    }
    if (body.size() < wire::Aeds::HeaderSize) {
        throw BadHttpRequestError("Truncated AEDS request frame.", 400);
    }
    if (body.size() > max_bytes) {
        throw BadHttpRequestError("AEDS request frame exceeds endpoint byte budget.", 413);
    }
    return body;
}

namespace {

[[nodiscard]] inline int classify_fast_response_header(std::string_view name) noexcept {
    switch (name.size()) {
        case 4:
            if (ascii_iequals(name, "Vary")) return static_cast<int>(Response::FastHeaderId::Vary);
            if (ascii_iequals(name, "ETag")) return static_cast<int>(Response::FastHeaderId::ETag);
            return -1;
        case 6:
            if (ascii_iequals(name, "Pragma")) return static_cast<int>(Response::FastHeaderId::Pragma);
            return -1;
        case 8:
            if (ascii_iequals(name, "Location")) return static_cast<int>(Response::FastHeaderId::Location);
            return -1;
        case 11:
            if (ascii_iequals(name, "Retry-After")) return static_cast<int>(Response::FastHeaderId::RetryAfter);
            if (ascii_iequals(name, "Incremental")) return static_cast<int>(Response::FastHeaderId::Incremental);
            return -1;
        case 12:
            if (ascii_iequals(name, "X-Robots-Tag")) return static_cast<int>(Response::FastHeaderId::XRobotsTag);
            return -1;
        case 13:
            if (ascii_iequals(name, "Cache-Control")) return static_cast<int>(Response::FastHeaderId::CacheControl);
            return -1;
        case 15:
            if (ascii_iequals(name, "Referrer-Policy")) return static_cast<int>(Response::FastHeaderId::ReferrerPolicy);
            return -1;
        case 16:
            if (ascii_iequals(name, "Content-Encoding")) return static_cast<int>(Response::FastHeaderId::ContentEncoding);
            if (ascii_iequals(name, "Content-Language")) return static_cast<int>(Response::FastHeaderId::ContentLanguage);
            return -1;
        case 19:
            if (ascii_iequals(name, wire::headers::SearchTotal)) return static_cast<int>(Response::FastHeaderId::SearchTotal);
            return -1;
        case 25:
            if (ascii_iequals(name, wire::headers::SearchIndexPages)) return static_cast<int>(Response::FastHeaderId::SearchIndexPages);
            static_assert(wire::headers::PrivateMediaWebp.size() == 25);
            if (ascii_iequals(name, wire::headers::PrivateMediaWebp)) return static_cast<int>(Response::FastHeaderId::PrivateMediaWebp);
            return -1;
        case 26:
            if (ascii_iequals(name, "X-Fsus-Search-Corpus-Delta")) return static_cast<int>(Response::FastHeaderId::SearchCorpusDelta);
            return -1;
        case 27:
            static_assert(wire::headers::PublicArticleMediaPresent.size() == 27);
            if (ascii_iequals(name, wire::headers::PublicArticleMediaPresent)) return static_cast<int>(Response::FastHeaderId::PublicArticleMediaPresent);
            static_assert(wire::headers::SearchCorpusDigest.size() == 27);
            if (ascii_iequals(name, wire::headers::SearchCorpusDigest)) return static_cast<int>(Response::FastHeaderId::SearchCorpusDigest);
            return -1;
        case 30:
            static_assert(wire::headers::SearchIndexGeneration.size() == 30);
            if (ascii_iequals(name, wire::headers::SearchIndexGeneration)) return static_cast<int>(Response::FastHeaderId::SearchIndexGeneration);
            static_assert(wire::headers::PrivateMediaResumable.size() == 30);
            if (ascii_iequals(name, wire::headers::PrivateMediaResumable)) return static_cast<int>(Response::FastHeaderId::PrivateMediaResumable);
            return -1;
        case 34:
            static_assert(wire::headers::SearchCorpusTargetDigest.size() == 34);
            if (ascii_iequals(name, wire::headers::SearchCorpusTargetDigest)) return static_cast<int>(Response::FastHeaderId::SearchCorpusTargetDigest);
            return -1;
        default:
            return -1;
    }
}

} // namespace

std::optional<std::string_view> Response::header(std::string_view name) const noexcept {
    const int fast_id = classify_fast_response_header(name);
    if (fast_id >= 0) {
        const auto target = static_cast<FastHeaderId>(fast_id);
        if (target == FastHeaderId::ETag) {
            if (etag_inline_len_ != 0) return fast_etag();
        } else if (is_digest_header(target)) {
            if (digest_inline_len_ != 0 && digest_inline_id_ == target) return fast_digest();
        } else {
            const std::uint32_t bit = 1u << static_cast<unsigned>(fast_id);
            if ((fast_header_mask_ & bit) != 0) {
                for (std::uint8_t i = 0; i < fast_header_count_; ++i) {
                    if (fast_headers_[i].id == target) return fast_headers_[i].value();
                }
            }
        }
    }
    for (const auto& h : headers) {
        if (ascii_iequals(h.name, name)) return h.value;
    }
    return std::nullopt;
}

void Response::set_fast_header(FastHeaderId fid, std::string_view value) {
    if (fid == FastHeaderId::ETag) {
        if (!value.empty() && value.size() <= kInlineEtagMaxVal) [[likely]] {
            if (etag_inline_len_ == 0 && !headers.empty()) {
                std::erase_if(headers, [&](const HeaderPair& h) { return ascii_iequals(h.name, "ETag"); });
            }
            std::memcpy(etag_inline_, value.data(), value.size());
            etag_inline_len_ = static_cast<std::uint8_t>(value.size());
            return;
        }
        etag_inline_len_ = 0;
    } else if (is_digest_header(fid)) {
        if (!value.empty() && value.size() <= kInlineDigestMaxVal) [[likely]] {
            if (digest_inline_len_ == 0 && !headers.empty()) {
                std::erase_if(headers, [&](const HeaderPair& h) {
                    return ascii_iequals(h.name, wire::headers::SearchCorpusDigest) ||
                           ascii_iequals(h.name, wire::headers::SearchCorpusTargetDigest);
                });
            }
            digest_inline_id_ = fid;
            std::memcpy(digest_inline_, value.data(), value.size());
            digest_inline_len_ = static_cast<std::uint8_t>(value.size());
            return;
        }
        digest_inline_len_ = 0;
        const std::string_view name = fast_header_name(fid);
        for (auto& h : headers) {
            if (ascii_iequals(h.name, name)) {
                h.value.assign(value);
                return;
            }
        }
        headers.push_back(HeaderPair{std::string(name), std::string(value)});
        return;
    } else {
        const std::uint32_t bit = 1u << static_cast<unsigned>(fid);
        if (value.size() <= kInlineFastHeaderMaxVal) [[likely]] {
            if ((fast_header_mask_ & bit) != 0) {
                for (std::uint8_t i = 0; i < fast_header_count_; ++i) {
                    if (fast_headers_[i].id == fid) {
                        if (!value.empty()) std::memcpy(fast_headers_[i].val, value.data(), value.size());
                        fast_headers_[i].len = static_cast<std::uint8_t>(value.size());
                        return;
                    }
                }
            }
            if (fast_header_count_ < kInlineFastHeaders) [[likely]] {
                if (!headers.empty()) {
                    const std::string_view name = fast_header_name(fid);
                    std::erase_if(headers, [&](const HeaderPair& h) { return ascii_iequals(h.name, name); });
                }
                auto& dst = fast_headers_[fast_header_count_++];
                dst.id = fid;
                if (!value.empty()) std::memcpy(dst.val, value.data(), value.size());
                dst.len = static_cast<std::uint8_t>(value.size());
                fast_header_mask_ |= bit;
                return;
            }
        }
        if ((fast_header_mask_ & bit) != 0) {
            for (std::uint8_t i = 0; i < fast_header_count_; ++i) {
                if (fast_headers_[i].id == fid) {
                    for (std::uint8_t j = i + 1; j < fast_header_count_; ++j) {
                        fast_headers_[j - 1] = fast_headers_[j];
                    }
                    --fast_header_count_;
                    fast_header_mask_ &= ~bit;
                    break;
                }
            }
        }
    }
    const std::string_view name = fast_header_name(fid);
    for (auto& h : headers) {
        if (ascii_iequals(h.name, name)) {
            h.value.assign(value);
            return;
        }
    }
    headers.push_back(HeaderPair{std::string(name), std::string(value)});
}

void Response::set_header(std::string_view name, std::string_view value) {
    const int fast_id = classify_fast_response_header(name);
    if (fast_id >= 0) {
        set_fast_header(static_cast<FastHeaderId>(fast_id), value);
        return;
    }
    for (auto& h : headers) {
        if (ascii_iequals(h.name, name)) {
            h.value.assign(value);
            return;
        }
    }
    headers.push_back(HeaderPair{std::string(name), std::string(value)});
}

void Response::remove_header(std::string_view name) {
    const int fast_id = classify_fast_response_header(name);
    if (fast_id >= 0) {
        const auto fid = static_cast<FastHeaderId>(fast_id);
        if (fid == FastHeaderId::ETag) {
            etag_inline_len_ = 0;
        } else if (is_digest_header(fid)) {
            if (digest_inline_id_ == fid) digest_inline_len_ = 0;
        } else {
            const std::uint32_t bit = 1u << static_cast<unsigned>(fast_id);
            if ((fast_header_mask_ & bit) != 0) {
                for (std::uint8_t i = 0; i < fast_header_count_; ++i) {
                    if (fast_headers_[i].id == fid) {
                        for (std::uint8_t j = i + 1; j < fast_header_count_; ++j) {
                            fast_headers_[j - 1] = fast_headers_[j];
                        }
                        --fast_header_count_;
                        fast_header_mask_ &= ~bit;
                        break;
                    }
                }
            }
        }
    }
    if (!headers.empty()) {
        std::erase_if(headers, [&](const HeaderPair& h) { return ascii_iequals(h.name, name); });
    }
}

void Response::add_set_cookie(std::string_view name, std::string_view value, const CookieOptions& opts) {
    std::string cookie_val = std::format("{}={}; Path={}", name, value, opts.path);
    if (opts.expires_unix_ms.has_value()) {
        cookie_val += "; Expires=" + format_http_date(*opts.expires_unix_ms);
    }
    if (opts.max_age_seconds.has_value()) {
        cookie_val += std::format("; Max-Age={}", *opts.max_age_seconds);
    }
    if (opts.http_only) cookie_val += "; HttpOnly";
    if (opts.secure) cookie_val += "; Secure";
    if (!opts.same_site.empty()) cookie_val += std::format("; SameSite={}", opts.same_site);
    headers.push_back(HeaderPair{"Set-Cookie", std::move(cookie_val)});
}

void Response::clear_cookie(std::string_view name, bool secure) {
    CookieOptions opts;
    opts.http_only = true;
    opts.secure = secure;
    opts.same_site = "Strict";
    opts.max_age_seconds = 0;
    opts.expires_unix_ms = 0;
    add_set_cookie(name, "", opts);
}

Response::Response(Response&& other) noexcept
    : status(other.status),
      content_type_kind_(other.content_type_kind_),
      fast_header_count_(other.fast_header_count_),
      fast_header_mask_(other.fast_header_mask_),
      etag_inline_len_(other.etag_inline_len_),
      digest_inline_len_(other.digest_inline_len_),
      digest_inline_id_(other.digest_inline_id_),
      headers(std::move(other.headers)),
      lifetime_guard(std::move(other.lifetime_guard)),
      rcu_pin(std::move(other.rcu_pin)),
      shared_body(other.shared_body),
      precompressed_gzip_body(other.precompressed_gzip_body),
      owned_body(std::move(other.owned_body)),
      allow_dynamic_gzip(other.allow_dynamic_gzip),
      worker_lane(other.worker_lane),
      use_static_security_headers(other.use_static_security_headers),
      cold_(std::move(other.cold_)) {
    for (std::uint8_t i = 0; i < fast_header_count_; ++i) {
        fast_headers_[i].id = other.fast_headers_[i].id;
        fast_headers_[i].len = other.fast_headers_[i].len;
        if (other.fast_headers_[i].len > 0) {
            std::memcpy(fast_headers_[i].val, other.fast_headers_[i].val, other.fast_headers_[i].len);
        }
    }
    if (etag_inline_len_ > 0) {
        std::memcpy(etag_inline_, other.etag_inline_, etag_inline_len_);
    }
    if (digest_inline_len_ > 0) {
        std::memcpy(digest_inline_, other.digest_inline_, digest_inline_len_);
    }
    other.fast_header_count_ = 0;
    other.fast_header_mask_ = 0;
    other.etag_inline_len_ = 0;
    other.digest_inline_len_ = 0;
}

Response& Response::operator=(Response&& other) noexcept {
    if (this != &other) {
        status = other.status;
        content_type_kind_ = other.content_type_kind_;
        fast_header_count_ = other.fast_header_count_;
        fast_header_mask_ = other.fast_header_mask_;
        etag_inline_len_ = other.etag_inline_len_;
        digest_inline_len_ = other.digest_inline_len_;
        digest_inline_id_ = other.digest_inline_id_;
        for (std::uint8_t i = 0; i < fast_header_count_; ++i) {
            fast_headers_[i].id = other.fast_headers_[i].id;
            fast_headers_[i].len = other.fast_headers_[i].len;
            if (other.fast_headers_[i].len > 0) {
                std::memcpy(fast_headers_[i].val, other.fast_headers_[i].val, other.fast_headers_[i].len);
            }
        }
        if (etag_inline_len_ > 0) {
            std::memcpy(etag_inline_, other.etag_inline_, etag_inline_len_);
        }
        if (digest_inline_len_ > 0) {
            std::memcpy(digest_inline_, other.digest_inline_, digest_inline_len_);
        }
        other.fast_header_count_ = 0;
        other.fast_header_mask_ = 0;
        other.etag_inline_len_ = 0;
        other.digest_inline_len_ = 0;
        headers = std::move(other.headers);
        lifetime_guard = std::move(other.lifetime_guard);
        rcu_pin = std::move(other.rcu_pin);
        shared_body = other.shared_body;
        precompressed_gzip_body = other.precompressed_gzip_body;
        owned_body = std::move(other.owned_body);
        allow_dynamic_gzip = other.allow_dynamic_gzip;
        worker_lane = other.worker_lane;
        use_static_security_headers = other.use_static_security_headers;
        cold_ = std::move(other.cold_);
    }
    return *this;
}

Response::Response(const Response& other)
    : status(other.status),
      content_type_kind_(other.content_type_kind_),
      fast_header_count_(other.fast_header_count_),
      fast_header_mask_(other.fast_header_mask_),
      etag_inline_len_(other.etag_inline_len_),
      digest_inline_len_(other.digest_inline_len_),
      digest_inline_id_(other.digest_inline_id_),
      headers(other.headers),
      lifetime_guard(other.lifetime_guard ? other.lifetime_guard : other.rcu_pin.clone_shared()),
      shared_body(other.shared_body),
      precompressed_gzip_body(other.precompressed_gzip_body),
      owned_body(other.owned_body),
      allow_dynamic_gzip(other.allow_dynamic_gzip),
      worker_lane(other.worker_lane),
      use_static_security_headers(other.use_static_security_headers) {
    if (other.cold_) {
        auto c = std::make_unique<ColdExt>();
        c->custom_content_type = other.cold_->custom_content_type;
        c->deferred_registration = other.cold_->deferred_registration;
        c->deferred_work = other.cold_->deferred_work;
        c->deferred_resume_inline = other.cold_->deferred_resume_inline;
        c->deferred_post_inline = other.cold_->deferred_post_inline;
        if (other.cold_->sendfile_fd.valid()) {
            c->sendfile_fd = other.cold_->sendfile_fd.duplicate();
        }
        c->sendfile_offset = other.cold_->sendfile_offset;
        c->sendfile_length = other.cold_->sendfile_length;
        c->sendfile_burst_bytes = other.cold_->sendfile_burst_bytes;
        c->sendfile_pace_bytes_per_sec = other.cold_->sendfile_pace_bytes_per_sec;
        c->sendfile_still_valid = other.cold_->sendfile_still_valid;
        cold_ = std::move(c);
    }
    for (std::uint8_t i = 0; i < fast_header_count_; ++i) {
        fast_headers_[i].id = other.fast_headers_[i].id;
        fast_headers_[i].len = other.fast_headers_[i].len;
        if (other.fast_headers_[i].len > 0) {
            std::memcpy(fast_headers_[i].val, other.fast_headers_[i].val, other.fast_headers_[i].len);
        }
    }
    if (etag_inline_len_ > 0) {
        std::memcpy(etag_inline_, other.etag_inline_, etag_inline_len_);
    }
    if (digest_inline_len_ > 0) {
        std::memcpy(digest_inline_, other.digest_inline_, digest_inline_len_);
    }
}

Response& Response::operator=(const Response& other) {
    if (this != &other) {
        Response tmp(other);
        *this = std::move(tmp);
    }
    return *this;
}

void Response::set_no_store() {
    set_fast_header(FastHeaderId::CacheControl, "no-store");
}

Response Response::aeds_owned(std::vector<std::uint8_t> frame, int status_code) {
    Response r;
    r.status = status_code;
    r.owned_body = std::move(frame);
    return r;
}

Response Response::aeds_shared(std::shared_ptr<const void> guard, std::span<const std::uint8_t> frame, int status_code) {
    Response r;
    r.status = status_code;
    r.lifetime_guard = std::move(guard);
    r.shared_body = frame;
    return r;
}

Response Response::aeds_shared_pinned(RcuBorrowPin pin, std::span<const std::uint8_t> frame, int status_code) {
    Response r;
    r.status = status_code;
    r.rcu_pin = std::move(pin);
    r.shared_body = frame;
    return r;
}

Response Response::aeds_shared_gz(
    std::shared_ptr<const void> guard,
    std::span<const std::uint8_t> frame,
    std::span<const std::uint8_t> gzip_frame,
    int status_code) {
    Response r;
    r.status = status_code;
    r.lifetime_guard = std::move(guard);
    r.shared_body = frame;
    r.precompressed_gzip_body = gzip_frame;
    return r;
}

Response Response::aeds_shared_gz_pinned(
    RcuBorrowPin pin,
    std::span<const std::uint8_t> frame,
    std::span<const std::uint8_t> gzip_frame,
    int status_code) {
    Response r;
    r.status = status_code;
    r.rcu_pin = std::move(pin);
    r.shared_body = frame;
    r.precompressed_gzip_body = gzip_frame;
    return r;
}

Response Response::aeds_empty_success() {
    return aeds_shared({}, wire::Aeds::empty_success_frame_view(), 200);
}

Response Response::aeds_error(int status_code, std::string_view message, std::string_view details, std::string_view trace_id) {
    auto r = aeds_owned(wire::Aeds::encode_error(status_code, message, details, trace_id), status_code);
    r.set_no_store();
    return r;
}

Response Response::text(std::string body_text, int status_code, std::string_view media_type) {
    Response r;
    r.status = status_code;
    r.set_content_type(media_type);
    r.owned_body.adopt(std::move(body_text));
    return r;
}

Response Response::html_shared(std::shared_ptr<const void> guard, std::span<const std::uint8_t> html_utf8, int status_code) {
    Response r;
    r.status = status_code;
    r.content_type_kind_ = ContentTypeKind::Html;
    r.lifetime_guard = std::move(guard);
    r.shared_body = html_utf8;
    return r;
}

Response Response::html_shared_pinned(RcuBorrowPin pin, std::span<const std::uint8_t> html_utf8, int status_code) {
    Response r;
    r.status = status_code;
    r.content_type_kind_ = ContentTypeKind::Html;
    r.rcu_pin = std::move(pin);
    r.shared_body = html_utf8;
    return r;
}

Response Response::html_shared_gz(
    std::shared_ptr<const void> guard,
    std::span<const std::uint8_t> html_utf8,
    std::span<const std::uint8_t> gzip_html,
    int status_code) {
    Response r;
    r.status = status_code;
    r.content_type_kind_ = ContentTypeKind::Html;
    r.lifetime_guard = std::move(guard);
    r.shared_body = html_utf8;
    r.precompressed_gzip_body = gzip_html;
    return r;
}

Response Response::html_shared_gz_pinned(
    RcuBorrowPin pin,
    std::span<const std::uint8_t> html_utf8,
    std::span<const std::uint8_t> gzip_html,
    int status_code) {
    Response r;
    r.status = status_code;
    r.content_type_kind_ = ContentTypeKind::Html;
    r.rcu_pin = std::move(pin);
    r.shared_body = html_utf8;
    r.precompressed_gzip_body = gzip_html;
    return r;
}

Response Response::bytes_owned(OwnedBody data, std::string_view media_type, int status_code) {
    Response r;
    r.status = status_code;
    r.set_content_type(media_type);
    r.owned_body = std::move(data);
    return r;
}

std::shared_ptr<const std::vector<std::uint8_t>> WebSocketConnection::encode_binary_frame(std::span<const std::uint8_t> payload) {
    auto frm = std::make_shared<std::vector<std::uint8_t>>();
    frm->reserve(10 + payload.size());
    frm->push_back(0x82u);
    if (payload.size() < 126) {
        frm->push_back(static_cast<std::uint8_t>(payload.size()));
    } else if (payload.size() <= 0xFFFFu) {
        frm->push_back(126);
        std::uint8_t len2[2];
        write_u16_be(len2, static_cast<std::uint16_t>(payload.size()));
        frm->insert(frm->end(), len2, len2 + 2);
    } else {
        frm->push_back(127);
        std::uint8_t len8[8];
        write_u64_be(len8, static_cast<std::uint64_t>(payload.size()));
        frm->insert(frm->end(), len8, len8 + 8);
    }
    if (!payload.empty()) {
        frm->insert(frm->end(), payload.begin(), payload.end());
    }
    return frm;
}

// =============================================================================
// Compiled O(1) Static-Hash + Segment Radix Trie Router (zero heap alloc per match)
// =============================================================================
namespace {

using TransparentStrHash = TransparentStringHash;

enum class RouteParamConstraint : std::uint8_t { Any = 0, Int32 = 1, Int64 = 2, Guid = 3 };

struct RouteSegSpec {
    bool is_param = false;
    std::string literal;
    std::string prefix;
    std::string param_name;
    std::string suffix;
    RouteParamConstraint constraint = RouteParamConstraint::Any;
    int specificity = 0;

    bool same_pattern(const RouteSegSpec& o) const noexcept {
        return is_param == o.is_param && literal == o.literal && prefix == o.prefix &&
               param_name == o.param_name && suffix == o.suffix && constraint == o.constraint;
    }
};

constexpr std::size_t kMaxRouteSegments = 16;

inline std::size_t split_path_segments_stack(std::string_view path, std::array<std::string_view, kMaxRouteSegments>& out) noexcept {
    const char* p = path.data();
    const char* const end = p + path.size();
    std::size_t count = 0;
    while (p < end) {
        while (p < end && *p == '/') ++p;
        if (p >= end) break;
        if (count >= kMaxRouteSegments) [[unlikely]] return kMaxRouteSegments + 1;
        const char* start = p;
        while (p < end && *p != '/') ++p;
        out[count++] = std::string_view(start, static_cast<std::size_t>(p - start));
    }
    return count;
}

RouteSegSpec parse_seg_spec(std::string_view raw) {
    RouteSegSpec spec;
    auto lb = raw.find('{');
    auto rb = raw.find('}', lb == std::string_view::npos ? 0 : lb);
    if (lb == std::string_view::npos || rb == std::string_view::npos) {
        spec.is_param = false;
        spec.literal = std::string(raw);
        spec.specificity = 10;
        return spec;
    }
    spec.is_param = true;
    spec.prefix = std::string(raw.substr(0, lb));
    spec.suffix = std::string(raw.substr(rb + 1));
    spec.specificity = (!spec.prefix.empty() || !spec.suffix.empty()) ? 3 : 1;
    std::string_view inside = raw.substr(lb + 1, rb - lb - 1);
    if (auto col = inside.find(':'); col != std::string_view::npos) {
        spec.param_name = std::string(inside.substr(0, col));
        std::string_view c = inside.substr(col + 1);
        if (c == "int") { spec.constraint = RouteParamConstraint::Int32; spec.specificity += 1; }
        else if (c == "long") { spec.constraint = RouteParamConstraint::Int64; spec.specificity += 1; }
        else if (c == "guid") { spec.constraint = RouteParamConstraint::Guid; spec.specificity += 1; }
    } else {
        spec.param_name = std::string(inside);
    }
    return spec;
}

[[gnu::noinline]] bool validate_int32_sv_slow(std::string_view sv) noexcept {
    std::int32_t v = 0;
    auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    return ec == std::errc{} && p == sv.data() + sv.size();
}

[[gnu::noinline]] bool validate_int64_sv_slow(std::string_view sv) noexcept {
    std::int64_t v = 0;
    auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    return ec == std::errc{} && p == sv.data() + sv.size();
}

[[gnu::noinline]] bool validate_guid_sv_slow(std::string_view sv) noexcept {
    return Uuid::parse(sv).has_value();
}

[[nodiscard]] [[gnu::always_inline]] inline bool all_ascii_digits4(std::uint32_t w) noexcept {
    const std::uint32_t w7 = w & 0x7F7F7F7FU;
    return ((w | (w7 + 0x46464646U) | ~(w7 + 0x50505050U)) & 0x80808080U) == 0U;
}

[[nodiscard]] [[gnu::always_inline]] inline bool all_ascii_digits8(std::uint64_t w) noexcept {
    const std::uint64_t w7 = w & 0x7F7F7F7F7F7F7F7FULL;
    return ((w | (w7 + 0x4646464646464646ULL) | ~(w7 + 0x5050505050505050ULL)) & 0x8080808080808080ULL) == 0ULL;
}

[[nodiscard]] [[gnu::always_inline]] inline bool validate_int32_sv(std::string_view sv) noexcept {
    const std::size_t n = sv.size();
    if (n == 0) return false;
    const char* const p = sv.data();
    if (n <= 9 && p[0] != '-') [[likely]] {
        if (n >= 4) [[likely]] {
            if (n >= 8) {
                std::uint64_t w0;
                std::memcpy(&w0, p, 8);
                return all_ascii_digits8(w0) && (n == 8 || static_cast<unsigned char>(p[8] - '0') <= 9u);
            }
            std::uint32_t w0, w1;
            std::memcpy(&w0, p, 4);
            std::memcpy(&w1, p + n - 4, 4);
            return all_ascii_digits4(w0) && all_ascii_digits4(w1);
        }
        for (std::size_t i = 0; i < n; ++i) {
            if (static_cast<unsigned char>(p[i] - '0') > 9u) return false;
        }
        return true;
    }
    return validate_int32_sv_slow(sv);
}

[[nodiscard]] [[gnu::always_inline]] inline bool validate_int64_sv(std::string_view sv) noexcept {
    const std::size_t n = sv.size();
    if (n == 0) return false;
    const char* const p = sv.data();
    if (n <= 18 && p[0] != '-') [[likely]] {
        if (n >= 8) {
            std::size_t i = 0;
            for (; i + 8 <= n; i += 8) {
                std::uint64_t w;
                std::memcpy(&w, p + i, 8);
                if (!all_ascii_digits8(w)) return false;
            }
            if (i < n) {
                std::uint64_t w;
                std::memcpy(&w, p + n - 8, 8);
                if (!all_ascii_digits8(w)) return false;
            }
            return true;
        }
        if (n >= 4) {
            std::uint32_t w0, w1;
            std::memcpy(&w0, p, 4);
            std::memcpy(&w1, p + n - 4, 4);
            return all_ascii_digits4(w0) && all_ascii_digits4(w1);
        }
        for (std::size_t i = 0; i < n; ++i) {
            if (static_cast<unsigned char>(p[i] - '0') > 9u) return false;
        }
        return true;
    }
    return validate_int64_sv_slow(sv);
}

[[nodiscard]] inline bool url_decode_noexcept_check_and_buf(
    std::string_view encoded,
    std::span<char> dst,
    std::size_t& out_len) noexcept {
    auto hex = [](char c) noexcept -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out_len = 0;
    const bool fit = encoded.size() <= dst.size();
#if defined(__x86_64__)
    if (encoded.size() >= 64 && fsus::detail::has_avx2() &&
        fsus::detail::find_any_avx2(encoded.data(), 0, encoded.size(), '%') == encoded.size() &&
        is_valid_utf8_no_nul(encoded)) {
        out_len = encoded.size();
        if (fit) std::memcpy(dst.data(), encoded.data(), out_len);
        return true;
    }
#endif
    // Streaming RFC 3629 UTF-8 state when input exceeds stack buffer
    std::uint8_t utf8_buf[4]{};
    std::size_t utf8_have = 0;
    std::size_t utf8_need = 0;

    for (std::size_t i = 0; i < encoded.size(); ++i) {
        char c = encoded[i];
        char decoded = c;
        if (c == '%') {
            if (i + 2 >= encoded.size()) return false;
            int hi = hex(encoded[i + 1]);
            int lo = hex(encoded[i + 2]);
            if (hi < 0 || lo < 0) return false;
            decoded = static_cast<char>((hi << 4) | lo);
            i += 2;
        }
        if (decoded == '\0') return false;
        if (fit) {
            dst[out_len++] = decoded;
        } else {
            ++out_len;
            const auto b = static_cast<std::uint8_t>(decoded);
            if (utf8_need == 0) {
                if (b < 0x80) continue;
                if (b >= 0xC2 && b <= 0xDF) { utf8_buf[0] = b; utf8_have = 1; utf8_need = 2; }
                else if (b >= 0xE0 && b <= 0xEF) { utf8_buf[0] = b; utf8_have = 1; utf8_need = 3; }
                else if (b >= 0xF0 && b <= 0xF4) { utf8_buf[0] = b; utf8_have = 1; utf8_need = 4; }
                else return false;
            } else {
                if ((b & 0xC0) != 0x80) return false;
                utf8_buf[utf8_have++] = b;
                if (utf8_have == utf8_need) {
                    if (!is_valid_utf8(std::span<const std::uint8_t>(utf8_buf, utf8_need))) return false;
                    utf8_have = 0;
                    utf8_need = 0;
                }
            }
        }
    }
    if (fit) {
        return out_len > 0 && is_valid_utf8(std::string_view(dst.data(), out_len));
    }
    return out_len > 0 && utf8_need == 0;
}

[[nodiscard]] inline bool eq_bytes_fast(const char* a, const char* b, std::size_t n) noexcept {
    if (n >= 16) {
        if (n <= 32) [[likely]] {
            std::uint64_t a0, b0, a1, b1, a2, b2, a3, b3;
            std::memcpy(&a0, a, 8);
            std::memcpy(&b0, b, 8);
            std::memcpy(&a1, a + 8, 8);
            std::memcpy(&b1, b + 8, 8);
            std::memcpy(&a2, a + n - 16, 8);
            std::memcpy(&b2, b + n - 16, 8);
            std::memcpy(&a3, a + n - 8, 8);
            std::memcpy(&b3, b + n - 8, 8);
            return ((a0 ^ b0) | (a1 ^ b1) | (a2 ^ b2) | (a3 ^ b3)) == 0;
        }
        return std::memcmp(a, b, n) == 0;
    }
    if (n >= 8) {
        std::uint64_t a0, b0, a1, b1;
        std::memcpy(&a0, a, 8);
        std::memcpy(&b0, b, 8);
        std::memcpy(&a1, a + n - 8, 8);
        std::memcpy(&b1, b + n - 8, 8);
        return ((a0 ^ b0) | (a1 ^ b1)) == 0;
    }
    if (n >= 4) {
        std::uint32_t a0, b0, a1, b1;
        std::memcpy(&a0, a, 4);
        std::memcpy(&b0, b, 4);
        std::memcpy(&a1, a + n - 4, 4);
        std::memcpy(&b1, b + n - 4, 4);
        return ((a0 ^ b0) | (a1 ^ b1)) == 0;
    }
    if (n >= 2) {
        std::uint16_t a0, b0;
        std::memcpy(&a0, a, 2);
        std::memcpy(&b0, b, 2);
        return a0 == b0 && a[n - 1] == b[n - 1];
    }
    return n == 0 || a[0] == b[0];
}

[[nodiscard]] [[gnu::always_inline]] inline std::uint32_t hash_route_sv(const char* p, std::size_t n) noexcept {
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    std::uint32_t h = static_cast<std::uint32_t>(n);
    while (n >= 8) {
        std::uint64_t w;
        std::memcpy(&w, p, 8);
        h = __crc32cd(h, w);
        p += 8;
        n -= 8;
    }
    if (n >= 4) {
        std::uint32_t w;
        std::memcpy(&w, p, 4);
        h = __crc32cw(h, w);
        p += 4;
        n -= 4;
    }
    if (n >= 2) {
        std::uint16_t w;
        std::memcpy(&w, p, 2);
        h = __crc32ch(h, w);
        p += 2;
        n -= 2;
    }
    if (n != 0) h = __crc32cb(h, static_cast<std::uint8_t>(*p));
    return h;
#elif defined(__SSE4_2__)
    std::uint64_t h = n;
    while (n >= 8) {
        std::uint64_t w;
        std::memcpy(&w, p, 8);
        h = _mm_crc32_u64(h, w);
        p += 8;
        n -= 8;
    }
    if (n >= 4) {
        std::uint32_t w;
        std::memcpy(&w, p, 4);
        h = _mm_crc32_u32(static_cast<std::uint32_t>(h), w);
        p += 4;
        n -= 4;
    }
    while (n-- != 0) h = _mm_crc32_u8(static_cast<std::uint32_t>(h), static_cast<std::uint8_t>(*p++));
    return static_cast<std::uint32_t>(h);
#else
    return static_cast<std::uint32_t>(TransparentStrHash{}(std::string_view(p, n)));
#endif
}

[[gnu::always_inline]] inline void write_params_1_fast(
    RouteParams& out_params,
    std::string_view path,
    std::string_view n0,
    std::string_view v0) {
    out_params.assign_path_slice(n0, path, v0);
}

// Subtraction-based zero detection may propagate a borrow into an adjacent
// byte equal to one. A reverse search needs an exact mask, not merely a
// reliable indication that some byte is zero.
[[nodiscard]] constexpr std::uint64_t route_zero_byte_mask(std::uint64_t value) noexcept {
    constexpr std::uint64_t low7 = 0x7F7F7F7F7F7F7F7FULL;
    return ~(((value & low7) + low7) | value | low7) & 0x8080808080808080ULL;
}
static_assert([] {
    for (unsigned lane = 0; lane < 8; ++lane) {
        for (unsigned byte = 0; byte < 256; ++byte) {
            const auto shift = lane * 8;
            const auto value = (0x0101010101010101ULL & ~(0xFFULL << shift)) |
                               (std::uint64_t{byte} << shift);
            const auto expected = byte == 0 ? (0x80ULL << shift) : 0;
            if (route_zero_byte_mask(value) != expected) return false;
        }
    }
    return true;
}());

#if defined(__x86_64__) && !defined(__AVX2__)
__attribute__((target("avx2")))
inline const char* find_last_slash_avx2(const char* p0, const char*& cur) noexcept {
    const __m256i slash = _mm256_set1_epi8('/');
    while (cur - p0 >= 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cur - 32));
        const unsigned mask = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, slash)));
        if (mask != 0) {
            const char* hit = (cur - 32) + (31u - static_cast<unsigned>(std::countl_zero(mask)));
            _mm256_zeroupper();
            return hit;
        }
        cur -= 32;
    }
    _mm256_zeroupper();
    return nullptr;
}
#endif

[[nodiscard]] [[gnu::always_inline]] inline const char* find_last_slash_fast(const char* p0, std::size_t len) noexcept {
    // Caller guarantees len >= 2, p0[0] == '/', p0[len - 1] != '/'.
    const char* cur = p0 + len - 1;
#if defined(__x86_64__) && !defined(__AVX2__)
    if (len >= 32 && fsus::detail::has_avx2()) {
        if (const char* hit = find_last_slash_avx2(p0, cur)) return hit;
    }
#endif
#if defined(__aarch64__) || defined(__ARM_NEON)
    if (len >= 17) [[likely]] {
        const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(cur - 16));
        const uint8x16_t eq = vceqq_u8(v, vdupq_n_u8('/'));
        const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
        if (mask != 0) [[likely]] {
            return (cur - 1) - (static_cast<std::size_t>(std::countl_zero(mask)) >> 2);
        }
        cur -= 16;
    }
#elif defined(__SSE2__)
    while (cur - p0 >= 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cur - 16));
        const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8('/'))));
        if (mask != 0) [[likely]] {
            return (cur - 16) + (31u - static_cast<unsigned>(std::countl_zero(mask)));
        }
        cur -= 16;
    }
#endif
    if (cur - p0 >= 8) [[likely]] {
        constexpr std::uint64_t kSlashMask = 0x2F2F2F2F2F2F2F2FULL;
        while (cur - p0 >= 8) {
            std::uint64_t w;
            std::memcpy(&w, cur - 8, 8);
            const std::uint64_t x = w ^ kSlashMask;
            const std::uint64_t hits = route_zero_byte_mask(x);
            if (hits != 0) [[likely]] {
                if constexpr (std::endian::native == std::endian::little) {
                    return (cur - 1) - (static_cast<std::size_t>(std::countl_zero(hits)) >> 3);
                } else {
                    return (cur - 1) - (static_cast<std::size_t>(std::countr_zero(hits)) >> 3);
                }
            }
            cur -= 8;
        }
    }
    while (cur > p0 && *cur != '/') --cur;
    return cur;
}

[[nodiscard]] [[gnu::always_inline]] inline bool has_percent_fast(const char* p, std::size_t n) noexcept {
    if (n > 32) [[unlikely]] return std::memchr(p, '%', n) != nullptr;
    for (std::size_t i = 0; i < n; ++i) {
        if (p[i] == '%') [[unlikely]] return true;
    }
    return false;
}

// Returns 1 on direct match (no % decoding needed), 0 on definite mismatch, -1 if % decoding is required.
[[nodiscard]] [[gnu::always_inline]] inline int match_param_parts_direct(
    const char* pre_data, std::size_t pre_len,
    const char* suf_data, std::size_t suf_len,
    RouteParamConstraint constraint,
    std::string_view actual,
    std::string_view& out_mid) noexcept {
    if (actual.size() <= pre_len + suf_len) return 0;
    if (pre_len > 0 && !eq_bytes_fast(actual.data(), pre_data, pre_len)) return 0;
    if (suf_len > 0 && !eq_bytes_fast(actual.data() + actual.size() - suf_len, suf_data, suf_len)) return 0;

    const std::string_view mid(actual.data() + pre_len, actual.size() - pre_len - suf_len);
    out_mid = mid;
    if (constraint == RouteParamConstraint::Int32) {
        if (validate_int32_sv(mid)) [[likely]] return 1;
        return has_percent_fast(mid.data(), mid.size()) ? -1 : 0;
    }
    if (constraint == RouteParamConstraint::Int64) {
        if (validate_int64_sv(mid)) [[likely]] return 1;
        return has_percent_fast(mid.data(), mid.size()) ? -1 : 0;
    }
    if (constraint == RouteParamConstraint::Guid) {
        if (validate_guid_sv_slow(mid)) [[likely]] return 1;
        return has_percent_fast(mid.data(), mid.size()) ? -1 : 0;
    }
    return has_percent_fast(mid.data(), mid.size()) ? -1 : 1;
}

// Returns 1 on direct match (no % decoding needed), 0 on definite mismatch, -1 if % decoding is required.
[[nodiscard]] inline int match_segment_direct(
    const RouteSegSpec& spec,
    std::string_view actual,
    std::string_view& out_mid) noexcept {
    if (!spec.is_param) {
        return (actual.size() == spec.literal.size() &&
                eq_bytes_fast(actual.data(), spec.literal.data(), actual.size())) ? 1 : 0;
    }
    return match_param_parts_direct(
        spec.prefix.data(), spec.prefix.size(),
        spec.suffix.data(), spec.suffix.size(),
        spec.constraint, actual, out_mid);
}

[[nodiscard]] inline bool match_segment_noexcept(
    const RouteSegSpec& spec,
    std::string_view actual) noexcept {
    std::string_view mid;
    const int d = match_segment_direct(spec, actual, mid);
    if (d >= 0) [[likely]] return d == 1;

    std::array<char, 1024> stack_buf;
    std::size_t dec_len = 0;
    if (!url_decode_noexcept_check_and_buf(mid, stack_buf, dec_len)) return false;
    if (mid.size() > stack_buf.size()) {
        return spec.constraint == RouteParamConstraint::Any;
    }
    const std::string_view val_sv(stack_buf.data(), dec_len);
    if (spec.constraint == RouteParamConstraint::Int32) return validate_int32_sv(val_sv);
    if (spec.constraint == RouteParamConstraint::Int64) return validate_int64_sv(val_sv);
    if (spec.constraint == RouteParamConstraint::Guid) return Uuid::parse(val_sv).has_value();
    return true;
}

[[nodiscard]] inline bool match_segment_decoded_slow(
    const RouteSegSpec& spec,
    std::string_view mid,
    std::string_view* out_view,
    std::string* decoded_out) {
    auto decoded = url_decode(mid, false);
    if (!decoded || decoded->empty()) return false;
    const std::string_view val_sv = *decoded;
    if (spec.constraint == RouteParamConstraint::Int32) {
        if (!validate_int32_sv(val_sv)) return false;
    } else if (spec.constraint == RouteParamConstraint::Int64) {
        if (!validate_int64_sv(val_sv)) return false;
    } else if (spec.constraint == RouteParamConstraint::Guid) {
        if (!Uuid::parse(val_sv).has_value()) return false;
    }
    if (decoded_out) {
        *decoded_out = std::move(*decoded);
        if (out_view) *out_view = *decoded_out;
    }
    return true;
}

void collect_allowed(const std::array<bool, 7>& present, Router::AllowedMethods& out) noexcept {
    for (std::size_t m = 0; m < 7; ++m) {
        if (present[m]) {
            const auto mm = static_cast<Method>(m);
            bool seen = false;
            for (std::size_t i = 0; i < out.size(); ++i) {
                if (out[i] == mm) { seen = true; break; }
            }
            if (!seen) out.push_back(mm);
        }
    }
}

} // namespace

struct Router::CompiledWsRoute {
    std::string exact_path;
    bool has_params = false;
    std::vector<RouteSegSpec> segs;
    WebSocketHandler handler;
    bool admin_only = false;
};

struct Router::Node {
    struct MethodEntry {
        bool present = false;
        RouteHandler handler;
        RouteMetadata meta{};
    };
    struct EndpointLeaf {
        std::array<MethodEntry, 7> methods{};
        bool any_method = false;
    };
    struct TrieNode {
        struct LitChild {
            std::string literal;
            std::uint16_t len = 0;
            char first_ch = 0;
            std::unique_ptr<TrieNode> child;
        };
        struct ParamChild {
            RouteSegSpec spec;
            std::unique_ptr<TrieNode> child;
        };
        std::vector<LitChild> literal_children;
        std::vector<ParamChild> param_children;
        std::unique_ptr<EndpointLeaf> leaf;

        EndpointLeaf& ensure_leaf() {
            if (!leaf) leaf = std::make_unique<EndpointLeaf>();
            return *leaf;
        }

        [[nodiscard]] inline TrieNode* find_literal(std::string_view seg) const noexcept {
            const std::size_t n = seg.size();
            if (n == 0) return nullptr;
            const char f = seg[0];
            for (const auto& lc : literal_children) {
                if (lc.len == n && lc.first_ch == f && eq_bytes_fast(lc.literal.data(), seg.data(), n)) {
                    return lc.child.get();
                }
            }
            return nullptr;
        }
    };

    struct ExactSlot {
        std::uint32_t hash = 0;
        bool occupied = false;
        std::string path;
        EndpointLeaf leaf;
    };
    std::vector<ExactSlot> exact_slots;
    std::size_t exact_mask = 0;
    std::size_t exact_count = 0;
    std::uint64_t exact_len_mask = 0;

    // O(1) direct jump tables for canonical 1-, 2-, and 3-segment parameterized tail routes.
    // Descends past nodes that have both literal and param children because DFS always prefers
    // literal children before param children at every trie level.
    static constexpr std::size_t kMaxTailAlts = 2;
    struct TailAlt {
        const RouteSegSpec* spec = nullptr;
        const EndpointLeaf* leaf = nullptr;
    };
    struct alignas(64) TailSlot {
        std::uint32_t hash = 0;
        std::uint16_t prefix_len = 0;
        std::uint8_t alt_count = 0;
        std::uint8_t occupied = 0;
        const char* prefix_data = nullptr;
        std::array<TailAlt, kMaxTailAlts> alts{};
        const char* alt0_suffix_data = nullptr;
        std::uint16_t alt0_prefix_len = 0;
        std::uint16_t alt0_suffix_len = 0;
        RouteParamConstraint alt0_constraint = RouteParamConstraint::Any;
        std::uint8_t pad_[3]{};
    };
    static_assert(sizeof(TailSlot) == 64);
    std::deque<std::string> tail_prefix_pool;
    std::vector<TailSlot> tail_slots;
    std::size_t tail_mask = 0;
    std::size_t tail_count = 0;
    std::uint64_t tail_len_mask = 0;

    // 2-segment param+param tail: prefix/{p0}/{p1} (e.g. /api/binary/article/list/home/{page:int}/{size:int}.aeds)
    struct Tail2ParamSlot {
        std::size_t hash = 0;
        std::string prefix;
        const RouteSegSpec* spec0 = nullptr;
        const RouteSegSpec* spec1 = nullptr;
        const EndpointLeaf* leaf = nullptr;
        bool occupied = false;
    };
    std::vector<Tail2ParamSlot> tail2_param_slots;
    std::size_t tail2_param_mask = 0;
    std::size_t tail2_param_count = 0;
    std::uint64_t tail2_param_len_mask = 0;

    // 2-segment param+literal tail: prefix/{p0}/{lit} (e.g. /api/binary/article/{articleId:int}/related.aeds)
    struct Tail2LitSlot {
        std::size_t hash = 0;
        std::string prefix;
        std::string lit;
        const TrieNode* parent_node = nullptr;
        const RouteSegSpec* spec0 = nullptr;
        const EndpointLeaf* leaf = nullptr;
        bool parent_has_literals = false;
        bool occupied = false;
    };
    std::vector<Tail2LitSlot> tail2_lit_slots;
    std::size_t tail2_lit_mask = 0;
    std::size_t tail2_lit_count = 0;
    std::uint64_t tail2_lit_len_mask = 0;

    // 3-segment param+param+param tail: prefix/{p0}/{p1}/{p2} (e.g. /api/binary/article/list/category/{id:int}/{page:int}/{size:int}.aeds)
    struct Tail3ParamSlot {
        std::size_t hash = 0;
        std::string prefix;
        const RouteSegSpec* spec0 = nullptr;
        const RouteSegSpec* spec1 = nullptr;
        const RouteSegSpec* spec2 = nullptr;
        const EndpointLeaf* leaf = nullptr;
        bool occupied = false;
    };
    std::vector<Tail3ParamSlot> tail3_param_slots;
    std::size_t tail3_param_mask = 0;
    std::size_t tail3_param_count = 0;
    std::uint64_t tail3_param_len_mask = 0;

    [[nodiscard]] static inline std::size_t hash_prefix_lit(std::string_view prefix, std::string_view lit) noexcept {
        std::size_t h = TransparentStrHash{}(prefix);
        const std::size_t h2 = TransparentStrHash{}(lit);
        return h ^ (h2 + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
    }

    [[nodiscard]] [[gnu::always_inline]] inline const TailSlot* find_tail_slot(std::string_view prefix) const noexcept {
        const std::size_t bit = prefix.size() < 63 ? prefix.size() : 63;
        if (((tail_len_mask >> bit) & 1ULL) == 0ULL) return nullptr;
        const std::uint32_t h = hash_route_sv(prefix.data(), prefix.size());
        std::size_t idx = static_cast<std::size_t>(h) & tail_mask;
        const TailSlot* const slots = tail_slots.data();
        while (true) {
            const auto& sl = slots[idx];
            if (!sl.occupied) return nullptr;
            if (sl.hash == h && sl.prefix_len == prefix.size() &&
                eq_bytes_fast(sl.prefix_data, prefix.data(), prefix.size())) {
                return &sl;
            }
            idx = (idx + 1) & tail_mask;
        }
    }

    [[nodiscard]] inline const Tail2ParamSlot* find_tail2_param_slot(std::string_view prefix) const noexcept {
        const std::size_t bit = prefix.size() < 63 ? prefix.size() : 63;
        if (((tail2_param_len_mask >> bit) & 1ULL) == 0ULL) return nullptr;
        const std::size_t h = TransparentStrHash{}(prefix);
        std::size_t idx = h & tail2_param_mask;
        while (true) {
            const auto& sl = tail2_param_slots[idx];
            if (!sl.occupied) return nullptr;
            if (sl.hash == h && sl.prefix.size() == prefix.size() &&
                eq_bytes_fast(sl.prefix.data(), prefix.data(), prefix.size())) {
                return &sl;
            }
            idx = (idx + 1) & tail2_param_mask;
        }
    }

    [[nodiscard]] inline const Tail2LitSlot* find_tail2_lit_slot(std::string_view prefix, std::string_view lit) const noexcept {
        const std::size_t bit = prefix.size() < 63 ? prefix.size() : 63;
        if (((tail2_lit_len_mask >> bit) & 1ULL) == 0ULL) return nullptr;
        const std::size_t h = hash_prefix_lit(prefix, lit);
        std::size_t idx = h & tail2_lit_mask;
        while (true) {
            const auto& sl = tail2_lit_slots[idx];
            if (!sl.occupied) return nullptr;
            if (sl.hash == h && sl.prefix.size() == prefix.size() && sl.lit.size() == lit.size() &&
                eq_bytes_fast(sl.lit.data(), lit.data(), lit.size()) &&
                eq_bytes_fast(sl.prefix.data(), prefix.data(), prefix.size())) {
                return &sl;
            }
            idx = (idx + 1) & tail2_lit_mask;
        }
    }

    [[nodiscard]] inline const Tail3ParamSlot* find_tail3_param_slot(std::string_view prefix) const noexcept {
        const std::size_t bit = prefix.size() < 63 ? prefix.size() : 63;
        if (((tail3_param_len_mask >> bit) & 1ULL) == 0ULL) return nullptr;
        const std::size_t h = TransparentStrHash{}(prefix);
        std::size_t idx = h & tail3_param_mask;
        while (true) {
            const auto& sl = tail3_param_slots[idx];
            if (!sl.occupied) return nullptr;
            if (sl.hash == h && sl.prefix.size() == prefix.size() &&
                eq_bytes_fast(sl.prefix.data(), prefix.data(), prefix.size())) {
                return &sl;
            }
            idx = (idx + 1) & tail3_param_mask;
        }
    }

    void emplace_tail_prefix(std::string_view prefix, const std::array<TailAlt, kMaxTailAlts>& alts, std::uint8_t alt_count) {
        if (tail_slots.empty() || (tail_count + 1) * 2 >= tail_slots.size()) {
            const std::size_t new_cap = tail_slots.empty() ? 64 : (tail_slots.size() * 2);
            std::vector<TailSlot> next(new_cap);
            const std::size_t nmask = new_cap - 1;
            for (const auto& sl : tail_slots) {
                if (!sl.occupied) continue;
                std::size_t ni = static_cast<std::size_t>(sl.hash) & nmask;
                while (next[ni].occupied) ni = (ni + 1) & nmask;
                next[ni] = sl;
            }
            tail_slots = std::move(next);
            tail_mask = nmask;
        }
        const std::uint32_t h = hash_route_sv(prefix.data(), prefix.size());
        std::size_t idx = static_cast<std::size_t>(h) & tail_mask;
        auto fill_alt0_meta = [&](TailSlot& dst) noexcept {
            if (alt_count > 0 && alts[0].spec) {
                const auto& sp0 = *alts[0].spec;
                dst.alt0_suffix_data = sp0.suffix.data();
                dst.alt0_prefix_len = static_cast<std::uint16_t>(sp0.prefix.size());
                dst.alt0_suffix_len = static_cast<std::uint16_t>(sp0.suffix.size());
                dst.alt0_constraint = sp0.constraint;
            }
        };
        while (tail_slots[idx].occupied) {
            if (tail_slots[idx].hash == h && tail_slots[idx].prefix_len == prefix.size() &&
                eq_bytes_fast(tail_slots[idx].prefix_data, prefix.data(), prefix.size())) {
                tail_slots[idx].alts = alts;
                tail_slots[idx].alt_count = alt_count;
                fill_alt0_meta(tail_slots[idx]);
                return;
            }
            idx = (idx + 1) & tail_mask;
        }
        auto& dst = tail_slots[idx];
        dst.hash = h;
        tail_prefix_pool.emplace_back(prefix.data(), prefix.size());
        dst.prefix_data = tail_prefix_pool.back().data();
        dst.prefix_len = static_cast<std::uint16_t>(prefix.size());
        dst.alts = alts;
        dst.alt_count = alt_count;
        fill_alt0_meta(dst);
        dst.occupied = 1;
        ++tail_count;
        tail_len_mask |= (1ULL << (prefix.size() < 63 ? prefix.size() : 63));
    }

    void emplace_tail2_param(std::string_view prefix, const RouteSegSpec* s0, const RouteSegSpec* s1, const EndpointLeaf* leaf) {
        if (tail2_param_slots.empty() || (tail2_param_count + 1) * 2 >= tail2_param_slots.size()) {
            const std::size_t new_cap = tail2_param_slots.empty() ? 32 : (tail2_param_slots.size() * 2);
            std::vector<Tail2ParamSlot> next(new_cap);
            const std::size_t nmask = new_cap - 1;
            for (auto& sl : tail2_param_slots) {
                if (!sl.occupied) continue;
                std::size_t ni = sl.hash & nmask;
                while (next[ni].occupied) ni = (ni + 1) & nmask;
                next[ni] = std::move(sl);
            }
            tail2_param_slots = std::move(next);
            tail2_param_mask = nmask;
        }
        const std::size_t h = TransparentStrHash{}(prefix);
        std::size_t idx = h & tail2_param_mask;
        while (tail2_param_slots[idx].occupied) {
            if (tail2_param_slots[idx].hash == h && tail2_param_slots[idx].prefix == prefix) {
                tail2_param_slots[idx].spec0 = s0;
                tail2_param_slots[idx].spec1 = s1;
                tail2_param_slots[idx].leaf = leaf;
                return;
            }
            idx = (idx + 1) & tail2_param_mask;
        }
        auto& dst = tail2_param_slots[idx];
        dst.hash = h;
        dst.prefix.assign(prefix.data(), prefix.size());
        dst.spec0 = s0;
        dst.spec1 = s1;
        dst.leaf = leaf;
        dst.occupied = true;
        ++tail2_param_count;
        tail2_param_len_mask |= (1ULL << (prefix.size() < 63 ? prefix.size() : 63));
    }

    void emplace_tail2_lit(std::string_view prefix, std::string_view lit, const TrieNode* parent_node,
                           const RouteSegSpec* s0, const EndpointLeaf* leaf) {
        if (tail2_lit_slots.empty() || (tail2_lit_count + 1) * 2 >= tail2_lit_slots.size()) {
            const std::size_t new_cap = tail2_lit_slots.empty() ? 64 : (tail2_lit_slots.size() * 2);
            std::vector<Tail2LitSlot> next(new_cap);
            const std::size_t nmask = new_cap - 1;
            for (auto& sl : tail2_lit_slots) {
                if (!sl.occupied) continue;
                std::size_t ni = sl.hash & nmask;
                while (next[ni].occupied) ni = (ni + 1) & nmask;
                next[ni] = std::move(sl);
            }
            tail2_lit_slots = std::move(next);
            tail2_lit_mask = nmask;
        }
        const std::size_t h = hash_prefix_lit(prefix, lit);
        std::size_t idx = h & tail2_lit_mask;
        while (tail2_lit_slots[idx].occupied) {
            if (tail2_lit_slots[idx].hash == h && tail2_lit_slots[idx].prefix == prefix && tail2_lit_slots[idx].lit == lit) {
                tail2_lit_slots[idx].parent_node = parent_node;
                tail2_lit_slots[idx].spec0 = s0;
                tail2_lit_slots[idx].leaf = leaf;
                tail2_lit_slots[idx].parent_has_literals = !parent_node->literal_children.empty();
                return;
            }
            idx = (idx + 1) & tail2_lit_mask;
        }
        auto& dst = tail2_lit_slots[idx];
        dst.hash = h;
        dst.prefix.assign(prefix.data(), prefix.size());
        dst.lit.assign(lit.data(), lit.size());
        dst.parent_node = parent_node;
        dst.spec0 = s0;
        dst.leaf = leaf;
        dst.parent_has_literals = !parent_node->literal_children.empty();
        dst.occupied = true;
        ++tail2_lit_count;
        tail2_lit_len_mask |= (1ULL << (prefix.size() < 63 ? prefix.size() : 63));
    }

    void emplace_tail3_param(std::string_view prefix, const RouteSegSpec* s0, const RouteSegSpec* s1,
                             const RouteSegSpec* s2, const EndpointLeaf* leaf) {
        if (tail3_param_slots.empty() || (tail3_param_count + 1) * 2 >= tail3_param_slots.size()) {
            const std::size_t new_cap = tail3_param_slots.empty() ? 32 : (tail3_param_slots.size() * 2);
            std::vector<Tail3ParamSlot> next(new_cap);
            const std::size_t nmask = new_cap - 1;
            for (auto& sl : tail3_param_slots) {
                if (!sl.occupied) continue;
                std::size_t ni = sl.hash & nmask;
                while (next[ni].occupied) ni = (ni + 1) & nmask;
                next[ni] = std::move(sl);
            }
            tail3_param_slots = std::move(next);
            tail3_param_mask = nmask;
        }
        const std::size_t h = TransparentStrHash{}(prefix);
        std::size_t idx = h & tail3_param_mask;
        while (tail3_param_slots[idx].occupied) {
            if (tail3_param_slots[idx].hash == h && tail3_param_slots[idx].prefix == prefix) {
                tail3_param_slots[idx].spec0 = s0;
                tail3_param_slots[idx].spec1 = s1;
                tail3_param_slots[idx].spec2 = s2;
                tail3_param_slots[idx].leaf = leaf;
                return;
            }
            idx = (idx + 1) & tail3_param_mask;
        }
        auto& dst = tail3_param_slots[idx];
        dst.hash = h;
        dst.prefix.assign(prefix.data(), prefix.size());
        dst.spec0 = s0;
        dst.spec1 = s1;
        dst.spec2 = s2;
        dst.leaf = leaf;
        dst.occupied = true;
        ++tail3_param_count;
        tail3_param_len_mask |= (1ULL << (prefix.size() < 63 ? prefix.size() : 63));
    }

    void rebuild_tail_index() {
        tail_prefix_pool.clear();
        tail_slots.clear();
        tail_mask = 0;
        tail_count = 0;
        tail_len_mask = 0;
        tail2_param_slots.clear();
        tail2_param_mask = 0;
        tail2_param_count = 0;
        tail2_param_len_mask = 0;
        tail2_lit_slots.clear();
        tail2_lit_mask = 0;
        tail2_lit_count = 0;
        tail2_lit_len_mask = 0;
        tail3_param_slots.clear();
        tail3_param_mask = 0;
        tail3_param_count = 0;
        tail3_param_len_mask = 0;

        std::string prefix;
        auto walk = [&](auto&& self, const TrieNode& node) -> void {
            if (!node.param_children.empty()) {
                // 1. Index 1-segment tail param leaves (preserving specificity order, up to kMaxTailAlts).
                std::array<TailAlt, kMaxTailAlts> alts{};
                std::size_t leaf_cnt = 0;
                for (const auto& pc : node.param_children) {
                    if (pc.child && pc.child->leaf && pc.child->leaf->any_method) {
                        if (leaf_cnt < kMaxTailAlts) {
                            alts[leaf_cnt] = TailAlt{&pc.spec, pc.child->leaf.get()};
                        }
                        ++leaf_cnt;
                    }
                }
                if (leaf_cnt > 0 && leaf_cnt <= kMaxTailAlts) {
                    emplace_tail_prefix(prefix, alts, static_cast<std::uint8_t>(leaf_cnt));
                }

                // 2. Index 2-segment param+literal tails (prefix/{p0}/{lit}) where no earlier param_child can match lit.
                for (std::size_t pi = 0; pi < node.param_children.size(); ++pi) {
                    const auto& pc0 = node.param_children[pi];
                    if (!pc0.child) continue;
                    for (const auto& lc : pc0.child->literal_children) {
                        if (!lc.child || !lc.child->leaf || !lc.child->leaf->any_method) continue;
                        bool shadowed = false;
                        for (std::size_t prev = 0; prev < pi; ++prev) {
                            const auto& ep = node.param_children[prev];
                            if (ep.child && (!ep.child->param_children.empty() || ep.child->find_literal(lc.literal))) {
                                shadowed = true;
                                break;
                            }
                        }
                        if (!shadowed) {
                            emplace_tail2_lit(prefix, lc.literal, &node, &pc0.spec, lc.child->leaf.get());
                        }
                    }
                }

                // 3. Index 2-segment & 3-segment pure param chains when unambiguous (no literal siblings).
                if (node.literal_children.empty() && node.param_children.size() == 1) {
                    const auto& pc0 = node.param_children[0];
                    if (pc0.child && pc0.child->literal_children.empty() && pc0.child->param_children.size() == 1) {
                        const auto& pc1 = pc0.child->param_children[0];
                        if (pc1.child && pc1.child->leaf && pc1.child->leaf->any_method) {
                            emplace_tail2_param(prefix, &pc0.spec, &pc1.spec, pc1.child->leaf.get());
                        }
                        if (pc1.child && pc1.child->literal_children.empty() && pc1.child->param_children.size() == 1) {
                            const auto& pc2 = pc1.child->param_children[0];
                            if (pc2.child && pc2.child->leaf && pc2.child->leaf->any_method) {
                                emplace_tail3_param(prefix, &pc0.spec, &pc1.spec, &pc2.spec, pc2.child->leaf.get());
                            }
                        }
                    }
                }
            }
            // Always descend into literal children: DFS tries literal children before param_children at every level.
            for (const auto& lc : node.literal_children) {
                const std::size_t saved = prefix.size();
                prefix.push_back('/');
                prefix.append(lc.literal);
                self(self, *lc.child);
                prefix.resize(saved);
            }
        };
        walk(walk, trie_root);
    }

    [[nodiscard]] [[gnu::always_inline]] inline const EndpointLeaf* find_exact(std::string_view path) const noexcept {
        const std::size_t bit = path.size() < 63 ? path.size() : 63;
        if (((exact_len_mask >> bit) & 1ULL) == 0ULL) return nullptr;
        const std::uint32_t h = hash_route_sv(path.data(), path.size());
        std::size_t idx = static_cast<std::size_t>(h) & exact_mask;
        const ExactSlot* const slots = exact_slots.data();
        while (true) {
            const auto& sl = slots[idx];
            if (!sl.occupied) return nullptr;
            if (sl.hash == h && sl.path.size() == path.size() &&
                eq_bytes_fast(sl.path.data(), path.data(), path.size())) {
                return &sl.leaf;
            }
            idx = (idx + 1) & exact_mask;
        }
    }

    EndpointLeaf& emplace_exact(std::string_view path) {
        if (exact_slots.empty() || (exact_count + 1) * 2 >= exact_slots.size()) {
            const std::size_t new_cap = exact_slots.empty() ? 64 : (exact_slots.size() * 2);
            std::vector<ExactSlot> next(new_cap);
            const std::size_t nmask = new_cap - 1;
            for (auto& sl : exact_slots) {
                if (!sl.occupied) continue;
                std::size_t ni = static_cast<std::size_t>(sl.hash) & nmask;
                while (next[ni].occupied) ni = (ni + 1) & nmask;
                next[ni] = std::move(sl);
            }
            exact_slots = std::move(next);
            exact_mask = nmask;
        }
        const std::uint32_t h = hash_route_sv(path.data(), path.size());
        std::size_t idx = static_cast<std::size_t>(h) & exact_mask;
        while (exact_slots[idx].occupied) {
            if (exact_slots[idx].hash == h && exact_slots[idx].path == path) {
                return exact_slots[idx].leaf;
            }
            idx = (idx + 1) & exact_mask;
        }
        auto& dst = exact_slots[idx];
        dst.hash = h;
        dst.path.assign(path.data(), path.size());
        dst.occupied = true;
        ++exact_count;
        exact_len_mask |= (1ULL << (path.size() < 63 ? path.size() : 63));
        return dst.leaf;
    }

    [[gnu::noinline]] MatchResult match_slow(
        const RouteHandler& fallback,
        const RouteMetadata& fallback_meta,
        Method method,
        std::string_view path,
        RouteParams& out_params,
        const char* slash1) const;

    TrieNode trie_root;
};

Router::Router() : root_(std::make_unique<Node>()) {}
Router::~Router() = default;

void Router::add(Method method, std::string_view pattern, RouteHandler handler, RouteMetadata meta) {
    const std::size_t m_idx = static_cast<std::size_t>(method);
    if (m_idx >= 7) return;

    std::array<std::string_view, kMaxRouteSegments> segs{};
    std::size_t nseg = split_path_segments_stack(pattern, segs);
    if (nseg > kMaxRouteSegments) return;

    bool has_param = false;
    std::vector<RouteSegSpec> specs;
    specs.reserve(nseg);
    for (std::size_t i = 0; i < nseg; ++i) {
        auto sp = parse_seg_spec(segs[i]);
        if (sp.is_param) has_param = true;
        specs.push_back(std::move(sp));
    }

    Node::TrieNode* cur = &root_->trie_root;
    for (const auto& sp : specs) {
        if (!sp.is_param) {
            if (Node::TrieNode* found = cur->find_literal(sp.literal)) {
                cur = found;
            } else {
                auto nxt = std::make_unique<Node::TrieNode>();
                auto* ptr = nxt.get();
                cur->literal_children.push_back(Node::TrieNode::LitChild{
                    sp.literal,
                    static_cast<std::uint16_t>(sp.literal.size()),
                    sp.literal.empty() ? '\0' : sp.literal[0],
                    std::move(nxt),
                });
                cur = ptr;
            }
        } else {
            Node::TrieNode* found = nullptr;
            for (auto& pc : cur->param_children) {
                if (pc.spec.same_pattern(sp)) {
                    found = pc.child.get();
                    break;
                }
            }
            if (!found) {
                auto nxt = std::make_unique<Node::TrieNode>();
                found = nxt.get();
                cur->param_children.push_back(Node::TrieNode::ParamChild{sp, std::move(nxt)});
                std::stable_sort(cur->param_children.begin(), cur->param_children.end(),
                                 [](const auto& a, const auto& b) {
                                     return a.spec.specificity > b.spec.specificity;
                                 });
            }
            cur = found;
        }
    }

    if (!has_param) {
        std::string canonical = "/";
        for (std::size_t i = 0; i < nseg; ++i) {
            if (i > 0) canonical.push_back('/');
            canonical.append(segs[i]);
        }
        auto& exact_leaf = root_->emplace_exact(canonical);
        exact_leaf.any_method = true;
        exact_leaf.methods[m_idx] = Node::MethodEntry{true, handler, meta};
    }

    auto& cur_leaf = cur->ensure_leaf();
    cur_leaf.any_method = true;
    cur_leaf.methods[m_idx] = Node::MethodEntry{true, std::move(handler), meta};
    root_->rebuild_tail_index();
}

void Router::add_methods(std::span<const Method> methods, std::string_view pattern, RouteHandler handler, RouteMetadata meta) {
    for (Method m : methods) add(m, pattern, handler, meta);
}

void Router::add_websocket(std::string_view exact_path, WebSocketHandler ws_handler, bool admin_only_origin) {
    CompiledWsRoute r;
    r.exact_path = std::string(exact_path);
    r.handler = std::move(ws_handler);
    r.admin_only = admin_only_origin;
    std::array<std::string_view, kMaxRouteSegments> segs{};
    std::size_t n = split_path_segments_stack(exact_path, segs);
    if (n <= kMaxRouteSegments) {
        r.segs.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            auto sp = parse_seg_spec(segs[i]);
            if (sp.is_param) r.has_params = true;
            r.segs.push_back(std::move(sp));
        }
    }
    ws_routes_.push_back(std::move(r));
}

void Router::add_static_get(std::string_view exact_path, RouteHandler handler) {
    // Override only the GET/HEAD lookup and preserve fallback handling of other methods.
    auto& entry = root_->emplace_exact(exact_path).methods[static_cast<std::size_t>(Method::Get)];
    entry = Node::MethodEntry{true, std::move(handler), {RatePolicy::None, false, false, true, false, true}};
}

void Router::set_fallback(RouteHandler fallback_handler, RouteMetadata meta) {
    fallback_ = std::move(fallback_handler);
    fallback_meta_ = meta;
}

Router::MatchResult Router::match(
    Method method,
    std::string_view path,
    RouteParams& out_params) const {
    const std::size_t m_idx = static_cast<std::size_t>(method);

    if (const auto* leaf = root_->find_exact(path)) {
        if (!out_params.empty()) out_params.clear();
        if (m_idx < 7 && leaf->methods[m_idx].present) [[likely]] {
            const auto& me = leaf->methods[m_idx];
            return MatchResult{&me.handler, me.meta, false, {}};
        }
        if (method == Method::Head && leaf->methods[static_cast<std::size_t>(Method::Get)].present) {
            const auto& me = leaf->methods[static_cast<std::size_t>(Method::Get)];
            return MatchResult{&me.handler, me.meta, false, {}};
        }
        return root_->match_slow(fallback_, fallback_meta_, method, path, out_params, nullptr);
    }

    const char* slash1 = nullptr;
    if (path.size() >= 2 && path.front() == '/' && path.back() != '/') [[likely]] {
        const char* const p0 = path.data();
        slash1 = find_last_slash_fast(p0, path.size());
        if (root_->tail_len_mask != 0) [[likely]] {
            const std::string_view prefix1(p0, static_cast<std::size_t>(slash1 - p0));
            if (const auto* sl = root_->find_tail_slot(prefix1)) [[likely]] {
                const std::string_view seg_last(slash1 + 1, static_cast<std::size_t>((p0 + path.size()) - (slash1 + 1)));
                // Fast inline path for alt[0] using the 64-byte TailSlot metadata directly (1 cache line!).
                if (sl->alt_count >= 1 && sl->alt0_prefix_len == 0) [[likely]] {
                    std::string_view val_sv;
                    const int dm = match_param_parts_direct(
                        nullptr, 0, sl->alt0_suffix_data, sl->alt0_suffix_len,
                        sl->alt0_constraint, seg_last, val_sv);
                    if (dm == 1 && m_idx < 7 && sl->alts[0].leaf->methods[m_idx].present) [[likely]] {
                        write_params_1_fast(out_params, path, sl->alts[0].spec->param_name, val_sv);
                        const auto& me = sl->alts[0].leaf->methods[m_idx];
                        return MatchResult{&me.handler, me.meta, false, {}};
                    }
                    if (dm != 0) {
                        return root_->match_slow(fallback_, fallback_meta_, method, path, out_params, slash1);
                    }
                    if (sl->alt_count == 2) {
                        const auto& alt1 = sl->alts[1];
                        const int dm1 = match_param_parts_direct(
                            alt1.spec->prefix.data(), alt1.spec->prefix.size(),
                            alt1.spec->suffix.data(), alt1.spec->suffix.size(),
                            alt1.spec->constraint, seg_last, val_sv);
                        if (dm1 == 1 && m_idx < 7 && alt1.leaf->methods[m_idx].present) [[likely]] {
                            write_params_1_fast(out_params, path, alt1.spec->param_name, val_sv);
                            const auto& me = alt1.leaf->methods[m_idx];
                            return MatchResult{&me.handler, me.meta, false, {}};
                        }
                    }
                } else {
                    for (std::uint8_t ai = 0; ai < sl->alt_count; ++ai) {
                        const auto& alt = sl->alts[ai];
                        std::string_view val_sv;
                        const int dm = match_param_parts_direct(
                            alt.spec->prefix.data(), alt.spec->prefix.size(),
                            alt.spec->suffix.data(), alt.spec->suffix.size(),
                            alt.spec->constraint, seg_last, val_sv);
                        if (dm == 0) continue;
                        if (dm == 1 && m_idx < 7 && alt.leaf->methods[m_idx].present) [[likely]] {
                            write_params_1_fast(out_params, path, alt.spec->param_name, val_sv);
                            const auto& me = alt.leaf->methods[m_idx];
                            return MatchResult{&me.handler, me.meta, false, {}};
                        }
                        break;
                    }
                }
            }
        }
    }

    return root_->match_slow(fallback_, fallback_meta_, method, path, out_params, slash1);
}

[[gnu::noinline]] Router::MatchResult Router::Node::match_slow(
    const RouteHandler& fallback_,
    const RouteMetadata& fallback_meta_,
    Method method,
    std::string_view path,
    RouteParams& out_params,
    const char* slash1) const {
    MatchResult res{};
    const std::size_t m_idx = static_cast<std::size_t>(method);

    // 2-segment & 3-segment tails
    if (slash1 != nullptr &&
        (tail2_param_len_mask | tail2_lit_len_mask | tail3_param_len_mask) != 0 &&
        slash1 > path.data()) {
        auto write_params_2 = [&](std::string_view n0, std::string_view v0, std::string_view n1, std::string_view v1) {
            out_params.assign_path_slices(path, n0, v0, n1, v1);
        };
        auto write_params_3 = [&](std::string_view n0, std::string_view v0, std::string_view n1, std::string_view v1,
                                  std::string_view n2, std::string_view v2) {
            out_params.assign_path_slices(path, n0, v0, n1, v1, n2, v2);
        };

        const char* const p0 = path.data();
        const std::string_view seg_last(slash1 + 1, static_cast<std::size_t>((p0 + path.size()) - (slash1 + 1)));
        const char* slash2 = slash1 - 1;
        while (slash2 > p0 && *slash2 != '/') --slash2;
        if (*slash2 == '/' && slash2 + 1 < slash1) [[likely]] {
            const std::string_view prefix2(p0, static_cast<std::size_t>(slash2 - p0));
            const std::string_view seg_prev(slash2 + 1, static_cast<std::size_t>(slash1 - (slash2 + 1)));

            if (tail2_param_len_mask != 0) {
                if (const auto* sl = find_tail2_param_slot(prefix2)) {
                    if (m_idx < 7 && sl->leaf->methods[m_idx].present) [[likely]] {
                        std::string_view v0, v1;
                        if (match_segment_direct(*sl->spec0, seg_prev, v0) == 1 &&
                            match_segment_direct(*sl->spec1, seg_last, v1) == 1) [[likely]] {
                            write_params_2(sl->spec0->param_name, v0, sl->spec1->param_name, v1);
                            res.handler = &sl->leaf->methods[m_idx].handler;
                            res.meta = sl->leaf->methods[m_idx].meta;
                            return res;
                        }
                    }
                }
            }

            if (tail2_lit_len_mask != 0) {
                if (const auto* sl = find_tail2_lit_slot(prefix2, seg_last)) {
                    if (m_idx < 7 && sl->leaf->methods[m_idx].present &&
                        (!sl->parent_has_literals || !sl->parent_node->find_literal(seg_prev))) [[likely]] {
                        std::string_view v0;
                        if (match_segment_direct(*sl->spec0, seg_prev, v0) == 1) [[likely]] {
                            write_params_1_fast(out_params, path, sl->spec0->param_name, v0);
                            res.handler = &sl->leaf->methods[m_idx].handler;
                            res.meta = sl->leaf->methods[m_idx].meta;
                            return res;
                        }
                    }
                }
            }

            if (tail3_param_len_mask != 0 && slash2 > p0) {
                const char* slash3 = slash2 - 1;
                while (slash3 > p0 && *slash3 != '/') --slash3;
                if (*slash3 == '/' && slash3 + 1 < slash2) [[likely]] {
                    const std::string_view prefix3(p0, static_cast<std::size_t>(slash3 - p0));
                    if (const auto* sl = find_tail3_param_slot(prefix3)) {
                        if (m_idx < 7 && sl->leaf->methods[m_idx].present) [[likely]] {
                            const std::string_view seg_first(slash3 + 1, static_cast<std::size_t>(slash2 - (slash3 + 1)));
                            std::string_view v0, v1, v2;
                            if (match_segment_direct(*sl->spec0, seg_first, v0) == 1 &&
                                match_segment_direct(*sl->spec1, seg_prev, v1) == 1 &&
                                match_segment_direct(*sl->spec2, seg_last, v2) == 1) [[likely]] {
                                write_params_3(sl->spec0->param_name, v0, sl->spec1->param_name, v1, sl->spec2->param_name, v2);
                                res.handler = &sl->leaf->methods[m_idx].handler;
                                res.meta = sl->leaf->methods[m_idx].meta;
                                return res;
                            }
                        }
                    }
                }
            }
        }
    }

    if (!out_params.empty()) out_params.clear();

    const char* p = path.data();
    const char* const end = p + path.size();
    while (p < end && *p == '/') ++p;

    const TrieNode* start_node = &trie_root;
    std::size_t start_depth = 0;

    // Inline segment-walking prefix fast path (zero array pre-split, zero backtracking setup)
    while (p < end && start_node->param_children.empty()) {
        if (start_depth >= kMaxRouteSegments) [[unlikely]] return res;
        const char* seg_start = p;
        while (p < end && *p != '/') ++p;
        const std::string_view seg(seg_start, static_cast<std::size_t>(p - seg_start));
        while (p < end && *p == '/') ++p;
        const Node::TrieNode* lit = start_node->find_literal(seg);
        if (!lit) {
            if (fallback_ && (method == Method::Get || method == Method::Head)) {
                std::size_t total_segs = start_depth + 1;
                const char* q = p;
                while (q < end) {
                    if (total_segs >= kMaxRouteSegments) return res;
                    ++total_segs;
                    while (q < end && *q != '/') ++q;
                    while (q < end && *q == '/') ++q;
                }
                res.handler = &fallback_;
                res.meta = fallback_meta_;
            }
            return res;
        }
        start_node = lit;
        ++start_depth;
    }

    // All segments consumed along literal-only prefix (e.g. non-canonical trailing/double slashes)
    if (p >= end) {
        if (start_node->leaf && start_node->leaf->any_method) {
            const auto& leaf = *start_node->leaf;
            if (m_idx < 7 && leaf.methods[m_idx].present) [[likely]] {
                res.handler = &leaf.methods[m_idx].handler;
                res.meta = leaf.methods[m_idx].meta;
                return res;
            }
            if (method == Method::Head && leaf.methods[static_cast<std::size_t>(Method::Get)].present) {
                res.handler = &leaf.methods[static_cast<std::size_t>(Method::Get)].handler;
                res.meta = leaf.methods[static_cast<std::size_t>(Method::Get)].meta;
                return res;
            }
            std::array<bool, 7> present{};
            for (std::size_t m = 0; m < 7; ++m) present[m] = leaf.methods[m].present;
            res.path_matched_other_method = true;
            collect_allowed(present, res.allowed_methods);
            return res;
        }
        if (fallback_ && (method == Method::Get || method == Method::Head)) {
            res.handler = &fallback_;
            res.meta = fallback_meta_;
        }
        return res;
    }

    // Single-parameter leaf fast path (e.g. /api/binary/article/{id:int}.aeds): zero segs[] fill, zero DFS
    if (start_node->literal_children.empty() && start_node->param_children.size() == 1) [[likely]] {
        const char* seg_start = p;
        const char* q = p;
        while (q < end && *q != '/') ++q;
        const std::string_view last_seg(seg_start, static_cast<std::size_t>(q - seg_start));
        while (q < end && *q == '/') ++q;
        if (q >= end && start_depth < kMaxRouteSegments) [[likely]] {
            const auto& pc = start_node->param_children[0];
            const Node::TrieNode& leaf_node = *pc.child;
            if (leaf_node.leaf && leaf_node.leaf->any_method && m_idx < 7 && leaf_node.leaf->methods[m_idx].present) [[likely]] {
                std::string_view val_sv;
                const int dm = match_segment_direct(pc.spec, last_seg, val_sv);
                if (dm == 1) [[likely]] {
                    out_params.assign_path_slice(pc.spec.param_name, path, val_sv);
                    res.handler = &leaf_node.leaf->methods[m_idx].handler;
                    res.meta = leaf_node.leaf->methods[m_idx].meta;
                    return res;
                }
                if (dm < 0) [[unlikely]] {
                    std::string dec;
                    if (match_segment_decoded_slow(pc.spec, val_sv, &val_sv, &dec)) {
                        out_params.clear();
                        out_params.push_decoded(pc.spec.param_name, std::move(dec));
                        res.handler = &leaf_node.leaf->methods[m_idx].handler;
                        res.meta = leaf_node.leaf->methods[m_idx].meta;
                        return res;
                    }
                }
            }
        }
    }

    std::array<std::string_view, kMaxRouteSegments> segs;
    std::size_t rem_nseg = 0;
    const std::size_t max_rem = (start_depth < kMaxRouteSegments) ? (kMaxRouteSegments - start_depth) : 0;
    while (p < end) {
        if (rem_nseg >= max_rem) [[unlikely]] return res;
        const char* seg_start = p;
        while (p < end && *p != '/') ++p;
        segs[rem_nseg++] = std::string_view(seg_start, static_cast<std::size_t>(p - seg_start));
        while (p < end && *p == '/') ++p;
    }

    struct StackParam {
        std::string_view name;
        std::string_view val;
        int dec_idx;
    };

    std::vector<std::string> decoded_pool;
    StackParam cur_params[kMaxRouteSegments];
    std::size_t cur_n = 0;

    const Node::MethodEntry* best_entry = nullptr;
    const Node::MethodEntry* head_get = nullptr;
    StackParam head_params[kMaxRouteSegments];
    std::size_t head_n = 0;
    std::array<bool, 7> other_methods{};
    bool any_other = false;

    auto dfs = [&](auto&& self, const Node::TrieNode& node, std::size_t depth) -> bool {
        if (depth == rem_nseg) {
            if (!node.leaf || !node.leaf->any_method) return false;
            const auto& leaf = *node.leaf;
            if (m_idx < 7 && leaf.methods[m_idx].present) [[likely]] {
                best_entry = &leaf.methods[m_idx];
                return true;
            }
            if (method == Method::Head && !head_get &&
                leaf.methods[static_cast<std::size_t>(Method::Get)].present) {
                head_get = &leaf.methods[static_cast<std::size_t>(Method::Get)];
                head_n = cur_n;
                for (std::size_t k = 0; k < cur_n; ++k) head_params[k] = cur_params[k];
            }
            for (std::size_t m = 0; m < 7; ++m) {
                if (leaf.methods[m].present) {
                    other_methods[m] = true;
                    any_other = true;
                }
            }
            return false;
        }

        if (const Node::TrieNode* lit = node.find_literal(segs[depth])) {
            if (self(self, *lit, depth + 1)) return true;
        }

        for (const auto& pc : node.param_children) {
            std::string_view val_sv;
            int dec_idx = -1;
            const std::string_view seg = segs[depth];
            const int dm = match_segment_direct(pc.spec, seg, val_sv);
            if (dm == 0) continue;
            if (dm < 0) [[unlikely]] {
                std::string dec;
                if (!match_segment_decoded_slow(pc.spec, val_sv, &val_sv, &dec)) continue;
                dec_idx = static_cast<int>(decoded_pool.size());
                decoded_pool.push_back(std::move(dec));
                val_sv = decoded_pool.back();
            }
            cur_params[cur_n++] = StackParam{pc.spec.param_name, val_sv, dec_idx};
            if (self(self, *pc.child, depth + 1)) return true;
            --cur_n;
        }
        return false;
    };

    if (dfs(dfs, *start_node, 0) && best_entry) [[likely]] {
        out_params.clear();
        for (std::size_t k = 0; k < cur_n; ++k) {
            const auto& sp = cur_params[k];
            if (sp.dec_idx >= 0) [[unlikely]] {
                out_params.push_decoded(sp.name, std::move(decoded_pool[static_cast<std::size_t>(sp.dec_idx)]));
            } else {
                out_params.push_path_slice(sp.name, path, sp.val);
            }
        }
        res.handler = &best_entry->handler;
        res.meta = best_entry->meta;
        return res;
    }
    if (head_get) {
        out_params.clear();
        for (std::size_t k = 0; k < head_n; ++k) {
            const auto& sp = head_params[k];
            if (sp.dec_idx >= 0) [[unlikely]] {
                out_params.push_decoded(sp.name, std::move(decoded_pool[static_cast<std::size_t>(sp.dec_idx)]));
            } else {
                out_params.push_path_slice(sp.name, path, sp.val);
            }
        }
        res.handler = &head_get->handler;
        res.meta = head_get->meta;
        return res;
    }
    if (any_other) {
        res.path_matched_other_method = true;
        collect_allowed(other_methods, res.allowed_methods);
        return res;
    }
    if (fallback_ && (method == Method::Get || method == Method::Head)) {
        res.handler = &fallback_;
        res.meta = fallback_meta_;
    }
    return res;
}

bool Router::is_nonblocking_fast_path(Method method, std::string_view path) const noexcept {
    if (method != Method::Get && method != Method::Head) return false;
    const std::size_t m_idx = static_cast<std::size_t>(method);

    if (const auto* leaf = root_->find_exact(path)) {
        if (m_idx < 7 && leaf->methods[m_idx].present) return leaf->methods[m_idx].meta.nonblocking_fast_path;
        if (method == Method::Head && leaf->methods[static_cast<std::size_t>(Method::Get)].present) {
            return leaf->methods[static_cast<std::size_t>(Method::Get)].meta.nonblocking_fast_path;
        }
        return false;
    }

    if (path.size() >= 2 && path.front() == '/' && path.back() != '/') [[likely]] {
        const char* const p0 = path.data();
        const char* const slash1 = find_last_slash_fast(p0, path.size());
        const std::string_view prefix1(p0, static_cast<std::size_t>(slash1 - p0));
        const std::string_view seg_last(slash1 + 1, static_cast<std::size_t>((p0 + path.size()) - (slash1 + 1)));
        auto leaf_fast_flag = [&](const Node::EndpointLeaf& leaf) noexcept -> int {
            if (m_idx < 7 && leaf.methods[m_idx].present) return leaf.methods[m_idx].meta.nonblocking_fast_path ? 1 : 0;
            if (method == Method::Head && leaf.methods[static_cast<std::size_t>(Method::Get)].present) {
                return leaf.methods[static_cast<std::size_t>(Method::Get)].meta.nonblocking_fast_path ? 1 : 0;
            }
            return -1;
        };
        if (root_->tail_len_mask != 0) {
            if (const auto* sl = root_->find_tail_slot(prefix1)) {
                for (std::uint8_t ai = 0; ai < sl->alt_count; ++ai) {
                    const auto& alt = sl->alts[ai];
                    if (!match_segment_noexcept(*alt.spec, seg_last)) continue;
                    const int f = leaf_fast_flag(*alt.leaf);
                    if (f >= 0) return f == 1;
                    break;
                }
            }
        }
        if ((root_->tail2_param_len_mask | root_->tail2_lit_len_mask | root_->tail3_param_len_mask) != 0 &&
            slash1 > p0) {
            const char* slash2 = slash1 - 1;
            while (slash2 > p0 && *slash2 != '/') --slash2;
            if (*slash2 == '/' && slash2 + 1 < slash1) {
                const std::string_view prefix2(p0, static_cast<std::size_t>(slash2 - p0));
                const std::string_view seg_prev(slash2 + 1, static_cast<std::size_t>(slash1 - (slash2 + 1)));
                if (root_->tail2_param_len_mask != 0) {
                    if (const auto* sl = root_->find_tail2_param_slot(prefix2)) {
                        if (match_segment_noexcept(*sl->spec0, seg_prev) && match_segment_noexcept(*sl->spec1, seg_last)) {
                            const int f = leaf_fast_flag(*sl->leaf);
                            if (f >= 0) return f == 1;
                        }
                    }
                }
                if (root_->tail2_lit_len_mask != 0) {
                    if (const auto* sl = root_->find_tail2_lit_slot(prefix2, seg_last)) {
                        if ((!sl->parent_has_literals || !sl->parent_node->find_literal(seg_prev)) &&
                            match_segment_noexcept(*sl->spec0, seg_prev)) {
                            const int f = leaf_fast_flag(*sl->leaf);
                            if (f >= 0) return f == 1;
                        }
                    }
                }
                if (root_->tail3_param_len_mask != 0 && slash2 > p0) {
                    const char* slash3 = slash2 - 1;
                    while (slash3 > p0 && *slash3 != '/') --slash3;
                    if (*slash3 == '/' && slash3 + 1 < slash2) {
                        const std::string_view prefix3(p0, static_cast<std::size_t>(slash3 - p0));
                        if (const auto* sl = root_->find_tail3_param_slot(prefix3)) {
                            const std::string_view seg_first(slash3 + 1, static_cast<std::size_t>(slash2 - (slash3 + 1)));
                            if (match_segment_noexcept(*sl->spec0, seg_first) &&
                                match_segment_noexcept(*sl->spec1, seg_prev) &&
                                match_segment_noexcept(*sl->spec2, seg_last)) {
                                const int f = leaf_fast_flag(*sl->leaf);
                                if (f >= 0) return f == 1;
                            }
                        }
                    }
                }
            }
        }
    }

    std::array<std::string_view, kMaxRouteSegments> segs{};
    const std::size_t nseg = split_path_segments_stack(path, segs);
    if (nseg > kMaxRouteSegments) return false;

    auto dfs = [&](auto&& self, const Node::TrieNode& node, std::size_t depth) noexcept -> int {
        if (depth == nseg) {
            if (!node.leaf || !node.leaf->any_method) return -1;
            const auto& leaf = *node.leaf;
            if (m_idx < 7 && leaf.methods[m_idx].present) {
                return leaf.methods[m_idx].meta.nonblocking_fast_path ? 1 : 0;
            }
            if (method == Method::Head && leaf.methods[static_cast<std::size_t>(Method::Get)].present) {
                return leaf.methods[static_cast<std::size_t>(Method::Get)].meta.nonblocking_fast_path ? 1 : 0;
            }
            return 0;
        }
        if (const Node::TrieNode* lit = node.find_literal(segs[depth])) {
            int r = self(self, *lit, depth + 1);
            if (r >= 0) return r;
        }
        for (const auto& pc : node.param_children) {
            if (!match_segment_noexcept(pc.spec, segs[depth])) continue;
            int r = self(self, *pc.child, depth + 1);
            if (r >= 0) return r;
        }
        return -1;
    };

    const int r = dfs(dfs, root_->trie_root, 0);
    return (r == 1) || (r < 0 && fallback_ && fallback_meta_.nonblocking_fast_path);
}

const WebSocketHandler* Router::match_websocket(std::string_view path, bool& out_admin_only) const noexcept {
    std::array<std::string_view, kMaxRouteSegments> actual_segs{};
    const std::size_t nseg = split_path_segments_stack(path, actual_segs);
    for (const auto& r : ws_routes_) {
        if (!r.has_params) {
            if (r.exact_path == path) {
                out_admin_only = r.admin_only;
                return &r.handler;
            }
            continue;
        }
        if (r.segs.size() == nseg) {
            bool ok = true;
            for (std::size_t i = 0; i < nseg; ++i) {
                if (!match_segment_noexcept(r.segs[i], actual_segs[i])) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                out_admin_only = r.admin_only;
                return &r.handler;
            }
        }
    }
    return nullptr;
}

namespace {

consteval std::array<bool, 256> build_token_lut(bool allow_upper) noexcept {
    std::array<bool, 256> t{};
    for (int c = 'a'; c <= 'z'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (int c = '0'; c <= '9'; ++c) t[static_cast<std::size_t>(c)] = true;
    if (allow_upper) {
        for (int c = 'A'; c <= 'Z'; ++c) t[static_cast<std::size_t>(c)] = true;
    }
    for (char c : std::string_view("!#$%&'*+-.^`_|~")) {
        t[static_cast<unsigned char>(c)] = true;
    }
    return t;
}

consteval std::array<bool, 256> build_authority_lut() noexcept {
    std::array<bool, 256> t{};
    for (int c = 0x21; c <= 0x7e; ++c) t[static_cast<std::size_t>(c)] = true;
    for (char c : std::string_view("/?#@\\,")) {
        t[static_cast<unsigned char>(c)] = false;
    }
    return t;
}

alignas(64) constexpr auto kLowerTokenLut = build_token_lut(false);
alignas(64) constexpr auto kAnyTokenLut = build_token_lut(true);
alignas(64) constexpr auto kAuthorityLut = build_authority_lut();

[[nodiscard]] inline bool is_valid_framed_header_value(std::string_view value) noexcept {
#if defined(__x86_64__)
    // Keep the usual short framed request on the original hot path.
    if (value.size() >= 512) [[unlikely]] {
        if (fsus::detail::has_avx2())
            return fsus::detail::valid_text_avx2(value, fsus::detail::ByteRule::FieldValue);
    }
#endif
    const auto* p = reinterpret_cast<const std::uint8_t*>(value.data());
    const std::size_t n = value.size();
    std::size_t i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t v20 = vdupq_n_u8(0x20u);
    const uint8x16_t vtab = vdupq_n_u8('\t');
    const uint8x16_t v7f = vdupq_n_u8(0x7fu);
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(p + i);
        const uint8x16_t bad = vorrq_u8(
            vandq_u8(vcltq_u8(v, v20), vmvnq_u8(vceqq_u8(v, vtab))),
            vceqq_u8(v, v7f));
        if (vmaxvq_u8(bad) != 0) [[unlikely]] return false;
    }
#elif defined(__SSE2__)
    const __m128i v80 = _mm_set1_epi8(static_cast<char>(0x80u));
    const __m128i v20_bias = _mm_set1_epi8(static_cast<char>(0x20u ^ 0x80u));
    const __m128i vtab = _mm_set1_epi8('\t');
    const __m128i v7f = _mm_set1_epi8(0x7f);
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i lt20 = _mm_cmplt_epi8(_mm_xor_si128(v, v80), v20_bias);
        const __m128i bad = _mm_or_si128(
            _mm_andnot_si128(_mm_cmpeq_epi8(v, vtab), lt20),
            _mm_cmpeq_epi8(v, v7f));
        if (_mm_movemask_epi8(bad) != 0) [[unlikely]] return false;
    }
#endif
    for (; i < n; ++i) {
        const std::uint8_t c = p[i];
        if ((c < 0x20u && c != '\t') || c == 0x7fu) [[unlikely]] return false;
    }
    return true;
}

[[nodiscard]] inline bool is_valid_framed_path(std::string_view value) noexcept {
#if defined(__x86_64__)
    // Keep the usual short framed request on the original hot path.
    if (value.size() >= 512) [[unlikely]] {
        if (fsus::detail::has_avx2())
            return fsus::detail::valid_text_avx2(value, fsus::detail::ByteRule::Path);
    }
#endif
    const auto* p = reinterpret_cast<const std::uint8_t*>(value.data());
    const std::size_t n = value.size();
    std::size_t i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t v20 = vdupq_n_u8(0x20u);
    const uint8x16_t v7f = vdupq_n_u8(0x7fu);
    const uint8x16_t vhash = vdupq_n_u8('#');
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(p + i);
        const uint8x16_t bad = vorrq_u8(vorrq_u8(vcleq_u8(v, v20), vceqq_u8(v, v7f)), vceqq_u8(v, vhash));
        if (vmaxvq_u8(bad) != 0) [[unlikely]] return false;
    }
#elif defined(__SSE2__)
    const __m128i v80 = _mm_set1_epi8(static_cast<char>(0x80u));
    const __m128i v21_bias = _mm_set1_epi8(static_cast<char>(0x21u ^ 0x80u));
    const __m128i v7f = _mm_set1_epi8(0x7f);
    const __m128i vhash = _mm_set1_epi8('#');
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i bad = _mm_or_si128(
            _mm_or_si128(_mm_cmplt_epi8(_mm_xor_si128(v, v80), v21_bias), _mm_cmpeq_epi8(v, v7f)),
            _mm_cmpeq_epi8(v, vhash));
        if (_mm_movemask_epi8(bad) != 0) [[unlikely]] return false;
    }
#endif
    for (; i < n; ++i) {
        const std::uint8_t c = p[i];
        if (c <= 0x20u || c == 0x7fu || c == '#') [[unlikely]] return false;
    }
    return true;
}

[[nodiscard]] inline bool is_valid_token_lower(std::string_view value) noexcept {
    if (value.empty()) return false;
    for (unsigned char c : value) {
        if (!kLowerTokenLut[c]) return false;
    }
    return true;
}

[[nodiscard]] inline bool is_valid_token_any(std::string_view value) noexcept {
    if (value.empty()) return false;
    for (unsigned char c : value) {
        if (!kAnyTokenLut[c]) return false;
    }
    return true;
}

[[nodiscard]] inline bool is_valid_authority_sv(std::string_view value) noexcept {
    if (value.empty()) return false;
    for (unsigned char c : value) {
        if (!kAuthorityLut[c]) return false;
    }
    return true;
}

H2RequestStatus prepare_framed_request(
    std::span<http2::hpack::Header> fields, bool end_stream,
    std::string_view expected_scheme, bool is_https,
    Request& request, std::optional<std::size_t>& content_length) {
    request.reset_framed_parse_for_reuse(true);
    const std::size_t prev_hdr_cnt = request.headers.size();
    content_length.reset();
    const auto reject = [&](H2RequestStatus status) {
        request.cookies.clear();
        request.query_params.clear();
        request.raw_query.clear();
        request.headers.clear();
        return status;
    };

    std::optional<std::string_view> method, scheme, target, authority, host;
    std::optional<std::size_t> declared;
    std::size_t regular = 0;

    for (const auto& f : fields) {
        const std::string_view name = f.name, value = f.value;
        if (name.empty()) [[unlikely]] {
            return reject(H2RequestStatus::Malformed);
        }
        if (name.front() == ':') {
            if (regular != 0) [[unlikely]] { return reject(H2RequestStatus::Malformed); }
            std::optional<std::string_view>* slot = nullptr;
            bool is_path = false;
            switch (name.size()) {
                case 5:
                    if (name == ":path") { slot = &target; is_path = true; }
                    break;
                case 7:
                    if (name == ":method") slot = &method;
                    else if (name == ":scheme") slot = &scheme;
                    break;
                case 10:
                    if (name == ":authority") slot = &authority;
                    break;
                default:
                    break;
            }
            if (!slot || slot->has_value()) [[unlikely]] { return reject(H2RequestStatus::Malformed); }
            if (is_path) {
                // Single-pass SIMD strict :path validation: rejects CTLs, SP/TAB (hence OWS), DEL, and '#'.
                if (!is_valid_framed_path(value)) [[unlikely]] {
                    return reject(H2RequestStatus::Malformed);
                }
            } else {
                if (trim_ows(value) != value || !is_valid_framed_header_value(value)) [[unlikely]] {
                    return reject(H2RequestStatus::Malformed);
                }
            }
            *slot = value;
            continue;
        }
        if (trim_ows(value) != value || !is_valid_framed_header_value(value)) [[unlikely]] {
            return reject(H2RequestStatus::Malformed);
        }
        ++regular;
        if (!is_valid_token_lower(name)) [[unlikely]] { return reject(H2RequestStatus::Malformed); }
        switch (name.size()) {
            case 2:
                if (name == "te" && !ascii_iequals(value, "trailers")) [[unlikely]] {
                    return reject(H2RequestStatus::Malformed);
                }
                break;
            case 4:
                if (name == "host") {
                    if (host) [[unlikely]] { return reject(H2RequestStatus::Malformed); }
                    host = value;
                }
                break;
            case 7:
                if (name == "upgrade") [[unlikely]] { return reject(H2RequestStatus::Malformed); }
                break;
            case 10:
                if (name == "connection" || name == "keep-alive") [[unlikely]] {
                    return reject(H2RequestStatus::Malformed);
                }
                break;
            case 14:
                if (name == "content-length") {
                    if (declared || value.empty()) [[unlikely]] { return reject(H2RequestStatus::Malformed); }
                    std::size_t length = 0;
                    const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), length);
                    if (ec != std::errc{} || end != value.data() + value.size()) [[unlikely]] {
                        return reject(H2RequestStatus::Malformed);
                    }
                    if (length > kMaxHttpBodyBytes) [[unlikely]] {
                        return reject(H2RequestStatus::BodyTooLarge);
                    }
                    declared = length;
                }
                break;
            case 16:
                if (name == "proxy-connection") [[unlikely]] { return reject(H2RequestStatus::Malformed); }
                break;
            case 17:
                if (name == "transfer-encoding") [[unlikely]] { return reject(H2RequestStatus::Malformed); }
                break;
            default:
                break;
        }
    }
    if (!method || !is_valid_token_any(*method)) [[unlikely]] { return reject(H2RequestStatus::Malformed); }
    if (*method == "CONNECT" || (target && *target == "*")) [[unlikely]] { return reject(H2RequestStatus::Unsupported); }
    if (!scheme || !target || target->empty() || target->front() != '/' || (!authority && !host)) [[unlikely]] {
        return reject(H2RequestStatus::Malformed);
    }
    if (*scheme != expected_scheme) [[unlikely]] { return reject(H2RequestStatus::Unsupported); }
    const auto canonical_host = authority ? *authority : *host;
    if (!is_valid_authority_sv(canonical_host) ||
        (host && (!is_valid_authority_sv(*host) || !ascii_iequals(canonical_host, *host)))) [[unlikely]] {
        return reject(H2RequestStatus::Malformed);
    }
    if (end_stream && declared.value_or(0) != 0) [[unlikely]] { return reject(H2RequestStatus::Malformed); }
    if (!assign_request_target(*target, request)) [[unlikely]] {
        request.reset_for_reuse();
        return H2RequestStatus::Malformed;
    }

    if (*method == "GET") [[likely]] {
        request.method = Method::Get;
        assign_if_changed(request.raw_method, "GET");
    } else {
        assign_request_method(*method, request);
    }
    assign_if_changed(request.scheme, expected_scheme);
    request.is_https = is_https;
    assign_if_changed(request.host, canonical_host);
    if (request.headers.capacity() < regular) request.headers.reserve(regular);
    std::size_t hdr_idx = 0;
    std::size_t cookie_idx = std::numeric_limits<std::size_t>::max();
    for (auto& f : fields) {
        if (f.name.front() == ':') continue;
        if (f.name.size() == 6 && f.name == "cookie") {
            if (cookie_idx != std::numeric_limits<std::size_t>::max()) {
                request.headers[cookie_idx].value += "; ";
                request.headers[cookie_idx].value += f.value;
                continue;
            }
            cookie_idx = hdr_idx;
        }
        if (hdr_idx < prev_hdr_cnt) {
            auto& slot = request.headers[hdr_idx];
            slot.name.swap(f.name);
            slot.value.swap(f.value);
            request.index_header_slot(slot.name, hdr_idx);
        } else {
            request.add_header(std::move(f.name), std::move(f.value));
        }
        ++hdr_idx;
    }
    if (hdr_idx < prev_hdr_cnt) request.headers.resize(hdr_idx);
    request.mark_headers_indexed();
    if (cookie_idx != std::numeric_limits<std::size_t>::max()) {
        const auto& cookie = request.headers[cookie_idx].value;
        if (request.cookies.raw().empty() || !same_bytes(request.cookies.raw(), cookie)) {
            request.cookies.clear();
            parse_cookies(cookie, request.cookies);
        }
    } else {
        request.cookies.clear();
    }
    content_length = declared;
    return H2RequestStatus::Ok;
}

} // namespace

H2RequestStatus prepare_h2c_request(
    std::span<http2::hpack::Header> fields, bool end_stream,
    Request& request, std::optional<std::size_t>& content_length) {
    // Cleartext origin: the trusted proxy pipeline, not a request pseudo-field,
    // is responsible for upgrading transport security.
    return prepare_framed_request(fields, end_stream, "http", false, request, content_length);
}

H2RequestStatus prepare_h3_request(
    std::span<http2::hpack::Header> fields, bool end_stream,
    Request& request, std::optional<std::size_t>& content_length) {
    // Native HTTP/3 always runs over QUIC v1 + TLS 1.3.
    return prepare_framed_request(fields, end_stream, "https", true, request, content_length);
}

} // namespace fsus::http
