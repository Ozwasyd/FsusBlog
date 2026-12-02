module;

#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#if defined(__SSSE3__)
#include <tmmintrin.h>
#endif

module fsus.markdown;

import std;
import fsus.types;

namespace fsus::markdown {

namespace {

constexpr std::size_t MaxHeadingWorkUnits = 2'000'000;
constexpr std::size_t MaxHeadingsCount = 2048;

struct InlineByteClass {
    std::array<bool, 256> flags{};
#if defined(__aarch64__) || defined(__SSSE3__)
    std::array<std::uint8_t, 16> low_masks{};
#endif

    constexpr explicit InlineByteClass(std::string_view bytes) {
        for (unsigned char c : bytes) {
            flags[c] = true;
#if defined(__aarch64__) || defined(__SSSE3__)
            // A byte matches if its low-nibble row contains the bit for its high nibble.
            low_masks[c & 15u] |= 1u << (c >> 4);
#endif
        }
    }
};

constexpr InlineByteClass TextInlineSyntax{"\\`![*_~"};
constexpr InlineByteClass HtmlInlineSyntax{"\\`$![*_~&<>\"'"};
constexpr InlineByteClass HtmlEscapeSyntax{"&<>\"'"};
#if defined(__aarch64__) || defined(__SSSE3__)
constexpr std::array<std::uint8_t, 16> InlineHighMasks{1, 2, 4, 8, 16, 32, 64, 128};
#endif

template <const InlineByteClass& syntax>
[[nodiscard]] std::size_t plain_inline_end(std::string_view line, std::size_t pos) noexcept {
    if (pos == line.size() || syntax.flags[static_cast<unsigned char>(line[pos])]) return pos;

#if defined(__aarch64__)
    const auto low_masks = vld1q_u8(syntax.low_masks.data());
    const auto high_masks = vld1q_u8(InlineHighMasks.data());
    const auto nibble = vdupq_n_u8(15);
    for (; line.size() - pos >= 16; pos += 16) {
        const auto bytes = vld1q_u8(reinterpret_cast<const std::uint8_t*>(line.data() + pos));
        const auto lo = vqtbl1q_u8(low_masks, vandq_u8(bytes, nibble));
        const auto hi = vqtbl1q_u8(high_masks, vshrq_n_u8(bytes, 4));
        const auto hit = vtstq_u8(lo, hi);
        const auto mask64 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hit), 4)), 0);
        if (mask64 != 0) return pos + (static_cast<std::size_t>(std::countr_zero(mask64)) >> 2);
    }
#elif defined(__SSSE3__)
    const auto low_masks = _mm_loadu_si128(reinterpret_cast<const __m128i*>(syntax.low_masks.data()));
    const auto high_masks = _mm_loadu_si128(reinterpret_cast<const __m128i*>(InlineHighMasks.data()));
    const auto nibble = _mm_set1_epi8(15);
    for (; line.size() - pos >= 16; pos += 16) {
        const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(line.data() + pos));
        const auto lo = _mm_shuffle_epi8(low_masks, _mm_and_si128(bytes, nibble));
        const auto hi = _mm_shuffle_epi8(high_masks, _mm_and_si128(_mm_srli_epi16(bytes, 4), nibble));
        const auto equal = _mm_cmpeq_epi8(_mm_and_si128(lo, hi), _mm_setzero_si128());
        const auto matches = static_cast<unsigned>(_mm_movemask_epi8(equal)) ^ 0xffffu;
        if (matches != 0) return pos + std::countr_zero(matches);
    }
#endif

    while (pos < line.size() && !syntax.flags[static_cast<unsigned char>(line[pos])]) ++pos;
    return pos;
}

void append_html_escaped(std::string& out, std::string_view s) {
    std::size_t pos = 0;
    const std::size_t n = s.size();
    while (pos < n) {
        const std::size_t end = plain_inline_end<HtmlEscapeSyntax>(s, pos);
        if (end != pos) {
            out.append(s.data() + pos, end - pos);
            pos = end;
            if (pos == n) break;
        }
        switch (s[pos++]) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: break;
        }
    }
}

