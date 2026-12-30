import std;
import fsus.types;
import fsus.markdown;
import fsus.contracts;
import fsus.server.context;
import fsus.test;

using namespace fsus;
using fsus::test::check;
using fsus::test::require;

namespace {

void test_utf8_ascii_prefix_boundaries() {
    constexpr std::array<std::uint8_t, 2> valid{0xC2, 0xA2}, invalid{0xC0, 0x80};
    static_assert(is_valid_utf8(valid) && !is_valid_utf8(invalid));
    const std::array samples{
        std::string_view("é"), std::string_view("中"), std::string_view("😀"),
        std::string_view("\xE0\x80\xAF"), std::string_view("\xED\xA0\x80"),
        std::string_view("\xF4\x90\x80\x80"), std::string_view("\x80"), std::string_view("\xF0\x9F"),
    };
    for (std::size_t alignment = 0; alignment < 16; ++alignment) {
        for (std::size_t prefix = 24; prefix <= 70; ++prefix) {
            for (const auto sample : samples) {
                std::string input(alignment + prefix, 'A');
                input += sample;
                for (std::size_t tail : {0, 73}) {
                    input.resize(alignment + prefix + sample.size() + tail, 'z');
                    auto bytes = as_bytes(std::string_view(input).substr(alignment));
                    check(is_valid_utf8(bytes) == detail::validate_utf8_scalar(bytes),
                          "UTF-8 prefix preserves multibyte and invalid-sequence results at unaligned boundaries");
                }
            }
        }
    }

    // Dense multi-byte UTF-8 (2B/3B/4B) crossing every 16B SIMD chunk offset (valid + 1-byte corruptions)
    std::string dense_utf8;
    for (int i = 0; i < 40; ++i) dense_utf8 += "é中😀a";
    check(is_valid_utf8(dense_utf8) && detail::validate_utf8_scalar(as_bytes(dense_utf8)),
          "SIMD UTF-8 accepts dense mixed 1/2/3/4-byte text across 16B boundaries");
    for (std::size_t off = 0; off < 32; ++off) {
        auto sub = std::string_view(dense_utf8).substr(off);
        check(is_valid_utf8(sub) == detail::validate_utf8_scalar(as_bytes(sub)),
              "SIMD UTF-8 matches scalar at every sub-chunk start offset");
        for (std::size_t pos = 0; pos < std::min<std::size_t>(sub.size(), 48); ++pos) {
            std::string mutated(sub);
            mutated[pos] = static_cast<char>(static_cast<std::uint8_t>(mutated[pos]) ^ 0x40u);
            check(is_valid_utf8(mutated) == detail::validate_utf8_scalar(as_bytes(mutated)),
                  "SIMD UTF-8 matches scalar on single-bit corruptions across chunk boundaries");
        }
    }
    // Adversarial unmatched inline delimiters stay linear and preserve literal text
    // (single '*', '_', '`', '$' with no second occurrence, plus 512 unmatched '[' / '~')
    std::string unmatched = "x * _ ` $ ";
    for (int i = 0; i < 512; ++i) unmatched += "[a ~b ";
    const auto html_unmatched = markdown::render_safe_html(unmatched);
    check(html_unmatched == "<p>" + unmatched + "</p>\n",
          "Unmatched inline delimiters render verbatim in linear time");

    // Non-ATX '#' lines, tab-indented blocks, and deeply nested inline markup must always terminate cleanly.
    check(markdown::render_safe_html("#hashtag\n####### seven") == "<p>#hashtag\n####### seven</p>\n",
          "Non-ATX hash lines render as paragraph text without infinite loop");
    check(markdown::render_safe_html("\t> quoted") == "<blockquote>\n<p>quoted</p>\n</blockquote>\n",
          "Tab-indented blockquote advances cleanly");
    check(markdown::render_safe_html("\t- item\n\t* item2") == "<ul>\n<li>item</li>\n<li>item2</li>\n</ul>\n",
          "Tab-indented unordered list advances cleanly");
    check(markdown::render_safe_html("\t1. first\n\t2. second") == "<ol>\n<li>first</li>\n<li>second</li>\n</ol>\n",
          "Tab-indented ordered list advances cleanly");
    std::string deep_inline;
    for (int i = 0; i < 64; ++i) deep_inline += "**";
    deep_inline += "core";
    for (int i = 0; i < 64; ++i) deep_inline += "**";
    check(markdown::render_safe_html(deep_inline).contains("core"),
          "Deeply nested inline markup terminates cleanly under bounded recursion");
    std::uint64_t rng = 0x123456789ABCDEF0ULL;
    constexpr char fuzz_alpha[] = "#*_`[]()<>!&;\\-\n\t|:$~\"a1";
    for (int i = 0; i < 200; ++i) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        std::string fuzz(static_cast<std::size_t>(rng % 256), ' ');
        for (char& ch : fuzz) {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            ch = fuzz_alpha[rng % (sizeof(fuzz_alpha) - 1)];
        }
        (void)markdown::render_safe_html(fuzz);
    }
}

