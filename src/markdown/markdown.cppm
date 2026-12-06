export module fsus.markdown;

import std;
import fsus.types;

export namespace fsus::markdown {

struct HeadingItem {
    int level = 1;
    int line_number = 1;
    std::uint32_t byte_offset = 0;
    std::uint32_t byte_length = 0;
    std::string text;
    std::string slug;
};

struct SyntaxFeatures {
    bool has_math = false;
    bool has_mermaid = false;
    bool has_code_fence = false;
    bool has_table = false;
    bool has_task_list = false;
    bool has_footnote = false;
    std::vector<HeadingItem> headings;
};

[[nodiscard]] SyntaxFeatures analyze_markdown(std::string_view markdown, bool enforce_author_budget = true);
void validate_author_markdown_budget(std::string_view markdown);

struct HtmlRenderOptions {
    bool allow_private_attachment_urls = false;
    bool add_heading_ids = true;
    bool group_article_paragraphs = false;
};

[[nodiscard]] std::string render_safe_html(std::string_view markdown, HtmlRenderOptions opts = {});

struct ExtractedSearchDocument {
    std::string body_text;
    std::vector<std::string> headings;
    std::vector<std::string> code_blocks;
};

struct TextSpan {
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
};

struct ExtractedSearchSpans {
    std::string body_text;
    std::vector<TextSpan> heading_spans;
    std::vector<TextSpan> code_block_spans;

    [[nodiscard]] std::string_view slice(TextSpan s) const noexcept {
        return std::string_view(body_text).substr(s.offset, s.length);
    }
};

[[nodiscard]] ExtractedSearchDocument extract_for_search(std::string_view markdown);
[[nodiscard]] ExtractedSearchSpans extract_for_search_spans(std::string_view markdown);
[[nodiscard]] std::string extract_summary(std::string_view markdown);

} // namespace fsus::markdown