bool is_safe_url(std::string_view url, bool allow_private_attachment) noexcept {
    while (!url.empty() && (url.front() == ' ' || url.front() == '\t')) url.remove_prefix(1);
    while (!url.empty() && (url.back() == ' ' || url.back() == '\t')) url.remove_suffix(1);
    if (url.empty()) return false;
    for (unsigned char c : url) {
        if (c < 0x20u || c == 0x7Fu) return false;
    }
    if (url.front() == '/' && (url.size() == 1 || url[1] != '/')) return true;
    if (url.front() == '#') return true;

    char lower_buf[24];
    const std::size_t n = std::min<std::size_t>(url.size(), sizeof(lower_buf));
    for (std::size_t i = 0; i < n; ++i) {
        char c = url[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        lower_buf[i] = c;
    }
    const std::string_view lower(lower_buf, n);
    if (lower.starts_with("https://") || lower.starts_with("http://") || lower.starts_with("mailto:")) {
        return true;
    }
    if (allow_private_attachment && lower.starts_with("fsus-media:")) {
        return true;
    }
    // Allow relative path without scheme colon before first '/'
    auto colon = url.find(':');
    auto slash = url.find('/');
    return colon == std::string_view::npos || (slash != std::string_view::npos && slash < colon);
}

std::string make_slug(std::string_view text, std::unordered_map<std::string, int>& used_counts) {
    std::string base;
    base.reserve(text.size());
    bool prev_dash = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        auto c = static_cast<unsigned char>(text[i]);
        if (c >= 'A' && c <= 'Z') {
            base.push_back(static_cast<char>(c - 'A' + 'a'));
            prev_dash = false;
        } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80u) {
            base.push_back(static_cast<char>(c));
            prev_dash = false;
        } else if (c == ' ' || c == '-' || c == '_') {
            if (!base.empty() && !prev_dash) {
                base.push_back('-');
                prev_dash = true;
            }
        }
    }
    while (!base.empty() && base.back() == '-') base.pop_back();
    if (base.empty()) base = "section";
    int& cnt = used_counts[base];
    if (cnt++ == 0) return base;
    char num[16];
    auto [ptr, ec] = std::to_chars(num, num + sizeof(num), cnt - 1);
    (void)ec;
    base.push_back('-');
    base.append(num, static_cast<std::size_t>(ptr - num));
    return base;
}

std::string_view trim_inline_text(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
}

std::string_view strip_inline_markdown_to_text(std::string_view line, std::string& scratch) {
    std::size_t pos = plain_inline_end<TextInlineSyntax>(line, 0);
    if (pos == line.size()) return trim_inline_text(line);

    scratch.assign(line.substr(0, pos));
    while (pos < line.size()) {
        const char c = line[pos];
        if (c == '`') {
            ++pos;
            const auto end = std::min(line.find('`', pos), line.size());
            scratch.append(line.substr(pos, end - pos));
            pos = end < line.size() ? end + 1 : end;
        } else if (c == '[' || (c == '!' && pos + 1 < line.size() && line[pos + 1] == '[')) {
            pos += c == '[' ? 1 : 2;
            const auto end = std::min(line.find(']', pos), line.size());
            scratch.append(line.substr(pos, end - pos));
            pos = end < line.size() ? end + 1 : end;
            if (pos < line.size() && line[pos] == '(') {
                int depth = 1;
                ++pos;
                while (pos < line.size() && depth > 0) {
                    if (line[pos] == '(') ++depth;
                    else if (line[pos] == ')') --depth;
                    ++pos;
                }
            }
        } else if (c == '*' || c == '_' || c == '~') {
            ++pos;
        } else if (c == '\\' && pos + 1 < line.size()) {
            scratch.push_back(line[pos + 1]);
            pos += 2;
        } else {
            // A lone '!' or final backslash survives as a literal.
            const auto end = plain_inline_end<TextInlineSyntax>(line, pos + 1);
            scratch.append(line.substr(pos, end - pos));
            pos = end;
            continue;
        }
        const auto end = plain_inline_end<TextInlineSyntax>(line, pos);
        scratch.append(line.substr(pos, end - pos));
        pos = end;
    }
    return trim_inline_text(scratch);
}