void test_markdown_summary_prefix() {
    const auto indexed = markdown::extract_for_search(
        "# Title\r\n> Plain \r\n~~~cpp\r\nint x = 1;\r\n~~~\r\n## Tail\n~~~\nignored");
    check(indexed.body_text == "Title\nPlain\nint x = 1;\n\nTail\n" &&
          indexed.headings == std::vector<std::string>{"Title", "Tail"} &&
          indexed.code_blocks == std::vector<std::string>{"int x = 1;\n"},
          "Search extraction still emits complete headings, body and closed code blocks");

    using Pair = std::pair<std::string_view, std::string_view>;
    constexpr std::array inline_cases{
        Pair{R"( & 'literal' [kept](/a(b)c)  )", " & 'literal' kept"},
        Pair{R"(\[literal\] \*keep\* !\! \~x\~ `raw *[code]`)", "[literal] *keep* !! ~x~ raw *[code]"},
        Pair{R"(![alt](one(two)three) [left](unterminated)", "alt left"},
        Pair{R"(broken [label * _ ~ \ !)", R"(broken label * _ ~ \ !)"},
        Pair{R"(raw `unterminated _[code])", "raw unterminated _[code]"},
        Pair{R"(a\    )", "a"},
        Pair{R"(end!\)", R"(end!\)"},
    };
    for (std::size_t offset = 1; offset <= 48; ++offset) {
        const auto prefix = std::string(offset, 'x') + "思🙂";
        for (const auto& [input, output] : inline_cases) {
            const auto source = prefix + std::string(input);
            const auto cleaned = prefix + std::string(output);
            const auto result = markdown::extract_for_search("## " + source + "\r\n" + source);
            check(result.body_text == cleaned + '\n' + cleaned + '\n' &&
                  result.headings == std::vector<std::string>{cleaned},
                  "Bulk Markdown text extraction preserves inline syntax at every scan alignment");
        }
    }

    const auto parity = [](std::string_view input) {
        const auto full = markdown::extract_for_search(input);
        auto cut = std::min<std::size_t>(240, full.body_text.size());
        while (cut > 0 && cut < full.body_text.size() &&
               (static_cast<std::uint8_t>(full.body_text[cut]) & 0xC0u) == 0x80u) --cut;
        check(markdown::extract_summary(input) == full.body_text.substr(0, cut),
              "Bounded Markdown summary equals the full extraction's UTF-8 prefix");
    };
    for (const auto size : {0, 1, 236, 237, 238, 239, 240, 241, 4096}) {
        const std::string pad(static_cast<std::size_t>(size), 'a');
        const std::string body = pad + "长🙂 [link](path)\r\n";
        parity(body);
        parity("  ### " + body + "> quote\n");
        parity("~~~~cpp\r\n" + body + "~~~\r\n  ~~~~\r\n" + body);
        parity("prefix\n~~~cpp\n" + body + "unclosed");
        parity("  ```lang\n\n```\n" + body + body);
    }
    std::uint32_t seed = 0x6d4a12c3u;
    constexpr std::string_view pieces[] = {
        "普通🙂 line *em* [text](https://localhost/)\n", "  ### heading\r\n", "~~~~\r\n",
        "```cpp\n", "   ~~~~~ tail\r\n", "> quote\n", "- list entry\r\n", "\n", "  \t\r\n",
    };
    for (int trial = 0; trial < 1024; ++trial) {
        std::string text;
        for (unsigned j = 0; j < static_cast<unsigned>(trial % 48); ++j) {
            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            text.append(pieces[seed % std::size(pieces)]);
        }
        parity(text);
    }
}