void render_inlines(std::string& out, std::string_view line, const HtmlRenderOptions& opts, bool* saw_math = nullptr) {
    std::size_t i = 0;
    const std::size_t n = line.size();
    // Avoid O(N^2) rescans on unmatched delimiters in adversarial lines
    std::uint16_t no_close_mask = 0;
    constexpr std::uint16_t kNoTick1  = 1u << 0;
    constexpr std::uint16_t kNoDol1   = 1u << 1;
    constexpr std::uint16_t kNoDol2   = 1u << 2;
    constexpr std::uint16_t kNoRBrack = 1u << 3;
    constexpr std::uint16_t kNoRParen = 1u << 4;
    constexpr std::uint16_t kNoStar2  = 1u << 5;
    constexpr std::uint16_t kNoUnder2 = 1u << 6;
    constexpr std::uint16_t kNoTilde2 = 1u << 7;
    constexpr std::uint16_t kNoStar1  = 1u << 8;
    constexpr std::uint16_t kNoUnder1 = 1u << 9;

    while (i < n) {
        const auto plain_end = plain_inline_end<HtmlInlineSyntax>(line, i);
        if (plain_end != i) {
            out.append(line.data() + i, plain_end - i);
            i = plain_end;
            if (i == n) break;
        }
        if (line[i] == '\\' && i + 1 < n) {
            append_html_escaped(out, line.substr(i + 1, 1));
            i += 2;
            continue;
        }
        if (line[i] == '`') {
            std::size_t ticks = 1;
            while (i + ticks < n && line[i + ticks] == '`') ++ticks;
            if (ticks > 1 || (no_close_mask & kNoTick1) == 0) {
                std::string_view delim = line.substr(i, ticks);
                auto close = line.find(delim, i + ticks);
                if (close != std::string_view::npos) {
                    out += "<code>";
                    append_html_escaped(out, line.substr(i + ticks, close - (i + ticks)));
                    out += "</code>";
                    i = close + ticks;
                    continue;
                }
                if (ticks == 1) no_close_mask |= kNoTick1;
            }
        }
        if (line[i] == '$') {
            const bool dbl = (i + 1 < n && line[i + 1] == '$');
            const std::uint16_t bit = dbl ? kNoDol2 : kNoDol1;
            if ((no_close_mask & bit) == 0) {
                std::string_view d = dbl ? "$$" : "$";
                auto close = line.find(d, i + d.size());
                if (close != std::string_view::npos && close > i + d.size()) {
                    if (saw_math) *saw_math = true;
                    out += dbl ? "<span class=\"fsus-math-display\">" : "<span class=\"fsus-math-inline\">";
                    append_html_escaped(out, line.substr(i + d.size(), close - (i + d.size())));
                    out += "</span>";
                    i = close + d.size();
                    continue;
                }
                if (close == std::string_view::npos) no_close_mask |= bit;
            }
        }
        if (((line[i] == '!' && i + 1 < n && line[i + 1] == '[') || line[i] == '[') &&
            (no_close_mask & (kNoRBrack | kNoRParen)) == 0) {
            bool is_img = (line[i] == '!');
            std::size_t lb = is_img ? (i + 1) : i;
            auto rb = line.find(']', lb + 1);
            if (rb == std::string_view::npos) {
                no_close_mask |= kNoRBrack;
            } else if (rb + 1 < n && line[rb + 1] == '(') {
                auto rp = line.find(')', rb + 2);
                if (rp == std::string_view::npos) {
                    no_close_mask |= kNoRParen;
                } else {
                    std::string_view label = line.substr(lb + 1, rb - (lb + 1));
                    std::string_view url = line.substr(rb + 2, rp - (rb + 2));
                    if (is_safe_url(url, opts.allow_private_attachment_urls)) {
                        if (is_img) {
                            out += "<img src=\"";
                            append_html_escaped(out, url);
                            out += "\" alt=\"";
                            append_html_escaped(out, label);
                            out += "\" loading=\"lazy\" />";
                        } else {
                            out += "<a href=\"";
                            append_html_escaped(out, url);
                            out += "\" rel=\"noopener noreferrer\">";
                            render_inlines(out, label, opts, saw_math);
                            out += "</a>";
                        }
                    } else {
                        append_html_escaped(out, label);
                    }
                    i = rp + 1;
                    continue;
                }
            }
        }
        if (i + 1 < n && ((line[i] == '*' && line[i + 1] == '*') || (line[i] == '_' && line[i + 1] == '_'))) {
            const std::uint16_t bit = (line[i] == '*') ? kNoStar2 : kNoUnder2;
            if ((no_close_mask & bit) == 0) {
                std::string_view d = line.substr(i, 2);
                auto close = line.find(d, i + 2);
                if (close != std::string_view::npos && close > i + 2) {
                    out += "<strong>";
                    render_inlines(out, line.substr(i + 2, close - (i + 2)), opts, saw_math);
                    out += "</strong>";
                    i = close + 2;
                    continue;
                }
                if (close == std::string_view::npos) no_close_mask |= bit;
            }
        }
        if (i + 1 < n && line[i] == '~' && line[i + 1] == '~') {
            if ((no_close_mask & kNoTilde2) == 0) {
                auto close = line.find("~~", i + 2);
                if (close != std::string_view::npos && close > i + 2) {
                    out += "<del>";
                    render_inlines(out, line.substr(i + 2, close - (i + 2)), opts, saw_math);
                    out += "</del>";
                    i = close + 2;
                    continue;
                }
                if (close == std::string_view::npos) no_close_mask |= kNoTilde2;
            }
        }
        if (line[i] == '*' || line[i] == '_') {
            const char d = line[i];
            const std::uint16_t bit = (d == '*') ? kNoStar1 : kNoUnder1;
            if ((no_close_mask & bit) == 0) {
                auto close = line.find(d, i + 1);
                if (close != std::string_view::npos && close > i + 1) {
                    out += "<em>";
                    render_inlines(out, line.substr(i + 1, close - (i + 1)), opts, saw_math);
                    out += "</em>";
                    i = close + 1;
                    continue;
                }
                if (close == std::string_view::npos) no_close_mask |= bit;
            }
        }
        append_html_escaped(out, line.substr(i, 1));
        ++i;
    }
}

std::vector<std::string_view> split_table_cells(std::string_view row) {
    while (!row.empty() && (row.front() == ' ' || row.front() == '\t')) row.remove_prefix(1);
    while (!row.empty() && (row.back() == ' ' || row.back() == '\t')) row.remove_suffix(1);
    if (!row.empty() && row.front() == '|') row.remove_prefix(1);
    if (!row.empty() && row.back() == '|') row.remove_suffix(1);

    std::vector<std::string_view> cells;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= row.size(); ++i) {
        if (i == row.size() || (row[i] == '|' && (i == 0 || row[i - 1] != '\\'))) {
            auto c = row.substr(start, i - start);
            while (!c.empty() && (c.front() == ' ' || c.front() == '\t')) c.remove_prefix(1);
            while (!c.empty() && (c.back() == ' ' || c.back() == '\t')) c.remove_suffix(1);
            cells.push_back(c);
            start = i + 1;
            if (cells.size() > 64) break; // Bound table expansion matching V2 HtmlDocumentExport
        }
    }
    return cells;
}

bool is_table_delimiter_row(std::string_view line, std::size_t expected_cols) {
    if (line.find('|') == std::string_view::npos) return false;
    auto cells = split_table_cells(line);
    if (cells.size() != expected_cols || cells.empty()) return false;
    for (auto c : cells) {
        if (c.empty()) return false;
        if (c.front() == ':') c.remove_prefix(1);
        if (!c.empty() && c.back() == ':') c.remove_suffix(1);
        if (c.size() < 3) return false;
        for (char ch : c) if (ch != '-') return false;
    }
    return true;
}

} // namespace