void test_markdown_author_budget() {
    const auto rejects = [](auto validate, std::string_view text) {
        try {
            validate(text);
            return false;
        } catch (const AuthorHeadingBudgetError&) {
            return true;
        }
    };
    const auto check_rejection = [&](std::string_view text, std::string_view message) {
        check(rejects(markdown::validate_author_markdown_budget, text) &&
              rejects([](std::string_view body) { (void)markdown::analyze_markdown(body); }, text), message);
    };

    std::string headings = "   ~~~mermaid\r\n## Code heading\r\n   ~~~~ \t\r\n"
                           "$$\r\n# Math heading\r\n$$\r\n#not-a-heading\r\n####### Too many marks\r\n";
    for (int i = 0; i < 2047; ++i) headings += "   ##\tSame heading ###\r\n";
    headings += "#\r\n";
    markdown::validate_author_markdown_budget(headings);
    const auto features = markdown::analyze_markdown(headings);
    require(features.headings.size() == 2048, "Only live ATX headings consume the heading budget");
    check(features.has_code_fence && features.has_mermaid && features.has_math &&
          features.headings.front().line_number == 9 && features.headings.front().slug == "same-heading" &&
          features.headings[2046].slug == "same-heading-2046" && features.headings.back().slug == "section",
          "Feature collection preserves fenced syntax, line numbers and duplicate slugs");
    headings += "# Over the limit\r\n";
    check_rejection(headings, "Both paths reject one heading over the limit");
    check(markdown::analyze_markdown(headings, false).headings.size() == 2049,
          "Unbounded feature analysis still sees all headings");

    // 125,000 empty lines including the final empty line use exactly 2,000,000 units.
    std::string lines;
    lines.reserve(250'000);
    for (int i = 0; i < 124'999; ++i) lines += "\r\n";
    markdown::validate_author_markdown_budget(lines);
    check(markdown::analyze_markdown(lines).headings.empty(), "CRLF and the final empty line fit the work budget");
    lines.push_back('x');
    check_rejection(lines, "Both paths reject one unit over the work budget");

    std::string long_line(1 << 20, 'x');
    markdown::validate_author_markdown_budget(long_line);
    check(markdown::analyze_markdown(long_line).headings.empty(), "The byte limit is inclusive");
    long_line.push_back('x');
    check_rejection(long_line, "Both paths reject one byte over the author byte limit");
}

void test_markdown_inline_run_boundaries() {
    for (std::size_t i = 1; i <= 65; ++i) {
        std::string url = "/" + std::string(96, 'a');
        check(markdown::render_safe_html("[ok](" + url + ")").contains("href=\"" + url + "\""),
              "Long relative URL remains a link");
        url[i] = '\x7f';
        check(!markdown::render_safe_html("[unsafe](" + url + ")").contains("href="),
              "Long URL refuses DEL at every vector position");
    }
    using Pair = std::pair<std::string_view, std::string_view>;
    constexpr std::array cases{
        Pair{"&<>\"'", "&amp;&lt;&gt;&quot;&#39;"},
        Pair{R"(\*&)", "*&amp;"},
        Pair{"`a<&`", "<code>a&lt;&amp;</code>"},
        Pair{"$x+y$", "<span class=\"fsus-math-inline\">x+y</span>"},
        Pair{R"(\(x+y\))", "<span class=\"fsus-math-inline\">x+y</span>"},
        Pair{R"(\[x+y\])", "<span class=\"fsus-math-display\">x+y</span>"},
        Pair{"*$a * b$*", "<em><span class=\"fsus-math-inline\">a * b</span></em>"},
        Pair{R"(*\(a * b\)*)", "<em><span class=\"fsus-math-inline\">a * b</span></em>"},
        Pair{"_$x_1 + x_2$_", "<em><span class=\"fsus-math-inline\">x_1 + x_2</span></em>"},
        Pair{"**$a_1 + a_2$**", "<strong><span class=\"fsus-math-inline\">a_1 + a_2</span></strong>"},
        Pair{"[公式 $a[0]$](/docs)", "<a href=\"/docs\" rel=\"noopener noreferrer\">公式 <span class=\"fsus-math-inline\">a[0]</span></a>"},
        Pair{"Price is $5 and $10, $5+$10", "Price is $5 and $10, $5+$10"},
        Pair{"[ok](/docs)", "<a href=\"/docs\" rel=\"noopener noreferrer\">ok</a>"},
        Pair{"![图](/image)", "<img src=\"/image\" alt=\"图\" loading=\"lazy\" />"},
        Pair{"**bold** _em_ ~~old~~", "<strong>bold</strong> <em>em</em> <del>old</del>"},
        Pair{"unclosed [ and ` and ~", "unclosed [ and ` and ~"},
    };
    for (std::size_t n = 0; n <= 40; ++n) {
        const std::string prefix(n, 'x');
        for (const auto& [input, output] : cases) {
            std::string line = prefix;
            line += input;
            line += " UTF-8 段落";
            std::string expected = "<p>" + prefix;
            expected += output;
            expected += " UTF-8 段落</p>\n";
            check(markdown::render_safe_html(line) == expected, "Markdown plain runs stop at inline syntax and escaping");
        }
    }

    // Feature-bit classification must preserve exact byte identity, including
    // high-nibble collisions, unaligned boundaries and the bounded final block.
    for (std::size_t length = 64; length <= 129; ++length) {
        for (const std::size_t lane : {std::size_t{1}, std::size_t{31}, std::size_t{32}, length - 1}) {
            std::string plain(length, 'a');
            for (unsigned byte = 0; byte < 256; ++byte) {
                plain[lane] = static_cast<char>(byte);
                const auto features = markdown::analyze_markdown(plain);
                check(features.has_table == (byte == static_cast<unsigned>('|')) &&
                      !features.has_math && !features.has_footnote,
                      "Markdown feature-mask recognizes the exact byte at every vector boundary");
            }
        }
        const std::string prefix(length, 'x');
        const auto features = markdown::analyze_markdown(prefix + R"( | [^footnote] \(a+b\))");
        check(features.has_table && features.has_footnote && features.has_math,
              "Markdown feature-mask combines simultaneous independent feature bits");
        check(!markdown::analyze_markdown("## " + prefix + "|").has_table,
              "A pipe in an ATX heading does not trigger table analysis");
    }

    // analyze_markdown detects \(...\), \[...\], and $...$ math while ignoring literal currency
    check(markdown::analyze_markdown(R"(Inline \(x^2\) only)").has_math,
          "analyze_markdown detects \\(...\\) math so SFC standalone pilot defers to FsusMarkdownRenderer");
    check(markdown::analyze_markdown(R"(Display \[x^2\] only)").has_math,
          "analyze_markdown detects \\[...\\] math so SFC standalone pilot defers to FsusMarkdownRenderer");
    check(markdown::analyze_markdown("Inline **$x_1 + x_2$**").has_math,
          "analyze_markdown detects nested inline $...$ math");
    check(markdown::analyze_markdown("## Theorem $a^2 + b^2 = c^2$").has_math,
          "analyze_markdown detects inline $...$ math inside ATX headings");
    check(markdown::analyze_markdown(R"(## Theorem \(e^{i\pi}+1=0\))").has_math,
          "analyze_markdown detects inline \\(...\\) math inside ATX headings");
    check(!markdown::analyze_markdown("Price is $5 and $10, total $15.").has_math,
          "analyze_markdown does not misclassify plain currency amounts as LaTeX math");
    check(markdown::render_safe_html("| Expr | Abs |\n| --- | --- |\n| \\(x^2\\) | $|x|$ |\n")
              .contains("<td><span class=\"fsus-math-inline\">x^2</span></td><td><span class=\"fsus-math-inline\">|x|</span></td>"),
          "SSR GFM table cells preserve inline LaTeX delimiters and pipes inside math");
    std::string adv_brackets = std::string(40000, '[') + "$a[0]$]";
    check(markdown::render_safe_html(adv_brackets)
              .contains("<span class=\"fsus-math-inline\">a[0]</span>]"),
          "Unclosed brackets preceding inline math stay O(N) and preserve math rendering");
}

void test_article_prose_groups() {
    constexpr markdown::HtmlRenderOptions options{.group_article_paragraphs = true};
    constexpr std::string_view open = "<div class=\"article-prose-group\">";
    const auto paragraphs = [](std::string_view label, int count) {
        std::string text;
        for (int i = 0; i < count; ++i) {
            text += std::format("{} {} <literal> & 中文\n\n", label, i);
        }
        return text;
    };

    auto sized = paragraphs("Threshold", 64);
    sized.resize(64 * 1024 - 1, ' '); // Trailing blank line does not add a block.
    check(markdown::render_safe_html(sized, options) == markdown::render_safe_html(sized),
          "Articles below the grouping threshold retain identical HTML");
    sized.push_back(' ');
    check(!markdown::render_safe_html(sized).contains(open) &&
          markdown::render_safe_html(sized, options).contains(open),
          "Only public article HTML opts in at the size threshold");

    std::string source, expected;
    const auto section = [&](std::string text, bool group = false) {
        source += text;
        source += "\n\n";
        if (group) expected += open;
        expected += markdown::render_safe_html(text);
        if (group) expected += "</div>";
    };
    // The heading and 31 paragraphs occupy the ungrouped opening.
    section("# Opening");
    section(paragraphs("Opening", 30));
    section(std::string(64 * 1024, 'x'));
    section(paragraphs("First group", 32), true);
    section(paragraphs("Short run", 31));
    section("## Reading anchor");
    section(paragraphs("Before link", 31));
    section("[Go to heading](#reading-anchor)");
    section(paragraphs("Before emphasis", 31));
    section("Text with *emphasis*.");
    section(paragraphs("Before list", 31));
    section("- First item\n- Second item");
    section(paragraphs("Before quote", 31));
    section("> Nested paragraph");
    section(paragraphs("Before code", 31));
    section("```text\n<p>code</p>\n```");
    section(paragraphs("Full run", 32), true);
    section(paragraphs("Full run two", 32), true);
    section("One remaining paragraph");
    section("## Last heading");
    section(paragraphs("Last full run", 32), true);
    section("Last remaining paragraph");

    auto result = markdown::render_safe_html(source, options);
    // Ignore inter-element line breaks only. Preserve text, escaping, attributes,
    // nesting and the exact boundaries of all four groups.
    const auto normalize_intertag_breaks = [](std::string_view html) {
        std::string normalized;
        normalized.reserve(html.size());
        for (std::size_t i = 0; i < html.size(); ++i) {
            if (html[i] == '\n' && i > 0 && html[i - 1] == '>' &&
                (i + 1 == html.size() || html[i + 1] == '<')) continue;
            normalized += html[i];
        }
        return normalized;
    };
    check(normalize_intertag_breaks(result) == normalize_intertag_breaks(expected),
          "Article groups contain exactly 32 consecutive top-level plain paragraphs after the opening");
}

void test_public_article_timestamp_rendering() {
    using namespace std::chrono;
    auto utc_ms = [](sys_days day) {
        return duration_cast<milliseconds>(day.time_since_epoch()).count();
    };
    const std::array<std::int64_t, 10> times{
        utc_ms(year{0}/January/1) - 1, utc_ms(year{0}/January/1),
        -1001, -1, 0, 1,
        utc_ms(year{2000}/February/29) + 86'399'999,
        utc_ms(year{2100}/March/1),
        utc_ms(year{10000}/January/1) - 1, utc_ms(year{10000}/January/1),
    };
    server::PublicSnapshot snap;
    snap.web_template_html = "<html lang=\"en\"><head><title>Fsu's Blog</title></head>"
                             "<body><!--fsus-public-content--></body></html>";
    for (const auto ms : times) {
        auto& a = snap.articles.emplace_back();
        a.id = static_cast<std::int32_t>(snap.articles.size());
        a.revision_text = std::make_shared<const contracts::PublishedRevisionText>(
            contracts::PublishedRevisionText{"UTC timestamp check", {}, {}});
        a.published_at_ms = ms;
        snap.article_index_by_id[a.id] = snap.articles.size() - 1;
        const auto artifact = snap.resolve_article_artifact(a.id, server::ArticleArtifactFormat::Html);
        const std::string_view html{reinterpret_cast<const char*>(artifact->page_html.data()), artifact->page_html.size()};
        const auto stamp = format_iso8601_utc(ms);
        const auto expected = std::format("<time datetime=\"{}\">{}</time>", stamp, stamp);
        check(html.contains(expected), "Public article timestamp preserves UTC millisecond formatting");
    }
}

void test_public_article_shell_splice() {
    server::PublicSnapshot snap;
    snap.base_url = "https://example.test/?q=one&n=2";
    snap.appearance_active = true;
    snap.seo.title = "Example & \"site\"";
    snap.seo.description = "<summary>";
    snap.seo.author = "Editor's note";
    snap.web_template_html = "<html lang=\"en\"><head><title>Fsu's Blog</title></head><body>"
                             "<!--fsus-public-content--><aside><!--fsus-public-content--></aside></body></html>";
    auto& a = snap.articles.emplace_back();
    a.id = 7;
    a.published_generation = 23;
    a.revision = 41;
    a.revision_text = std::make_shared<const contracts::PublishedRevisionText>(
        contracts::PublishedRevisionText{"An <article>", "Not selected", {}});
    a.body_html = "<p>Stored body</p>";
    snap.article_index_by_id[a.id] = 0;
    const auto artifact = snap.resolve_article_artifact(a.id, server::ArticleArtifactFormat::Html);
    const std::string_view html{reinterpret_cast<const char*>(artifact->page_html.data()), artifact->page_html.size()};
    check(html.starts_with("<html lang=\"zh-CN\"><head><title>An &lt;article&gt; · Example &amp; &quot;site&quot;</title>") &&
          html.contains("<meta name=\"description\" content=\"&lt;summary&gt;\">") &&
          html.contains("<meta name=\"author\" content=\"Editor&#39;s note\">") &&
          html.contains("<link rel=\"canonical\" href=\"https://example.test/?q=one&amp;n=2/article/7\">") &&
          html.contains("<link rel=\"stylesheet\" href=\"/site-appearance/current.css\">") &&
          html.contains("favicon.svg") &&
          !html.contains("fsus-public-origin") &&
          html.contains("data-fsus-surface=\"reading\"") &&
          html.contains("<div class=\"blog-markdown blog-markdown--article\" data-fsus-article-read-body "
                        "data-fsus-article-version=\"7:23:41\"><p>Stored body</p></div>") &&
          html.ends_with("<aside><!--fsus-public-content--></aside></body></html>") &&
          !html.contains("Not selected"),
          "Article shell preserves escaping, SEO metadata, versioned cached HTML and first-marker semantics");
}

const fsus::test::Registrar reg_utf8{"markdown", "utf8_ascii_prefix_boundaries", fsus::test::Tier::Fast, test_utf8_ascii_prefix_boundaries};
const fsus::test::Registrar reg_summary{"markdown", "summary_prefix", fsus::test::Tier::Fast, test_markdown_summary_prefix};
const fsus::test::Registrar reg_author_budget{"markdown", "author_budget", fsus::test::Tier::Fast, test_markdown_author_budget};
const fsus::test::Registrar reg_inline_runs{"markdown", "inline_run_boundaries", fsus::test::Tier::Fast, test_markdown_inline_run_boundaries};
const fsus::test::Registrar reg_groups{"markdown", "article_prose_groups", fsus::test::Tier::Fast, test_article_prose_groups};
const fsus::test::Registrar reg_timestamp{"markdown", "article_timestamp_rendering", fsus::test::Tier::Fast, test_public_article_timestamp_rendering};
const fsus::test::Registrar reg_shell_splice{"markdown", "article_shell_splice", fsus::test::Tier::Fast, test_public_article_shell_splice};

} // namespace