SyntaxFeatures analyze_markdown(std::string_view markdown, bool enforce_author_budget) {
    if (enforce_author_budget && markdown.size() > 1048576) {
        throw AuthorHeadingBudgetError();
    }
    SyntaxFeatures feat{};
    std::unordered_map<std::string, int> slug_counts;
    std::string inline_scratch;
    std::size_t work = 0;

    bool in_fence = false;
    char fence_char = 0;
    std::size_t fence_len = 0;
    bool in_math_block = false;

    std::size_t pos = 0;
    int line_no = 0;
    while (pos <= markdown.size()) {
        std::size_t nl = markdown.find('\n', pos);
        std::size_t line_end = (nl == std::string_view::npos) ? markdown.size() : nl;
        std::string_view raw_line = markdown.substr(pos, line_end - pos);
        std::string_view line = raw_line;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        ++line_no;

        work += 16 + line.size();
        if (enforce_author_budget && work > MaxHeadingWorkUnits) {
            throw AuthorHeadingBudgetError();
        }

        std::string_view trimmed = line;
        std::size_t indent = 0;
        while (indent < 4 && !trimmed.empty() && trimmed.front() == ' ') {
            trimmed.remove_prefix(1);
            ++indent;
        }

        if (in_fence) {
            if (trimmed.size() >= fence_len && trimmed[0] == fence_char) {
                std::size_t k = 0;
                while (k < trimmed.size() && trimmed[k] == fence_char) ++k;
                std::string_view rest = trimmed.substr(k);
                while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
                if (k >= fence_len && rest.empty()) {
                    in_fence = false;
                }
            }
        } else if (in_math_block) {
            if (trimmed == "$$") in_math_block = false;
        } else {
            if (trimmed.size() >= 3 && (trimmed.starts_with("```") || trimmed.starts_with("~~~"))) {
                in_fence = true;
                feat.has_code_fence = true;
                fence_char = trimmed[0];
                fence_len = 0;
                while (fence_len < trimmed.size() && trimmed[fence_len] == fence_char) ++fence_len;
                std::string_view info = trimmed.substr(fence_len);
                while (!info.empty() && (info.front() == ' ' || info.front() == '\t')) info.remove_prefix(1);
                if (info.starts_with("mermaid")) feat.has_mermaid = true;
                else if (info.starts_with("math") || info.starts_with("latex")) feat.has_math = true;
            } else if (trimmed == "$$") {
                in_math_block = true;
                feat.has_math = true;
            } else if (!trimmed.empty() && trimmed.front() == '#') {
                int lvl = 0;
                while (static_cast<std::size_t>(lvl) < trimmed.size() && lvl < 7 && trimmed[static_cast<std::size_t>(lvl)] == '#') {
                    ++lvl;
                }
                if (lvl >= 1 && lvl <= 6 && (static_cast<std::size_t>(lvl) == trimmed.size() ||
                    trimmed[static_cast<std::size_t>(lvl)] == ' ' || trimmed[static_cast<std::size_t>(lvl)] == '\t')) {
                    std::string_view htext = trimmed.substr(static_cast<std::size_t>(lvl));
                    while (!htext.empty() && (htext.front() == ' ' || htext.front() == '\t')) htext.remove_prefix(1);
                    while (!htext.empty() && (htext.back() == ' ' || htext.back() == '\t')) htext.remove_suffix(1);
                    while (!htext.empty() && htext.back() == '#') htext.remove_suffix(1);
                    while (!htext.empty() && (htext.back() == ' ' || htext.back() == '\t')) htext.remove_suffix(1);

                    if (enforce_author_budget && feat.headings.size() >= MaxHeadingsCount) {
                        throw AuthorHeadingBudgetError();
                    }
                    const auto clean = strip_inline_markdown_to_text(htext, inline_scratch);
                    std::string slug = make_slug(clean, slug_counts);
                    feat.headings.push_back(HeadingItem{
                        .level = lvl,
                        .line_number = line_no,
                        .byte_offset = static_cast<std::uint32_t>(pos),
                        .byte_length = static_cast<std::uint32_t>(raw_line.size()),
                        .text = std::string(clean),
                        .slug = std::move(slug),
                    });
                }
            } else {
                if (!feat.has_task_list &&
                    (trimmed.starts_with("- [ ] ") || trimmed.starts_with("- [x] ") || trimmed.starts_with("- [X] ") ||
                     trimmed.starts_with("* [ ] ") || trimmed.starts_with("* [x] "))) {
                    feat.has_task_list = true;
                }
                if (!feat.has_footnote && trimmed.find("[^") != std::string_view::npos) feat.has_footnote = true;
                if (!feat.has_math && trimmed.find('$') != std::string_view::npos) feat.has_math = true;
                if (!feat.has_table && trimmed.find('|') != std::string_view::npos) feat.has_table = true;
            }
        }

        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return feat;
}

std::string render_safe_html(std::string_view markdown, HtmlRenderOptions opts) {
    std::vector<std::string_view> lines;
    {
        std::size_t pos = 0;
        while (pos <= markdown.size()) {
            std::size_t nl = markdown.find('\n', pos);
            std::size_t end = (nl == std::string_view::npos) ? markdown.size() : nl;
            std::string_view l = markdown.substr(pos, end - pos);
            if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
            lines.push_back(l);
            if (nl == std::string_view::npos) break;
            pos = nl + 1;
        }
    }

    std::string html;
    html.reserve(markdown.size() + 256);
    std::unordered_map<std::string, int> slug_counts;
    std::string inline_scratch;

    // Keep the opening blocks eager. Each complete group becomes a single
    // offscreen layout boundary in the public article stylesheet.
    constexpr std::size_t group_size = 32;
    const bool group_prose = opts.group_article_paragraphs && markdown.size() >= 64 * 1024;
    std::size_t blocks = 0;
    std::size_t plain_count = 0;
    std::string pending_group;
    std::string para_buf;
    auto flush_pending_group = [&]() {
        if (!pending_group.empty()) {
            html.append(pending_group);
            pending_group.clear();
            plain_count = 0;
        }
    };

    static constexpr std::array<std::string_view, 7> kOpenH = {"", "<h1", "<h2", "<h3", "<h4", "<h5", "<h6"};
    static constexpr std::array<std::string_view, 7> kCloseH = {"", "</h1>\n", "</h2>\n", "</h3>\n", "</h4>\n", "</h5>\n", "</h6>\n"};

    std::size_t i = 0;
    while (i < lines.size()) {
        std::string_view line = lines[i];
        std::string_view trimmed = line;
        while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) trimmed.remove_prefix(1);

        if (trimmed.empty()) {
            ++i;
            continue;
        }

        ++blocks;

        // Fenced code block
        if (trimmed.starts_with("```") || trimmed.starts_with("~~~")) {
            flush_pending_group();
            char fc = trimmed[0];
            std::size_t flen = 0;
            while (flen < trimmed.size() && trimmed[flen] == fc) ++flen;
            std::string_view lang = trimmed.substr(flen);
            while (!lang.empty() && (lang.front() == ' ' || lang.front() == '\t')) lang.remove_prefix(1);
            auto sp = lang.find(' ');
            if (sp != std::string_view::npos) lang = lang.substr(0, sp);

            if (!lang.empty()) {
                html += "<pre><code class=\"language-";
                append_html_escaped(html, lang);
                html += "\">";
            } else {
                html += "<pre><code>";
            }
            ++i;
            while (i < lines.size()) {
                std::string_view cl = lines[i];
                std::string_view ct = cl;
                while (!ct.empty() && ct.front() == ' ') ct.remove_prefix(1);
                if (ct.size() >= flen && ct[0] == fc) {
                    std::size_t k = 0;
                    while (k < ct.size() && ct[k] == fc) ++k;
                    if (k >= flen) { ++i; break; }
                }
                append_html_escaped(html, cl);
                html.push_back('\n');
                ++i;
            }
            html += "</code></pre>\n";
            continue;
        }

        // Horizontal rule
        if (trimmed == "---" || trimmed == "***" || trimmed == "___") {
            flush_pending_group();
            html += "<hr />\n";
            ++i;
            continue;
        }

        // ATX Heading
        if (trimmed.front() == '#') {
            int lvl = 0;
            while (static_cast<std::size_t>(lvl) < trimmed.size() && lvl < 7 && trimmed[static_cast<std::size_t>(lvl)] == '#') ++lvl;
            if (lvl >= 1 && lvl <= 6 && (static_cast<std::size_t>(lvl) == trimmed.size() || trimmed[static_cast<std::size_t>(lvl)] == ' ')) {
                flush_pending_group();
                std::string_view htext = trimmed.substr(static_cast<std::size_t>(lvl));
                while (!htext.empty() && htext.front() == ' ') htext.remove_prefix(1);
                while (!htext.empty() && htext.back() == '#') htext.remove_suffix(1);
                while (!htext.empty() && htext.back() == ' ') htext.remove_suffix(1);

                const auto clean = strip_inline_markdown_to_text(htext, inline_scratch);
                std::string slug = make_slug(clean, slug_counts);
                html.append(kOpenH[static_cast<std::size_t>(lvl)]);
                if (opts.add_heading_ids) {
                    html += " id=\"";
                    append_html_escaped(html, slug);
                    html += "\"";
                }
                html.push_back('>');
                render_inlines(html, htext, opts);
                html.append(kCloseH[static_cast<std::size_t>(lvl)]);
                ++i;
                continue;
            }
        }

        // Blockquote
        if (trimmed.front() == '>') {
            flush_pending_group();
            html += "<blockquote>\n";
            while (i < lines.size()) {
                std::string_view ql = lines[i];
                std::string_view qt = ql;
                while (!qt.empty() && qt.front() == ' ') qt.remove_prefix(1);
                if (qt.empty() || qt.front() != '>') break;
                qt.remove_prefix(1);
                if (!qt.empty() && qt.front() == ' ') qt.remove_prefix(1);
                html += "<p>";
                render_inlines(html, qt, opts);
                html += "</p>\n";
                ++i;
            }
            html += "</blockquote>\n";
            continue;
        }

        // GFM Table
        if (i + 1 < lines.size() && trimmed.find('|') != std::string_view::npos) {
            auto hdr_cells = split_table_cells(trimmed);
            if (!hdr_cells.empty() && is_table_delimiter_row(lines[i + 1], hdr_cells.size())) {
                flush_pending_group();
                html += "<table><thead><tr>";
                for (auto c : hdr_cells) {
                    html += "<th>";
                    render_inlines(html, c, opts);
                    html += "</th>";
                }
                html += "</tr></thead><tbody>";
                i += 2;
                while (i < lines.size() && lines[i].find('|') != std::string_view::npos) {
                    auto rcells = split_table_cells(lines[i]);
                    html += "<tr>";
                    for (std::size_t col = 0; col < hdr_cells.size(); ++col) {
                        html += "<td>";
                        if (col < rcells.size()) render_inlines(html, rcells[col], opts);
                        html += "</td>";
                    }
                    html += "</tr>";
                    ++i;
                }
                html += "</tbody></table>\n";
                continue;
            }
        }

        // Unordered list
        if (trimmed.starts_with("- ") || trimmed.starts_with("* ") || trimmed.starts_with("+ ")) {
            flush_pending_group();
            html += "<ul>\n";
            while (i < lines.size()) {
                std::string_view lt = lines[i];
                while (!lt.empty() && lt.front() == ' ') lt.remove_prefix(1);
                if (!(lt.starts_with("- ") || lt.starts_with("* ") || lt.starts_with("+ "))) break;
                lt.remove_prefix(2);
                html += "<li>";
                if (lt.starts_with("[ ] ")) {
                    html += "<input type=\"checkbox\" disabled /> ";
                    lt.remove_prefix(4);
                } else if (lt.starts_with("[x] ") || lt.starts_with("[X] ")) {
                    html += "<input type=\"checkbox\" checked disabled /> ";
                    lt.remove_prefix(4);
                }
                render_inlines(html, lt, opts);
                html += "</li>\n";
                ++i;
            }
            html += "</ul>\n";
            continue;
        }

        // Ordered list
        auto is_ordered_item = [](std::string_view s, std::string_view& rest) -> bool {
            std::size_t d = 0;
            while (d < s.size() && s[d] >= '0' && s[d] <= '9') ++d;
            if (d > 0 && d + 1 < s.size() && s[d] == '.' && s[d + 1] == ' ') {
                rest = s.substr(d + 2);
                return true;
            }
            return false;
        };
        std::string_view ol_rest;
        if (is_ordered_item(trimmed, ol_rest)) {
            flush_pending_group();
            html += "<ol>\n";
            while (i < lines.size()) {
                std::string_view lt = lines[i];
                while (!lt.empty() && lt.front() == ' ') lt.remove_prefix(1);
                std::string_view item_text;
                if (!is_ordered_item(lt, item_text)) break;
                html += "<li>";
                render_inlines(html, item_text, opts);
                html += "</li>\n";
                ++i;
            }
            html += "</ol>\n";
            continue;
        }

        // Paragraph (raw HTML tags in markdown are escaped via render_inlines!)
        const bool may_group = group_prose && blocks > group_size;
        std::string& target = may_group ? para_buf : html;
        if (may_group) para_buf.clear();
        target += "<p>";
        const auto text_start = target.size();
        bool first_p = true;
        while (i < lines.size()) {
            std::string_view pt = lines[i];
            while (!pt.empty() && pt.front() == ' ') pt.remove_prefix(1);
            if (pt.empty() || pt.front() == '#' || pt.front() == '>' ||
                pt.starts_with("```") || pt.starts_with("~~~") ||
                pt.starts_with("- ") || pt.starts_with("* ") || pt.starts_with("+ ")) {
                break;
            }
            if (!first_p) target.push_back('\n');
            first_p = false;
            render_inlines(target, pt, opts);
            ++i;
        }
        // Any literal '<' emitted inside this paragraph came from the inline
        // renderer. Keep links, code, emphasized text and media outside groups.
        const bool plain = may_group && target.find('<', text_start) == std::string::npos;
        target += "</p>\n";
        if (may_group) {
            if (plain) {
                pending_group.append(para_buf);
                if (++plain_count == group_size) {
                    html += "<div class=\"article-prose-group\">";
                    html.append(pending_group);
                    html += "</div>";
                    pending_group.clear();
                    plain_count = 0;
                }
            } else {
                flush_pending_group();
                html.append(para_buf);
            }
        }
    }
    flush_pending_group();
    return html;
}

namespace {
constexpr std::size_t kSummaryBytes = 240;
constexpr std::size_t kSummaryLookahead = kSummaryBytes + 1;

template <bool summary_only>
ExtractedSearchDocument extract_text(std::string_view markdown) {
    ExtractedSearchDocument doc{};
    if constexpr (summary_only) doc.body_text.reserve(std::min(markdown.size(), kSummaryLookahead));
    else doc.body_text.reserve(markdown.size());
    const auto append = [](std::string& dest, std::string_view text) {
        if constexpr (summary_only) {
            dest.append(text.substr(0, kSummaryLookahead - dest.size()));
        } else {
            dest.append(text);
        }
    };

    bool in_fence = false;
    char fence_char = 0;
    std::size_t fence_len = 0;
    std::string cur_code;
    std::string inline_scratch;

    std::size_t pos = 0;
    while (pos <= markdown.size()) {
        std::size_t nl = markdown.find('\n', pos);
        std::size_t end = (nl == std::string_view::npos) ? markdown.size() : nl;
        std::string_view line = markdown.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

        std::string_view trimmed = line;
        while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) trimmed.remove_prefix(1);

        if (in_fence) {
            if (trimmed.size() >= fence_len && trimmed[0] == fence_char) {
                std::size_t k = 0;
                while (k < trimmed.size() && trimmed[k] == fence_char) ++k;
                if (k >= fence_len) {
                    in_fence = false;
                    if (!cur_code.empty()) {
                        append(doc.body_text, cur_code);
                        append(doc.body_text, "\n");
                        if constexpr (!summary_only) doc.code_blocks.push_back(std::move(cur_code));
                        cur_code.clear();
                    }
                    if (summary_only && doc.body_text.size() == kSummaryLookahead) break;
                    if (nl == std::string_view::npos) break;
                    pos = nl + 1;
                    continue;
                }
            }
            // Don't publish any of the fenced text until a closing fence.
            append(cur_code, line);
            append(cur_code, "\n");
        } else if (trimmed.starts_with("```") || trimmed.starts_with("~~~")) {
            in_fence = true;
            fence_char = trimmed[0];
            fence_len = 0;
            while (fence_len < trimmed.size() && trimmed[fence_len] == fence_char) ++fence_len;
        } else if (!trimmed.empty() && trimmed.front() == '#') {
            int lvl = 0;
            while (static_cast<std::size_t>(lvl) < trimmed.size() && lvl < 7 && trimmed[static_cast<std::size_t>(lvl)] == '#') ++lvl;
            const auto clean = strip_inline_markdown_to_text(trimmed.substr(static_cast<std::size_t>(lvl)), inline_scratch);
            if (!clean.empty()) {
                if constexpr (!summary_only) doc.headings.emplace_back(clean);
                append(doc.body_text, clean);
                append(doc.body_text, "\n");
            }
        } else if (!trimmed.empty()) {
            if (trimmed.front() == '>') trimmed.remove_prefix(1);
            else if (trimmed.starts_with("- ") || trimmed.starts_with("* ") || trimmed.starts_with("+ ")) trimmed.remove_prefix(2);
            const auto clean = strip_inline_markdown_to_text(trimmed, inline_scratch);
            if (!clean.empty()) {
                append(doc.body_text, clean);
                append(doc.body_text, "\n");
            }
        }

        if (summary_only && doc.body_text.size() == kSummaryLookahead) break;
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return doc;
}
} // namespace

ExtractedSearchDocument extract_for_search(std::string_view markdown) {
    return extract_text<false>(markdown);
}

std::string extract_summary(std::string_view markdown) {
    auto text = extract_text<true>(markdown).body_text;
    if (text.size() == kSummaryLookahead) {
        auto cut = kSummaryBytes;
        while (cut > 0 && (static_cast<std::uint8_t>(text[cut]) & 0xC0u) == 0x80u) --cut;
        text.resize(cut);
    }
    return text;
}

} // namespace fsus::markdown
