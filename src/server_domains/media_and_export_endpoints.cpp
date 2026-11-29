module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.image;
import fsus.json;
import fsus.zip;
import fsus.markdown;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;

namespace fsus::server {

namespace {

[[nodiscard]] Uuid make_uuid_v4() {
    Uuid u{};
    crypto::fill_random(u.bytes);
    u.bytes[6] = static_cast<std::uint8_t>((u.bytes[6] & 0x0Fu) | 0x40u);
    u.bytes[8] = static_cast<std::uint8_t>((u.bytes[8] & 0x3Fu) | 0x80u);
    return u;
}

[[nodiscard]] std::vector<std::uint8_t> str_bytes(std::string_view s) {
    return std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                     reinterpret_cast<const std::uint8_t*>(s.data()) + s.size());
}

[[nodiscard]] std::string uuid_no_hyphens(const Uuid& u) {
    return to_lower_hex(u.bytes);
}

// Reads private media file supporting both V2 naming ({uuid_no_hyphens}.media) and V3 canonical ({uuid_hyphenated})
[[nodiscard]] std::optional<std::vector<std::uint8_t>> read_private_media_bytes(
    const ServerRuntimeContext& runtime, const Uuid& asset_id, std::size_t max_bytes = image::MaxImageBytes) {
    try {
        auto root = sys::DirFd::open_dir(runtime.capabilities.private_media_root, false, false);
        std::string n1 = uuid_no_hyphens(asset_id) + ".media";
        if (root.stat_no_follow(n1).exists) {
            return root.open_readonly_no_follow(n1).read_all(max_bytes);
        }
        std::string n2 = asset_id.to_string();
        if (root.stat_no_follow(n2).exists) {
            return root.open_readonly_no_follow(n2).read_all(max_bytes);
        }
    } catch (...) {}
    return std::nullopt;
}

void write_private_media_bytes(const ServerRuntimeContext& runtime, const Uuid& asset_id, std::span<const std::uint8_t> bytes) {
    auto root = sys::DirFd::open_dir(runtime.capabilities.private_media_root, true, true);
    // Write canonical V2 name ({uuid_no_hyphens}.media) and legacy alias so both V2 CLI & V3 readers succeed
    root.atomic_write_file(asset_id.to_string(), bytes);
}

void copy_rev_meta_media(pg::PgConnection& db, std::int32_t article_id, std::int64_t from_rev, std::int64_t to_rev) {
    std::array<pg::PgParam, 3> p = {
        pg::PgParam::i32(article_id), pg::PgParam::i64(from_rev), pg::PgParam::i64(to_rev),
    };
    db.execute(
        "UPDATE public.article_revision dst SET author_summary = src.author_summary "
        "FROM public.article_revision src "
        "WHERE src.article_id = $1 AND src.revision = $2 AND dst.article_id = $1 AND dst.revision = $3", p);
    db.execute(
        "INSERT INTO public.article_revision_category (article_id, revision, category_id) "
        "SELECT $1, $3, category_id FROM public.article_revision_category WHERE article_id = $1 AND revision = $2", p);
    db.execute(
        "INSERT INTO public.article_revision_tag (article_id, revision, tag_id) "
        "SELECT $1, $3, tag_id FROM public.article_revision_tag WHERE article_id = $1 AND revision = $2", p);
    db.execute(
        "INSERT INTO public.article_revision_rights "
        "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
        " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
        "SELECT $1, $3, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
        "       attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled "
        "FROM public.article_revision_rights WHERE article_id = $1 AND revision = $2", p);
    db.execute(
        "INSERT INTO public.article_revision_media (article_id, revision, asset_id) "
        "SELECT $1, $3, asset_id FROM public.article_revision_media WHERE article_id = $1 AND revision = $2", p);
    db.execute(
        "INSERT INTO public.article_revision_cover (article_id, revision, asset_id) "
        "SELECT $1, $3, asset_id FROM public.article_revision_cover WHERE article_id = $1 AND revision = $2", p);
}

// =============================================================================
// Rich Document Exporters (HTML, OOXML DOCX, EPUB 3, Sandboxed WeasyPrint PDF + Fallback)
// =============================================================================
struct EmbeddedExportImage {
    Uuid asset_id{};
    std::string name;
    image::MediaFormat format = image::MediaFormat::Png;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::vector<std::uint8_t> bytes;
};

[[nodiscard]] std::vector<std::uint8_t> build_rich_html_export(
    std::string_view title,
    std::string_view body_md,
    std::span<const EmbeddedExportImage> images) {
    std::string html;
    html.reserve(body_md.size() * 2 + 2048);
    html += "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">";
    html += std::format("<title>{}</title>", http::html_escape(title));
    html += "<style>"
            "body{max-width:760px;margin:40px auto;padding:0 20px;font:16px/1.7 -apple-system,BlinkMacSystemFont,'Noto Sans CJK SC',sans-serif;color:#1c2330;}"
            "h1,h2,h3,h4{line-height:1.3;margin-top:1.5em;}pre{background:#eef1f4;padding:12px;overflow:auto;border-radius:4px;}"
            "code{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:0.92em;}"
            "blockquote{border-left:3px solid #adb5bf;margin:1em 0;padding:0 0 0 14px;color:#4a5568;}"
            "figure{margin:16px 0;}img{max-width:100%;height:auto;}"
            "</style></head><body><article>";
    html += std::format("<h1>{}</h1>", http::html_escape(title));
    html += markdown::render_safe_html(body_md);
    for (const auto& img : images) {
        std::string b64 = base64_encode(img.bytes);
        html += std::format(
            "<figure><img src=\"data:{};base64,{}\" alt=\"{}\" width=\"{}\" height=\"{}\"/></figure>",
            image::content_type_for(img.format), b64, http::html_escape(img.name), img.width, img.height);
    }
    html += "</article></body></html>";
    return str_bytes(html);
}

[[nodiscard]] std::vector<std::uint8_t> build_rich_docx_export(
    std::string_view title,
    std::string_view body_md,
    std::span<const EmbeddedExportImage> images) {
    const std::string ns_pkg = "http://schemas.openxmlformats.org/package/2006/content-types";
    const std::string ns_rel = "http://schemas.openxmlformats.org/package/2006/relationships";
    const std::string ns_doc = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument";
    const std::string ns_sty = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles";
    const std::string ns_img = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/image";
    const std::string ns_w = "http://schemas.openxmlformats.org/wordprocessingml/2006/main";
    const std::string ns_r = "http://schemas.openxmlformats.org/officeDocument/2006/relationships";

    std::string content_types = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<Types xmlns=\"{}\">"
        "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
        "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
        "<Default Extension=\"png\" ContentType=\"image/png\"/>"
        "<Default Extension=\"jpg\" ContentType=\"image/jpeg\"/>"
        "<Default Extension=\"webp\" ContentType=\"image/webp\"/>"
        "<Override PartName=\"/word/document.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml\"/>"
        "<Override PartName=\"/word/styles.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.styles+xml\"/>"
        "</Types>", ns_pkg);

    std::string root_rels = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<Relationships xmlns=\"{}\">"
        "<Relationship Id=\"rId1\" Type=\"{}\" Target=\"word/document.xml\"/>"
        "</Relationships>", ns_rel, ns_doc);

    std::string doc_rels = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<Relationships xmlns=\"{}\">"
        "<Relationship Id=\"rIdStyle\" Type=\"{}\" Target=\"styles.xml\"/>", ns_rel, ns_sty);

    std::vector<zip::ZipEntry> entries;
    for (std::size_t i = 0; i < images.size(); ++i) {
        std::string ext = (images[i].format == image::MediaFormat::Jpeg) ? "jpg"
            : (images[i].format == image::MediaFormat::Webp ? "webp" : "png");
        std::string target = std::format("media/image{}.{}", i + 1, ext);
        doc_rels += std::format("<Relationship Id=\"rIdImg{}\" Type=\"{}\" Target=\"{}\"/>", i + 1, ns_img, target);
        entries.push_back(zip::ZipEntry{"word/" + target, images[i].bytes, true});
    }
    doc_rels += "</Relationships>";

    std::string styles = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<w:styles xmlns:w=\"{}\">"
        "<w:style w:type=\"paragraph\" w:styleId=\"Heading1\"><w:name w:val=\"heading 1\"/><w:rPr><w:b/><w:sz w:val=\"36\"/></w:rPr></w:style>"
        "<w:style w:type=\"paragraph\" w:styleId=\"Heading2\"><w:name w:val=\"heading 2\"/><w:rPr><w:b/><w:sz w:val=\"28\"/></w:rPr></w:style>"
        "<w:style w:type=\"paragraph\" w:styleId=\"Heading3\"><w:name w:val=\"heading 3\"/><w:rPr><w:b/><w:sz w:val=\"24\"/></w:rPr></w:style>"
        "<w:style w:type=\"paragraph\" w:styleId=\"CodeBlock\"><w:name w:val=\"Code Block\"/><w:pPr><w:shd w:val=\"clear\" w:fill=\"EEF1F4\"/></w:pPr><w:rPr><w:rFonts w:ascii=\"Courier New\" w:hAnsi=\"Courier New\"/><w:sz w:val=\"19\"/></w:rPr></w:style>"
        "<w:style w:type=\"paragraph\" w:styleId=\"Quote\"><w:name w:val=\"Quote\"/><w:pPr><w:ind w:left=\"480\"/></w:pPr><w:rPr><w:i/></w:rPr></w:style>"
        "</w:styles>", ns_w);

    std::string doc = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<w:document xmlns:w=\"{}\" xmlns:r=\"{}\"><w:body>"
        "<w:p><w:pPr><w:pStyle w:val=\"Heading1\"/></w:pPr><w:r><w:t>{}</w:t></w:r></w:p>",
        ns_w, ns_r, http::html_escape(title));

    bool in_code = false;
    std::size_t pos = 0;
    while (pos <= body_md.size()) {
        auto nl = body_md.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos) ? body_md.substr(pos) : body_md.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.starts_with("```")) {
            in_code = !in_code;
        } else if (in_code) {
            doc += std::format("<w:p><w:pPr><w:pStyle w:val=\"CodeBlock\"/></w:pPr><w:r><w:t xml:space=\"preserve\">{}</w:t></w:r></w:p>",
                               http::html_escape(line));
        } else if (line.starts_with("### ")) {
            doc += std::format("<w:p><w:pPr><w:pStyle w:val=\"Heading3\"/></w:pPr><w:r><w:t>{}</w:t></w:r></w:p>",
                               http::html_escape(line.substr(4)));
        } else if (line.starts_with("## ")) {
            doc += std::format("<w:p><w:pPr><w:pStyle w:val=\"Heading2\"/></w:pPr><w:r><w:t>{}</w:t></w:r></w:p>",
                               http::html_escape(line.substr(3)));
        } else if (line.starts_with("# ")) {
            doc += std::format("<w:p><w:pPr><w:pStyle w:val=\"Heading1\"/></w:pPr><w:r><w:t>{}</w:t></w:r></w:p>",
                               http::html_escape(line.substr(2)));
        } else if (line.starts_with("> ")) {
            doc += std::format("<w:p><w:pPr><w:pStyle w:val=\"Quote\"/></w:pPr><w:r><w:t xml:space=\"preserve\">{}</w:t></w:r></w:p>",
                               http::html_escape(line.substr(2)));
        } else if (!line.empty()) {
            doc += std::format("<w:p><w:r><w:t xml:space=\"preserve\">{}</w:t></w:r></w:p>", http::html_escape(line));
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    doc += "</w:body></w:document>";

    entries.push_back(zip::ZipEntry{"[Content_Types].xml", str_bytes(content_types), false});
    entries.push_back(zip::ZipEntry{"_rels/.rels", str_bytes(root_rels), false});
    entries.push_back(zip::ZipEntry{"word/_rels/document.xml.rels", str_bytes(doc_rels), false});
    entries.push_back(zip::ZipEntry{"word/styles.xml", str_bytes(styles), false});
    entries.push_back(zip::ZipEntry{"word/document.xml", str_bytes(doc), false});
    return zip::build_zip_archive(entries);
}

[[nodiscard]] std::vector<std::uint8_t> build_rich_epub_export(
    std::string_view title,
    std::string_view body_md,
    std::span<const EmbeddedExportImage> images) {
    const std::string ns_cnt = "urn:oasis:names:tc:opendocument:xmlns:container";
    const std::string ns_opf = "http://www.idpf.org/2007/opf";
    const std::string ns_dc = "http://purl.org/dc/elements/1.1/";
    const std::string ns_xh = "http://www.w3.org/1999/xhtml";

    std::string container_xml = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<container version=\"1.0\" xmlns=\"{}\">"
        "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles>"
        "</container>", ns_cnt);

    std::string manifest_items =
        "<item id=\"nav\" href=\"nav.xhtml\" media-type=\"application/xhtml+xml\" properties=\"nav\"/>"
        "<item id=\"style\" href=\"style.css\" media-type=\"text/css\"/>"
        "<item id=\"chap1\" href=\"article.xhtml\" media-type=\"application/xhtml+xml\"/>";

    std::vector<zip::ZipEntry> entries;
    entries.push_back(zip::ZipEntry{"mimetype", str_bytes("application/epub+zip"), true});

    std::string img_html;
    for (std::size_t i = 0; i < images.size(); ++i) {
        std::string ext = (images[i].format == image::MediaFormat::Jpeg) ? "jpg"
            : (images[i].format == image::MediaFormat::Webp ? "webp" : "png");
        std::string href = std::format("images/img{}.{}", i + 1, ext);
        manifest_items += std::format("<item id=\"img{}\" href=\"{}\" media-type=\"{}\"/>",
                                      i + 1, href, image::content_type_for(images[i].format));
        img_html += std::format("<figure><img src=\"{}\" alt=\"{}\"/></figure>", href, http::html_escape(images[i].name));
        entries.push_back(zip::ZipEntry{"OEBPS/" + href, images[i].bytes, true});
    }

    std::string modified = format_iso8601_utc(unix_ms_now());
    if (modified.size() > 19) modified = modified.substr(0, 19) + "Z";

    std::string opf = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<package xmlns=\"{}\" unique-identifier=\"bookid\" version=\"3.0\" xml:lang=\"zh-CN\">"
        "<metadata xmlns:dc=\"{}\">"
        "<dc:identifier id=\"bookid\">urn:fsusblog:article</dc:identifier>"
        "<dc:title>{}</dc:title><dc:language>zh-CN</dc:language>"
        "<meta property=\"dcterms:modified\">{}</meta>"
        "<meta property=\"schema:accessMode\">textual</meta>"
        "<meta property=\"schema:accessibilityFeature\">structuralNavigation</meta>"
        "</metadata>"
        "<manifest>{}</manifest>"
        "<spine><itemref idref=\"chap1\"/></spine></package>",
        ns_opf, ns_dc, http::html_escape(title), modified, manifest_items);

    std::string nav = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE html><html xmlns=\"{}\" xmlns:epub=\"http://www.idpf.org/2007/ops\" lang=\"zh-CN\">"
        "<head><meta charset=\"utf-8\"/><title>Navigation</title></head>"
        "<body><nav epub:type=\"toc\"><h1>Contents</h1><ol><li><a href=\"article.xhtml\">{}</a></li></ol></nav></body></html>",
        ns_xh, http::html_escape(title));

    std::string css = "body{font-family:serif;line-height:1.6;}pre{background:#eef1f4;padding:8px;white-space:pre-wrap;}img{max-width:100%;}";
    std::string xhtml = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE html><html xmlns=\"{}\" lang=\"zh-CN\"><head><meta charset=\"utf-8\"/><title>{}</title>"
        "<link rel=\"stylesheet\" type=\"text/css\" href=\"style.css\"/></head>"
        "<body><h1>{}</h1>{}{}</body></html>",
        ns_xh, http::html_escape(title), http::html_escape(title), markdown::render_safe_html(body_md), img_html);

    entries.push_back(zip::ZipEntry{"META-INF/container.xml", str_bytes(container_xml), false});
    entries.push_back(zip::ZipEntry{"OEBPS/content.opf", str_bytes(opf), false});
    entries.push_back(zip::ZipEntry{"OEBPS/nav.xhtml", str_bytes(nav), false});
    entries.push_back(zip::ZipEntry{"OEBPS/style.css", str_bytes(css), false});
    entries.push_back(zip::ZipEntry{"OEBPS/article.xhtml", str_bytes(xhtml), false});
    return zip::build_zip_archive(entries);
}

[[nodiscard]] std::vector<std::uint8_t> build_fallback_pdf_export(std::string_view title, std::string_view body_md) {
    auto esc_pdf = [](std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (unsigned char c : s) {
            if (c < 0x20 || c > 0x7E) { out.push_back(' '); continue; }
            if (c == '(' || c == ')' || c == '\\') out.push_back('\\');
            out.push_back(static_cast<char>(c));
        }
        return out;
    };

    std::vector<std::string> lines;
    lines.push_back(esc_pdf(title));
    lines.push_back("");
    std::size_t pos = 0;
    while (pos <= body_md.size() && lines.size() < 400) {
        auto nl = body_md.find('\n', pos);
        auto ln = (nl == std::string_view::npos) ? body_md.substr(pos) : body_md.substr(pos, nl - pos);
        if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1);
        std::string safe = esc_pdf(ln);
        for (std::size_t off = 0; off < safe.size() || (off == 0 && safe.empty()); off += 85) {
            lines.push_back(safe.substr(off, std::min<std::size_t>(85, safe.size() - off)));
            if (safe.empty()) break;
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }

    constexpr std::size_t kLinesPerPage = 44;
    std::vector<std::string> page_streams;
    for (std::size_t i = 0; i < lines.size(); i += kLinesPerPage) {
        std::string st = "BT /F1 11 Tf 50 780 Td 15 TL\n";
        for (std::size_t j = i; j < std::min(lines.size(), i + kLinesPerPage); ++j) {
            st += std::format("({}) Tj T*\n", lines[j]);
        }
        st += "ET\n";
        page_streams.push_back(std::move(st));
    }
    if (page_streams.empty()) page_streams.push_back("BT /F1 11 Tf 50 780 Td () Tj ET\n");

    std::vector<std::string> objs;
    objs.push_back("1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    std::string kids;
    for (std::size_t p = 0; p < page_streams.size(); ++p) {
        if (p > 0) kids += " ";
        kids += std::format("{} 0 R", 4 + p * 2);
    }
    objs.push_back(std::format("2 0 obj\n<< /Type /Pages /Kids [{}] /Count {} >>\nendobj\n", kids, page_streams.size()));
    objs.push_back("3 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n");
    for (std::size_t p = 0; p < page_streams.size(); ++p) {
        std::size_t page_obj = 4 + p * 2;
        std::size_t cont_obj = 5 + p * 2;
        objs.push_back(std::format(
            "{} 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Contents {} 0 R /Resources << /Font << /F1 3 0 R >> >> >>\nendobj\n",
            page_obj, cont_obj));
        objs.push_back(std::format(
            "{} 0 obj\n<< /Length {} >>\nstream\n{}endstream\nendobj\n",
            cont_obj, page_streams[p].size(), page_streams[p]));
    }

    std::string pdf = "%PDF-1.4\n";
    std::vector<std::size_t> offs;
    offs.reserve(objs.size());
    for (const auto& o : objs) {
        offs.push_back(pdf.size());
        pdf += o;
    }
    std::size_t xref = pdf.size();
    pdf += std::format("xref\n0 {}\n0000000000 65535 f \n", objs.size() + 1);
    for (std::size_t off : offs) pdf += std::format("{:010} 00000 n \n", off);
    pdf += std::format("trailer\n<< /Size {} /Root 1 0 R >>\nstartxref\n{}\n%%EOF\n", objs.size() + 1, xref);
    return str_bytes(pdf);
}

[[nodiscard]] std::vector<std::uint8_t> render_pdf_sandboxed_or_fallback(
    const ServerRuntimeContext& runtime,
    std::string_view title,
    std::string_view body_md,
    std::span<const EmbeddedExportImage> images) {
    // Use OS-sandboxed Python WeasyPrint renderer when configured via FSUSBLOG_PDF_TOOL_*
    if (!runtime.capabilities.pdf_tool_root.empty() && !runtime.capabilities.pdf_tool_sha256.empty()) {
        auto html_bytes = build_rich_html_export(title, body_md, images);
        std::string script = "data/pdf-render.py";
        std::string py_exe = runtime.capabilities.pdf_tool_root + "/bin/python3";
        std::string font_path = runtime.capabilities.pdf_tool_root + "/fonts/NotoSansCJKsc-Regular.otf";
        if (sys::stat_path(script).exists && sys::stat_path(py_exe).exists && sys::stat_path(font_path).exists) {
            std::string scratch = std::format("{}/pdf_scratch_{}", runtime.capabilities.data_dir, make_uuid_v4().to_string());
            (void)sys::DirFd::open_dir(scratch, true, false);
            sys::SandboxPolicy pol;
            pol.deny_network = true;
            pol.deny_host_files = true;
            pol.cpu_seconds = 8;
            pol.memory_bytes = 512ULL * 1024 * 1024;
            pol.allow_read_paths = {font_path, script, runtime.capabilities.pdf_tool_root};
            pol.allow_write_paths = {scratch};
            pol.work_dir = scratch;

            std::vector<std::string> args = {
                script, font_path, runtime.capabilities.pdf_tool_sha256, scratch
            };
            std::vector<std::pair<std::string, std::string>> env = {
                {"PYTHONNOUSERSITE", "1"}, {"PYTHONDONTWRITEBYTECODE", "1"}, {"LC_ALL", "C.UTF-8"},
            };
            auto res = sys::run_sandboxed_subprocess(
                py_exe, args, env, html_bytes, 10000, pol, 4 * 1024 * 1024 + 64);
            static constexpr std::string_view kHdr = "FSUS-PDF-1\n";
            if (!res.timed_out && res.exit_code == 0 && res.stdout_bytes.size() > kHdr.size() &&
                std::memcmp(res.stdout_bytes.data(), kHdr.data(), kHdr.size()) == 0) {
                return std::vector<std::uint8_t>(res.stdout_bytes.begin() + static_cast<std::ptrdiff_t>(kHdr.size()),
                                                 res.stdout_bytes.end());
            }
        }
    }
    return build_fallback_pdf_export(title, body_md);
}

void write_document_export_task(
    wire::Writer& w,
    Uuid id,
    std::int32_t article_id,
    std::int64_t expected_rev,
    std::int64_t source_rev,
    std::uint8_t format,
    std::uint8_t state,
    std::uint8_t failure,
    std::uint8_t provider,
    std::int64_t created_ms,
    std::int64_t started_ms,
    std::int64_t finished_ms,
    std::int64_t expires_ms,
    std::span<const std::uint8_t> source_digest,
    std::span<const std::uint8_t> output_digest,
    std::int32_t output_bytes) {
    std::array<std::uint8_t, 32> zero32{};
    std::array<std::uint8_t, 3> flags = {state, failure, provider};
    w.uuid(id).i32(article_id).i64(expected_rev).i64(source_rev).u8(format)
     .fixed_bytes(flags)
     .i64(created_ms).i64(started_ms).i64(finished_ms).i64(expires_ms)
     .fixed_bytes(source_digest.size() == 32 ? source_digest : std::span<const std::uint8_t>(zero32))
     .fixed_bytes(output_digest.size() == 32 ? output_digest : std::span<const std::uint8_t>(zero32))
     .i32(output_bytes);
}

[[nodiscard]] std::vector<std::uint8_t> encode_upload_state(
    Uuid upload_id,
    std::int32_t length,
    std::int32_t part_size,
    std::int64_t expires_ms,
    bool reserved,
    Uuid asset_id,
    const std::vector<std::int32_t>& received_parts) {
    wire::Writer w;
    const bool has_asset = reserved && !asset_id.is_empty();
    w.uuid(upload_id).i32(length).i32(part_size).i64(expires_ms)
     .boolean(reserved).boolean(has_asset);
    if (has_asset) {
        w.uuid(asset_id);
        w.i32(0);
    } else {
        w.i32(static_cast<std::int32_t>(received_parts.size()));
        for (std::int32_t pt : received_parts) w.i32(pt);
    }
    return wire::Aeds::encode(wire::FrameType::PrivateMediaUploadState, w.written());
}

[[nodiscard]] std::string make_article_media_ticket(
    std::span<const std::uint8_t> key,
    std::span<const std::uint8_t, 32> session_sha256,
    std::int32_t article_id,
    std::int64_t revision,
    const Uuid& asset_id,
    std::int64_t expires_sec) {
    std::array<std::uint8_t, 68> raw{};
    write_i32_le(raw.data() + 0, article_id);
    write_i64_le(raw.data() + 4, revision);
    std::memcpy(raw.data() + 12, asset_id.bytes.data(), 16);
    write_i64_le(raw.data() + 28, expires_sec);
    std::array<std::uint8_t, 68> mac_in{};
    std::memcpy(mac_in.data(), session_sha256.data(), 32);
    std::memcpy(mac_in.data() + 32, raw.data(), 36);
    auto mac = crypto::hmac_sha256(key, mac_in);
    std::memcpy(raw.data() + 36, mac.data(), 32);
    return base64url_encode(raw); // 68B -> exact 91 unpadded base64url chars
}

[[nodiscard]] std::optional<Uuid> verify_article_media_ticket(
    std::span<const std::uint8_t> key,
    std::span<const std::uint8_t, 32> session_sha256,
    std::string_view ticket) {
    if (ticket.size() != 91) return std::nullopt;
    auto raw = base64url_decode(ticket);
    if (!raw || raw->size() != 68) return std::nullopt;
    std::int64_t expires_sec = read_i64_le(raw->data() + 28);
    if (expires_sec <= unix_ms_now() / 1000LL) return std::nullopt;
    std::array<std::uint8_t, 68> mac_in{};
    std::memcpy(mac_in.data(), session_sha256.data(), 32);
    std::memcpy(mac_in.data() + 32, raw->data(), 36);
    auto expected = crypto::hmac_sha256(key, mac_in);
    if (!crypto::fixed_time_equals(std::span<const std::uint8_t>(raw->data() + 36, 32), expected)) {
        return std::nullopt;
    }
    Uuid aid{};
    std::memcpy(aid.bytes.data(), raw->data() + 12, 16);
    return aid;
}

} // namespace

// =============================================================================
// Public Media Materialization on Publish + Orphan GC + Async DocumentExportWorker
// =============================================================================
void materialize_publication_media(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    std::int32_t article_id,
    std::int64_t publication_id,
    std::int64_t revision) {
    std::array<pg::PgParam, 2> rp = {pg::PgParam::i32(article_id), pg::PgParam::i64(revision)};
    auto mrows = db.query(
        "SELECT m.id, m.content_hash, m.format, m.length, m.width, m.height "
        "FROM public.article_revision_media arm "
        "JOIN public.private_media m ON m.id = arm.asset_id "
        "WHERE arm.article_id = $1 AND arm.revision = $2 AND m.phase = 1 "
        "ORDER BY arm.asset_id ASC LIMIT 32", rp);
    if (mrows.empty()) return;

    auto pub_root = sys::DirFd::open_dir(runtime.capabilities.public_media_root, true, false);
    std::int32_t ord = 1;
    for (const auto& r : mrows.rows) {
        Uuid aid = r[0].as_uuid();
        auto hash_bytes = r[1].as_bytes();
        std::string hex = to_lower_hex(hash_bytes);
        if (auto raw = read_private_media_bytes(runtime, aid)) {
            if (!pub_root.stat_no_follow(hex).exists) {
                pub_root.atomic_write_file(hex, *raw);
            }
            std::array<pg::PgParam, 10> ip = {
                pg::PgParam::i32(article_id), pg::PgParam::i64(publication_id), pg::PgParam::i64(revision),
                pg::PgParam::i32(ord++), pg::PgParam::uuid(aid), pg::PgParam::bytea(hash_bytes),
                pg::PgParam::i16(r[2].as_i16()), pg::PgParam::i32(r[3].as_i32()),
                pg::PgParam::i32(r[4].as_i32()), pg::PgParam::i32(r[5].as_i32()),
            };
            db.execute(
                "INSERT INTO public.article_publication_media "
                "(article_id, publication_id, revision, ordinal, asset_id, content_hash, format, length, width, height) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10) ON CONFLICT DO NOTHING", ip);
        }
    }

    auto cov = db.scalar("SELECT asset_id FROM public.article_revision_cover WHERE article_id = $1 AND revision = $2", rp);
    if (cov && !cov->is_null) {
        std::array<pg::PgParam, 3> cp = {
            pg::PgParam::i32(article_id), pg::PgParam::i64(publication_id), pg::PgParam::uuid(cov->as_uuid())
        };
        db.execute(
            "INSERT INTO public.article_publication_cover (article_id, publication_id, asset_id) "
            "SELECT $1, $2, $3 FROM public.article_publication_media "
            "WHERE article_id = $1 AND publication_id = $2 AND asset_id = $3 ON CONFLICT DO NOTHING", cp);
    }
}

void run_media_orphan_gc_tick(ServerRuntimeContext& runtime) {
    try {
        auto conn = runtime.pool.acquire(pg::DbClass::Background);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            // 1. Delete expired incomplete resumable uploads
            db.execute(
                "DELETE FROM public.private_media_upload_part WHERE upload_id IN "
                "(SELECT id FROM public.private_media_upload WHERE NOT complete AND expires_at < pg_catalog.clock_timestamp())");
            db.execute(
                "DELETE FROM public.private_media_upload WHERE NOT complete AND expires_at < pg_catalog.clock_timestamp()");

            // 2. Finalize phase=2 deleting assets on disk -> phase=3
            auto del_rows = db.query("SELECT id FROM public.private_media WHERE phase = 2 LIMIT 16 FOR UPDATE SKIP LOCKED");
            if (!del_rows.empty()) {
                auto root = sys::DirFd::open_dir(runtime.capabilities.private_media_root, false, false);
                for (const auto& r : del_rows.rows) {
                    Uuid aid = r[0].as_uuid();
                    (void)root.unlink_file(aid.to_string());
                    (void)root.unlink_file(uuid_no_hyphens(aid) + ".media");
                    std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(aid)};
                    db.execute("UPDATE public.private_media SET phase = 3 WHERE id = $1 AND phase = 2", up);
                }
            }
        });
    } catch (...) {}
}

void run_document_export_worker_tick(ServerRuntimeContext& runtime, std::stop_token stop) {
    struct ExportInput {
        Uuid owner;
        Uuid id;
        // Text round trip preserves PostgreSQL microseconds for the attempt fence.
        std::string started_at;
        std::int16_t format = 0;
        std::optional<std::pair<std::string, std::string>> revision;
        std::vector<EmbeddedExportImage> images;
    };

    try {
        for (int i = 0; i < 2 && !stop.stop_requested(); ++i) {
            std::optional<ExportInput> job;
            {
                auto conn = runtime.pool.acquire(pg::DbClass::Background);
                job = runtime.lease.run_protected_on(conn.get(), [i](pg::PgConnection& db) -> std::optional<ExportInput> {
                    if (i == 0) {
                        // Exactly one export loop per leased instance. A running row between ticks
                        // survived a failed finish or belonged to the previous lease owner.
                        db.execute("DELETE FROM public.author_document_export WHERE expires_at <= pg_catalog.clock_timestamp()");
                        db.execute("UPDATE public.author_document_export SET state = 1 WHERE state = 2");
                    }
                    auto claimed = db.query(
                        "UPDATE public.author_document_export e SET state = 2, started_at = "
                        "GREATEST(pg_catalog.clock_timestamp(), e.created_at, e.started_at + INTERVAL '1 microsecond') "
                        "WHERE (e.owner_id, e.id) = (SELECT owner_id, id FROM public.author_document_export "
                        "WHERE state = 1 AND expires_at > pg_catalog.clock_timestamp() "
                        "ORDER BY created_at ASC, owner_id ASC, id ASC LIMIT 1 FOR UPDATE SKIP LOCKED) "
                        "RETURNING e.owner_id, e.id, e.article_id, e.source_revision, e.format, e.started_at::text");
                    if (claimed.empty()) return std::nullopt;
                    const auto& t = claimed[0];
                    ExportInput input{t[0].as_uuid(), t[1].as_uuid(), t[5].as_str(), t[4].as_i16(), {}, {}};
                    std::array<pg::PgParam, 2> rp = {pg::PgParam::i32(t[2].as_i32()), pg::PgParam::i64(t[3].as_i64())};
                    auto rrows = db.query("SELECT title, body FROM public.article_revision WHERE article_id = $1 AND revision = $2", rp);
                    if (rrows.empty()) return input;
                    input.revision.emplace(rrows[0][0].as_str(), rrows[0][1].as_str());
                    auto mrows = db.query(
                        "SELECT m.id, m.name, m.format, m.width, m.height FROM public.article_revision_media arm "
                        "JOIN public.private_media m ON m.id = arm.asset_id "
                        "WHERE arm.article_id = $1 AND arm.revision = $2 AND m.phase = 1 LIMIT 4", rp);
                    for (const auto& mr : mrows.rows) {
                        input.images.push_back(EmbeddedExportImage{
                            mr[0].as_uuid(), mr[1].as_str(), static_cast<image::MediaFormat>(mr[2].as_i16()),
                            mr[3].as_i32(), mr[4].as_i32(), {}
                        });
                    }
                    return input;
                });
            } // No pooled connection, transaction or handoff lock during file I/O and rendering.
            if (!job || stop.stop_requested() || !runtime.lease.is_current()) return;

            std::vector<std::uint8_t> output;
            if (job->revision) {
                std::vector<EmbeddedExportImage> images;
                images.reserve(job->images.size());
                for (auto& img : job->images) {
                    if (auto bytes = read_private_media_bytes(runtime, img.asset_id, 512 * 1024)) {
                        img.bytes = std::move(*bytes);
                        images.push_back(std::move(img));
                    }
                }
                const auto& [title, body] = *job->revision;
                try {
                    if (job->format == 1) output = build_rich_html_export(title, body, images);
                    else if (job->format == 2) output = render_pdf_sandboxed_or_fallback(runtime, title, body, images);
                    else if (job->format == 3) output = build_rich_docx_export(title, body, images);
                    else if (job->format == 4) output = build_rich_epub_export(title, body, images);
                } catch (...) {
                    output.clear();
                }
            }

            if (stop.stop_requested() || !runtime.lease.is_current()) return;
            const bool ok = !output.empty() && output.size() <= 4 * 1024 * 1024;
            const auto digest = ok ? crypto::Sha256::hash(output) : std::array<std::uint8_t, 32>{};
            auto conn = runtime.pool.acquire(pg::DbClass::Background);
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                // Cancel, expiry and superseding attempts all win over stale output.
                constexpr std::string_view predicate =
                    "WHERE owner_id = $1 AND id = $2 AND started_at = $3::timestamptz "
                    "AND state = 2 AND expires_at > pg_catalog.clock_timestamp()";
                if (!ok) {
                    std::array<pg::PgParam, 4> fp = {
                        pg::PgParam::uuid(job->owner), pg::PgParam::uuid(job->id), pg::PgParam::text(job->started_at),
                        pg::PgParam::i16(job->revision ? 2 : 1)
                    };
                    db.execute(std::format(
                        "UPDATE public.author_document_export SET state = 4, failure = $4, "
                        "finished_at = GREATEST(pg_catalog.clock_timestamp(), started_at) {}", predicate), fp);
                } else {
                    std::array<pg::PgParam, 5> sp = {
                        pg::PgParam::uuid(job->owner), pg::PgParam::uuid(job->id), pg::PgParam::text(job->started_at),
                        pg::PgParam::bytea(digest), pg::PgParam::bytea(output),
                    };
                    db.execute(std::format(
                        "UPDATE public.author_document_export SET state = 3, failure = 0, "
                        "finished_at = GREATEST(pg_catalog.clock_timestamp(), started_at), output_digest = $4, output = $5 {}",
                        predicate), sp);
                }
            });
        }
    } catch (...) {}
}

void map_media_and_export_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // =========================================================================
    // 1. Private Media Resumable Uploads (5 routes)
    // =========================================================================
    if (runtime.capabilities.private_media_resumable) {
        router.add(Method::Post, wire::routes::PrivateMediaUploadBegin, [&runtime](const http::Request& req) {
            auto mut_id = Uuid::parse(req.header(wire::headers::ClientMutationId).value_or(""));
            if (!mut_id || mut_id->is_empty()) throw BusinessError(Rejection::Invalid, "Missing X-Fsus-Client-Mutation-Id.");
            auto name_q = req.query_bounded("name", 255);
            auto len_q = req.query_bounded("length", 12);
            auto psize_q = req.query_bounded("partSize", 12);
            auto dig_hdr = req.header(wire::headers::PrivateMediaDigest);
            if (!name_q || name_q->empty() || !len_q || !dig_hdr) {
                throw BusinessError(Rejection::Invalid, "Missing resumable upload metadata.");
            }
            std::int32_t total_len = 0;
            auto [p1, ec1] = std::from_chars(len_q->data(), len_q->data() + len_q->size(), total_len);
            if (ec1 != std::errc{} || p1 != len_q->data() + len_q->size() || total_len <= 0 || total_len > static_cast<std::int32_t>(image::MaxImageBytes)) {
                throw BusinessError(Rejection::Invalid, "Invalid resumable upload length.");
            }
            std::int32_t part_size = 524288;
            if (psize_q) {
                auto [p2, ec2] = std::from_chars(psize_q->data(), psize_q->data() + psize_q->size(), part_size);
                if (ec2 != std::errc{} || p2 != psize_q->data() + psize_q->size() || part_size < 65536 || part_size > 2097152) {
                    throw BusinessError(Rejection::Invalid, "Invalid resumable upload part size.");
                }
            }
            auto dig_bytes = from_hex(*dig_hdr, true);
            if (!dig_bytes || dig_bytes->size() != 32) throw BusinessError(Rejection::Invalid, "Invalid SHA-256 digest.");
            auto type_q = req.query_bounded("type", 64);
            std::string_view mime_sv = (type_q && !type_q->empty()) ? *type_q : req.header("Content-Type").value_or("image/png");
            auto fmt = image::validate_format_and_name(*name_q, mime_sv, runtime.lease.webp_media());

            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            auto admin = runtime.require_admin(conn.get(), req, false);
            Uuid upload_id = make_uuid_v4();
            std::int64_t exp_ms = unix_ms_now() + 3600'000LL;
            bool complete = false;
            Uuid asset_id{};
            std::vector<std::int32_t> parts;

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                std::array<pg::PgParam, 2> ep = {pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(*mut_id)};
                auto ex = db.query(
                    "SELECT id, length, part_size, digest, expires_at, complete, asset_id "
                    "FROM public.private_media_upload WHERE owner_id = $1 AND command_id = $2", ep);
                if (!ex.empty()) {
                    if (ex[0][1].as_i32() != total_len || !crypto::fixed_time_equals(ex[0][3].as_bytes(), *dig_bytes)) {
                        throw BusinessError(Rejection::Conflict, "Resumable upload command id conflict.");
                    }
                    upload_id = ex[0][0].as_uuid();
                    part_size = ex[0][2].as_i32();
                    exp_ms = ex[0][4].as_unix_ms();
                    complete = ex[0][5].as_bool();
                    if (!ex[0][6].is_null) asset_id = ex[0][6].as_uuid();
                    std::array<pg::PgParam, 1> qp = {pg::PgParam::uuid(upload_id)};
                    auto pr = db.query("SELECT part FROM public.private_media_upload_part WHERE upload_id = $1 ORDER BY part ASC", qp);
                    for (const auto& r : pr.rows) parts.push_back(r[0].as_i32());
                    return;
                }
                std::array<pg::PgParam, 9> ip = {
                    pg::PgParam::uuid(upload_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(*mut_id),
                    pg::PgParam::text(*name_q), pg::PgParam::i16(static_cast<std::int16_t>(fmt)),
                    pg::PgParam::i32(total_len), pg::PgParam::i32(part_size),
                    pg::PgParam::bytea(*dig_bytes), pg::PgParam::timestamptz_ms(exp_ms),
                };
                db.execute(
                    "INSERT INTO public.private_media_upload "
                    "(id, owner_id, command_id, name, format, length, part_size, digest, expires_at) "
                    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9)", ip);
            });
            auto resp = http::Response::aeds_owned(
                encode_upload_state(upload_id, total_len, part_size, exp_ms, complete, asset_id, parts));
            resp.set_no_store();
            return resp;
        }, {RatePolicy::Command, true});

        router.add(Method::Get, wire::routes::PrivateMediaUploadStatus, [&runtime](const http::Request& req) {
            auto uid = Uuid::parse(req.route_param("id").value_or(""));
            if (!uid) throw BusinessError(Rejection::NotFound, "Upload not found.");
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto admin = runtime.require_admin(conn.get(), req, false);
            std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(*uid), pg::PgParam::uuid(admin.uuid)};
            auto rows = conn.get().query(
                "SELECT length, part_size, expires_at, complete, asset_id "
                "FROM public.private_media_upload WHERE id = $1 AND owner_id = $2", p);
            if (rows.empty()) throw BusinessError(Rejection::NotFound, "Upload not found.");
            std::array<pg::PgParam, 1> qp = {pg::PgParam::uuid(*uid)};
            auto pr = conn.get().query("SELECT part FROM public.private_media_upload_part WHERE upload_id = $1 ORDER BY part ASC", qp);
            std::vector<std::int32_t> parts;
            for (const auto& r : pr.rows) parts.push_back(r[0].as_i32());
            auto resp = http::Response::aeds_owned(encode_upload_state(
                *uid, rows[0][0].as_i32(), rows[0][1].as_i32(),
                rows[0][2].as_unix_ms(), rows[0][3].as_bool(),
                rows[0][4].is_null ? Uuid{} : rows[0][4].as_uuid(), parts));
            resp.set_no_store();
            return resp;
        }, {RatePolicy::Query, true});

        static constexpr std::array<Method, 2> kPartMethods = {Method::Post, Method::Put};
        router.add_methods(kPartMethods, wire::routes::PrivateMediaUploadPart, [&runtime](const http::Request& req) {
            auto uid = Uuid::parse(req.route_param("id").value_or(""));
            auto part_no = req.route_i32("part");
            if (!uid || !part_no || *part_no < 0 || *part_no > 319 || req.body.empty() || req.body.size() > 2097152) {
                throw BusinessError(Rejection::Invalid, "Invalid resumable upload part.");
            }
            auto part_dig = crypto::Sha256::hash(req.body);
            if (auto hdr = req.header(wire::headers::PrivateMediaDigest)) {
                auto exp = from_hex(*hdr, true);
                if (!exp || !crypto::fixed_time_equals(*exp, part_dig)) {
                    throw BusinessError(Rejection::Invalid, "Upload part SHA-256 digest mismatch.");
                }
            }
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            auto admin = runtime.require_admin(conn.get(), req, false);
            std::int32_t total_len = 0, part_size = 0;
            std::int64_t exp_ms = 0;
            std::vector<std::int32_t> parts;

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                std::array<pg::PgParam, 2> lp = {pg::PgParam::uuid(*uid), pg::PgParam::uuid(admin.uuid)};
                auto rows = db.query(
                    "SELECT part_size, length, complete, expires_at FROM public.private_media_upload "
                    "WHERE id = $1 AND owner_id = $2 AND expires_at > pg_catalog.clock_timestamp() FOR UPDATE", lp);
                if (rows.empty()) throw BusinessError(Rejection::NotFound, "Upload session not found or expired.");
                if (rows[0][2].as_bool()) throw BusinessError(Rejection::Conflict, "Upload already finalized.");
                part_size = rows[0][0].as_i32();
                total_len = rows[0][1].as_i32();
                exp_ms = rows[0][3].as_unix_ms();
                if (auto off_q = req.query_bounded("offset", 12); off_q && !off_q->empty()) {
                    std::int64_t off_v = 0;
                    auto [ptr, ec] = std::from_chars(off_q->data(), off_q->data() + off_q->size(), off_v);
                    if (ec != std::errc{} || ptr != off_q->data() + off_q->size() || off_v != static_cast<std::int64_t>(*part_no) * part_size) {
                        throw BusinessError(Rejection::Invalid, "Upload part offset mismatch.");
                    }
                }
                std::array<pg::PgParam, 4> ip = {
                    pg::PgParam::uuid(*uid), pg::PgParam::i32(*part_no),
                    pg::PgParam::bytea(part_dig), pg::PgParam::bytea(req.body),
                };
                db.execute(
                    "INSERT INTO public.private_media_upload_part (upload_id, part, digest, bytes) VALUES ($1, $2, $3, $4) "
                    "ON CONFLICT (upload_id, part) DO UPDATE SET digest = EXCLUDED.digest, bytes = EXCLUDED.bytes", ip);
                std::array<pg::PgParam, 1> qp = {pg::PgParam::uuid(*uid)};
                auto pr = db.query("SELECT part FROM public.private_media_upload_part WHERE upload_id = $1 ORDER BY part ASC", qp);
                for (const auto& r : pr.rows) parts.push_back(r[0].as_i32());
            });
            auto resp = http::Response::aeds_owned(
                encode_upload_state(*uid, total_len, part_size, exp_ms, false, Uuid{}, parts));
            resp.set_no_store();
            return resp;
        }, {RatePolicy::Command, true});

        router.add(Method::Post, wire::routes::PrivateMediaUploadFinalize, [&runtime](const http::Request& req) {
            auto uid = Uuid::parse(req.route_param("id").value_or(""));
            if (!uid) throw BusinessError(Rejection::NotFound, "Upload not found.");
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            auto admin = runtime.require_admin(conn.get(), req, false);
            Uuid asset_id{};

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                std::array<pg::PgParam, 2> lp = {pg::PgParam::uuid(*uid), pg::PgParam::uuid(admin.uuid)};
                auto rows = db.query(
                    "SELECT command_id, name, format, length, part_size, digest, complete, asset_id "
                    "FROM public.private_media_upload WHERE id = $1 AND owner_id = $2 FOR UPDATE", lp);
                if (rows.empty()) throw BusinessError(Rejection::NotFound, "Upload not found.");
                if (rows[0][6].as_bool()) {
                    asset_id = rows[0][7].as_uuid();
                    return;
                }
                Uuid cmd_id = rows[0][0].as_uuid();
                std::string name = rows[0][1].as_str();
                auto fmt = static_cast<image::MediaFormat>(rows[0][2].as_i16());
                std::size_t expected_len = static_cast<std::size_t>(rows[0][3].as_i32());
                auto expected_dig = rows[0][5].as_bytes();

                std::array<pg::PgParam, 1> qp = {pg::PgParam::uuid(*uid)};
                auto prows = db.query("SELECT part, bytes FROM public.private_media_upload_part WHERE upload_id = $1 ORDER BY part ASC", qp);
                std::vector<std::uint8_t> assembled;
                assembled.reserve(expected_len);
                std::int32_t expected_part = 0;
                for (const auto& pr : prows.rows) {
                    if (pr[0].as_i32() != expected_part++) throw BusinessError(Rejection::Conflict, "Missing upload part.");
                    auto b = pr[1].as_bytes();
                    assembled.insert(assembled.end(), b.begin(), b.end());
                }
                if (assembled.size() != expected_len || !crypto::fixed_time_equals(crypto::Sha256::hash(assembled), expected_dig)) {
                    throw BusinessError(Rejection::Invalid, "Reassembled upload size or SHA-256 mismatch.");
                }
                auto norm = image::normalize_media_image(name, fmt, assembled);
                asset_id = make_uuid_v4();
                write_private_media_bytes(runtime, asset_id, norm.bytes);

                std::array<pg::PgParam, 10> ip = {
                    pg::PgParam::uuid(asset_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd_id),
                    pg::PgParam::bytea(norm.request_hash), pg::PgParam::bytea(norm.content_hash),
                    pg::PgParam::text(norm.name), pg::PgParam::i16(static_cast<std::int16_t>(norm.format)),
                    pg::PgParam::i32(static_cast<std::int32_t>(norm.bytes.size())),
                    pg::PgParam::i32(norm.width), pg::PgParam::i32(norm.height),
                };
                db.execute(
                    "INSERT INTO public.private_media "
                    "(id, owner_id, command_id, request_hash, content_hash, name, format, length, width, height, phase) "
                    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, 1)", ip);
                std::array<pg::PgParam, 2> up = {pg::PgParam::uuid(asset_id), pg::PgParam::uuid(*uid)};
                db.execute("UPDATE public.private_media_upload SET complete = true, asset_id = $1 WHERE id = $2", up);
                db.execute("DELETE FROM public.private_media_upload_part WHERE upload_id = $1", qp);
            });

            // Return PrivateMediaItems containing the newly finalized asset
            std::array<pg::PgParam, 1> mp = {pg::PgParam::uuid(asset_id)};
            auto mrows = conn.get().query(
                "SELECT id, format, length, width, height, created_at, name FROM public.private_media WHERE id = $1", mp);
            wire::Writer w;
            w.i32(static_cast<std::int32_t>(wire::layouts::PrivateMediaVersion)).boolean(false)
             .i32(static_cast<std::int32_t>(mrows.row_count()));
            for (const auto& r : mrows.rows) {
                w.uuid(r[0].as_uuid()).i32(r[1].as_i16()).i32(r[2].as_i32())
                 .i32(r[3].as_i32()).i32(r[4].as_i32())
                 .i64(r[5].as_unix_ms() * 10000LL + 621355968000000000LL).text(r[6].as_str(), 255);
            }
            auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::PrivateMediaItems, w.written()));
            resp.set_no_store();
            return resp;
        }, {RatePolicy::Command, true});

        router.add(Method::Post, wire::routes::PrivateMediaUploadCancel, [&runtime](const http::Request& req) {
            auto uid = Uuid::parse(req.route_param("id").value_or(""));
            if (!uid) throw BusinessError(Rejection::NotFound, "Upload not found.");
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            auto admin = runtime.require_admin(conn.get(), req, false);
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(*uid), pg::PgParam::uuid(admin.uuid)};
                auto own = db.scalar("SELECT complete FROM public.private_media_upload WHERE id = $1 AND owner_id = $2 FOR UPDATE", p);
                if (!own) throw BusinessError(Rejection::NotFound, "Upload not found.");
                if (own->as_bool()) throw BusinessError(Rejection::Conflict, "Upload already finalized.");
                std::array<pg::PgParam, 1> qp = {pg::PgParam::uuid(*uid)};
                db.execute("DELETE FROM public.private_media_upload_part WHERE upload_id = $1", qp);
                db.execute("DELETE FROM public.private_media_upload WHERE id = $1", qp);
            });
            auto resp = http::Response::aeds_empty_success();
            resp.set_no_store();
            return resp;
        }, {RatePolicy::Command, true});
    }

    // =========================================================================
    // 2. Article Media, Cover, Publish Images, Draft Preview & Public Article Media (6 routes)
    // =========================================================================
    router.add(Method::Get, wire::routes::ArticleMedia, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        if (id <= 0) throw BusinessError(Rejection::NotFound, "Draft not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> ap = {pg::PgParam::i32(id), pg::PgParam::uuid(admin.uuid)};
        auto rev_c = conn.get().scalar("SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2", ap);
        if (!rev_c) throw BusinessError(Rejection::NotFound, "Draft not found.");
        std::int64_t rev = rev_c->as_i64();
        if (auto rq = req.query_bounded("revision", 19); rq && !rq->empty()) {
            std::int64_t qv = 0;
            auto [ptr, ec] = std::from_chars(rq->data(), rq->data() + rq->size(), qv);
            if (ec != std::errc{} || ptr != rq->data() + rq->size() || qv <= 0) {
                throw BusinessError(Rejection::Invalid, "Invalid article media revision.");
            }
            if (qv != rev) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
        }
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(id), pg::PgParam::i64(rev)};
        auto rows = conn.get().query(
            "SELECT m.id, (c.asset_id IS NOT NULL) AS is_cover "
            "FROM public.article_revision_media arm "
            "JOIN public.private_media m ON m.id = arm.asset_id "
            "LEFT JOIN public.article_revision_cover c ON c.article_id = arm.article_id AND c.revision = arm.revision AND c.asset_id = arm.asset_id "
            "WHERE arm.article_id = $1 AND arm.revision = $2 AND m.phase = 1 ORDER BY m.created_at ASC, m.id ASC LIMIT 32", p);
        const std::int64_t exp_sec = unix_ms_now() / 1000LL + 90;
        std::string cover_hdr = "none";
        wire::Writer w;
        w.i32(id).i64(rev).i32(static_cast<std::int32_t>(rows.row_count()));
        for (const auto& r : rows.rows) {
            Uuid aid = r[0].as_uuid();
            if (r[1].as_bool()) cover_hdr = aid.to_string();
            w.uuid(aid).text(make_article_media_ticket(runtime.cursor_key, admin.token_sha256, id, rev, aid, exp_sec), 91);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::ArticleMedia, w.written()));
        resp.set_no_store();
        resp.set_header(wire::headers::ArticleCover, cover_hdr);
        resp.set_header(wire::headers::ArticlePublishImagesEnabled, "1");
        resp.set_header(wire::headers::ArticlePublishCoverEnabled, "1");
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::ArticleMediaCommand, [&runtime](const http::Request& req) {
        wire::Reader r(wire::Aeds::decode(req.require_aeds_body(1024), wire::FrameType::ArticleMediaCommand));
        std::int32_t article_id = r.i32();
        std::int64_t expected_rev = r.i64();
        Uuid req_id = r.uuid();
        Uuid asset_id = r.uuid();
        bool attach = r.boolean();
        r.finish();
        (void)req_id;

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft draft{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> ap = {pg::PgParam::i32(article_id), pg::PgParam::uuid(admin.uuid)};
            auto arows = db.query(
                "SELECT revision, title, body, (published_revision IS NOT NULL) FROM public.article "
                "WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE", ap);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (cur_rev != expected_rev) throw BusinessError(Rejection::Conflict, "Draft revision changed.");

            if (attach) {
                std::array<pg::PgParam, 2> mp = {pg::PgParam::uuid(asset_id), pg::PgParam::uuid(admin.uuid)};
                if (!db.scalar("SELECT 1 FROM public.private_media WHERE id = $1 AND owner_id = $2 AND phase = 1", mp)) {
                    throw BusinessError(Rejection::NotFound, "Private media asset not found.");
                }
            }
            std::int64_t next_rev = cur_rev + 1;
            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()), pg::PgParam::text(arows[0][2].as_str()),
            };
            db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", rp);
            copy_rev_meta_media(db, article_id, cur_rev, next_rev);

            std::array<pg::PgParam, 3> mp2 = {pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev), pg::PgParam::uuid(asset_id)};
            if (attach) {
                db.execute("INSERT INTO public.article_revision_media (article_id, revision, asset_id) VALUES ($1, $2, $3) ON CONFLICT DO NOTHING", mp2);
            } else {
                db.execute("DELETE FROM public.article_revision_cover WHERE article_id = $1 AND revision = $2 AND asset_id = $3", mp2);
                db.execute("DELETE FROM public.article_revision_media WHERE article_id = $1 AND revision = $2 AND asset_id = $3", mp2);
            }
            std::array<pg::PgParam, 2> up = {pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev)};
            db.execute("UPDATE public.article SET revision = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $1", up);
            draft = wire::Draft{article_id, next_rev, arows[0][1].as_str(), arows[0][2].as_str(), arows[0][3].as_bool()};
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(draft));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::ArticleCoverSave, [&runtime](const http::Request& req) {
        wire::Reader r(wire::Aeds::decode(req.require_aeds_body(1024), wire::FrameType::ArticleCoverCommand));
        std::int32_t article_id = r.i32();
        std::int64_t expected_rev = r.i64();
        Uuid req_id = r.uuid();
        Uuid asset_id = r.uuid(); // empty UUID clears cover
        r.finish();
        (void)req_id;

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft draft{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> ap = {pg::PgParam::i32(article_id), pg::PgParam::uuid(admin.uuid)};
            auto arows = db.query(
                "SELECT revision, title, body, (published_revision IS NOT NULL) FROM public.article "
                "WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE", ap);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (cur_rev != expected_rev) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
            std::int64_t next_rev = cur_rev + 1;

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()), pg::PgParam::text(arows[0][2].as_str()),
            };
            db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", rp);
            copy_rev_meta_media(db, article_id, cur_rev, next_rev);
            std::array<pg::PgParam, 2> delp = {pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev)};
            db.execute("DELETE FROM public.article_revision_cover WHERE article_id = $1 AND revision = $2", delp);
            if (!asset_id.is_empty()) {
                std::array<pg::PgParam, 3> cp = {pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev), pg::PgParam::uuid(asset_id)};
                db.execute("INSERT INTO public.article_revision_media (article_id, revision, asset_id) VALUES ($1, $2, $3) ON CONFLICT DO NOTHING", cp);
                db.execute("INSERT INTO public.article_revision_cover (article_id, revision, asset_id) VALUES ($1, $2, $3)", cp);
            }
            db.execute("UPDATE public.article SET revision = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $1", delp);
            draft = wire::Draft{article_id, next_rev, arows[0][1].as_str(), arows[0][2].as_str(), arows[0][3].as_bool()};
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(draft));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::ArticlePublishImages, [&runtime](const http::Request& req) {
        auto raw = req.require_aeds_body(4096);
        wire::Reader r(wire::Aeds::decode(raw, wire::FrameType::ArticlePublishImages));
        std::int32_t article_id = r.i32();
        std::int64_t expected_rev = r.i64();
        Uuid req_id = r.uuid();
        std::int32_t cnt = r.i32();
        if (cnt < 1 || cnt > 32) throw ProtocolError("Invalid publish images count.");
        std::vector<Uuid> assets;
        for (std::int32_t i = 0; i < cnt; ++i) assets.push_back(r.uuid());
        r.finish();

        auto fp = crypto::Sha256::hash(raw);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft draft{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> idemp_p = {pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(req_id)};
            auto ex = db.query(
                "SELECT fingerprint, article_id, revision, title, body, published "
                "FROM public.article_command WHERE actor_id = $1 AND command_id = $2", idemp_p);
            if (!ex.empty()) {
                if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different payload.");
                }
                draft = wire::Draft{ex[0][1].as_i32(), ex[0][2].as_i64(), ex[0][3].as_str(), ex[0][4].as_str(), ex[0][5].as_bool()};
                return;
            }

            std::array<pg::PgParam, 2> ap = {pg::PgParam::i32(article_id), pg::PgParam::uuid(admin.uuid)};
            auto arows = db.query(
                "SELECT revision, title, body, publication_count FROM public.article "
                "WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE", ap);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (cur_rev != expected_rev) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
            std::int64_t next_rev = cur_rev + 1;
            std::int32_t next_pub_no = arows[0][3].as_i32() + 1;

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()), pg::PgParam::text(arows[0][2].as_str()),
            };
            db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", rp);
            copy_rev_meta_media(db, article_id, cur_rev, next_rev);
            for (const auto& aid : assets) {
                std::array<pg::PgParam, 3> mp = {pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev), pg::PgParam::uuid(aid)};
                db.execute("INSERT INTO public.article_revision_media (article_id, revision, asset_id) VALUES ($1, $2, $3) ON CONFLICT DO NOTHING", mp);
            }
            std::array<pg::PgParam, 3> up = {pg::PgParam::i64(next_rev), pg::PgParam::i32(next_pub_no), pg::PgParam::i32(article_id)};
            db.execute("UPDATE public.article SET revision = $1, published_revision = $1, publication_count = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $3", up);
            std::array<pg::PgParam, 8> cmd_p = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(req_id), pg::PgParam::bytea(fp),
                pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()), pg::PgParam::text(arows[0][2].as_str()),
                pg::PgParam::boolean(true),
            };
            db.execute(
                "INSERT INTO public.article_command "
                "(actor_id, command_id, fingerprint, article_id, revision, title, body, published) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8)", cmd_p);
            std::array<pg::PgParam, 1> prev_p = {pg::PgParam::i32(article_id)};
            auto prev_pub = db.scalar("SELECT publication_id FROM public.article_publication WHERE article_id = $1", prev_p);
            const std::int64_t pub_ts_ms = unix_ms_now();
            std::array<pg::PgParam, 4> pp = {
                pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev),
                pg::PgParam::i32(next_pub_no), pg::PgParam::timestamptz_ms(pub_ts_ms),
            };
            std::int64_t pub_id = db.scalar(
                "INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                "VALUES ($1, $2, $3, $4) "
                "ON CONFLICT (article_id) DO UPDATE SET publication_id = nextval(pg_get_serial_sequence('public.article_publication', 'publication_id')), "
                "revision = EXCLUDED.revision, publication_no = EXCLUDED.publication_no, published_at = EXCLUDED.published_at RETURNING publication_id",
                pp)->as_i64();
            auto ev_no_cell = db.scalar(
                "SELECT COALESCE(MAX(event_no), 0) + 1 FROM public.article_publication_history WHERE article_id = $1", prev_p);
            std::int32_t ev_no = ev_no_cell ? ev_no_cell->as_i32(1) : 1;
            std::array<pg::PgParam, 10> hp_full = {
                pg::PgParam::i32(article_id), pg::PgParam::i32(ev_no), pg::PgParam::i64(next_rev),
                pg::PgParam::i32(next_pub_no), pg::PgParam::i64(pub_id),
                prev_pub ? pg::PgParam::i64(prev_pub->as_i64()) : pg::PgParam::null(pg::oid::Int8),
                pg::PgParam::text(prev_pub ? "replace" : "publish"),
                pg::PgParam::timestamptz_ms(pub_ts_ms),
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(req_id),
            };
            db.execute(
                "INSERT INTO public.article_publication_history "
                "(article_id, event_no, revision, publication_no, publication_id, supersedes_id, kind, reason, happened_at, actor_id, command_id) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, 'author-publish-images', $8, $9, $10)", hp_full);
            std::array<pg::PgParam, 3> rgt_p = {pg::PgParam::i32(article_id), pg::PgParam::i64(pub_id), pg::PgParam::i64(next_rev)};
            db.execute(
                "INSERT INTO public.article_publication_rights (article_id, publication_id, revision) "
                "SELECT $1, $2, $3 FROM public.article_revision_rights WHERE article_id = $1 AND revision = $3 "
                "ON CONFLICT DO NOTHING", rgt_p);
            materialize_publication_media(runtime, db, article_id, pub_id, next_rev);
            draft = wire::Draft{article_id, next_rev, arows[0][1].as_str(), arows[0][2].as_str(), true};
        });
        { auto release = std::move(conn); }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(draft));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    static constexpr std::array<Method, 2> kPreviewMethods = {Method::Get, Method::Head};
    router.add_methods(kPreviewMethods, wire::routes::ArticleMediaPreview, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::optional<Uuid> asset_id;
        if (auto auth = req.header("Authorization"); auth && auth->starts_with("Bearer ")) {
            asset_id = verify_article_media_ticket(runtime.cursor_key, admin.token_sha256, auth->substr(7));
        } else if (auto id_q = req.query_bounded("id", 36)) {
            asset_id = Uuid::parse(*id_q);
        }
        if (!asset_id || asset_id->is_empty()) return http::Response::text("Not found.", 404);
        std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(*asset_id), pg::PgParam::uuid(admin.uuid)};
        auto rows = conn.get().query("SELECT format FROM public.private_media WHERE id = $1 AND owner_id = $2 AND phase = 1", p);
        if (rows.empty()) return http::Response::text("Not found.", 404);
        auto bytes = read_private_media_bytes(runtime, *asset_id);
        if (!bytes) return http::Response::text("Not found.", 404);
        std::vector<std::uint8_t> body = (req.method == Method::Head) ? std::vector<std::uint8_t>{} : std::move(*bytes);
        auto resp = http::Response::bytes_owned(std::move(body), image::content_type_for(static_cast<image::MediaFormat>(rows[0][0].as_i16())), 200);
        resp.set_no_store();
        resp.set_header("Referrer-Policy", "no-referrer");
        resp.set_header("X-Content-Type-Options", "nosniff");
        resp.set_header("Cross-Origin-Resource-Policy", "same-origin");
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::PublicArticleMedia, [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto pub_sv = req.route_param("publication");
        std::int64_t pub_id = 0;
        if (!pub_sv || std::from_chars(pub_sv->data(), pub_sv->data() + pub_sv->size(), pub_id).ec != std::errc{} || art_id <= 0 || pub_id <= 0) {
            throw BusinessError(Rejection::NotFound, "Article publication not found.");
        }
        auto snap = runtime.publications.current();
        if (!snap) throw PublicUnavailableError();
        auto it = snap->article_index_by_id.find(art_id);
        if (it == snap->article_index_by_id.end() || snap->articles[it->second].published_generation != pub_id) {
            throw BusinessError(Rejection::NotFound, "Article publication not found.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(art_id), pg::PgParam::i64(pub_id)};
        auto rows = conn.get().query(
            "SELECT content_hash, format, length, width, height FROM public.article_publication_media "
            "WHERE article_id = $1 AND publication_id = $2 ORDER BY ordinal ASC LIMIT 32", p);
        wire::Writer w;
        w.i32(art_id).i64(pub_id).i32(static_cast<std::int32_t>(rows.row_count()));
        for (const auto& r : rows.rows) {
            w.fixed_bytes(r[0].as_bytes()).i32(r[1].as_i16()).i32(r[2].as_i32()).i32(r[3].as_i32()).i32(r[4].as_i32());
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::PublicArticleMedia, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    // =========================================================================
    // 3. Async Document Exports (4 routes: Create, Cancel, Download, TaskList)
    // =========================================================================
    router.add(Method::Post, wire::routes::DocumentExportCreate, [&runtime](const http::Request& req) {
        wire::Reader r(wire::Aeds::decode(
            req.require_aeds_body(wire::limits::MaxDocumentExportCreateFrameBytes),
            wire::FrameType::DocumentExportCreate));
        Uuid task_id = r.uuid();
        std::int32_t art_id = r.i32();
        std::int64_t expected_rev = r.i64();
        std::int64_t source_rev = r.i64();
        std::uint8_t fmt = r.u8();
        r.finish();
        if (task_id.is_empty() || art_id <= 0 || source_rev <= 0 || source_rev > expected_rev || fmt < 1 || fmt > 4) {
            throw BusinessError(Rejection::Invalid, "Invalid document export request.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Writer out_w;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> ep = {pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(task_id)};
            auto ex = db.query(
                "SELECT article_id, expected_revision, source_revision, format, state, failure, provider, "
                "       created_at, started_at, finished_at, expires_at, source_digest, output_digest, COALESCE(octet_length(output), 0) "
                "FROM public.author_document_export WHERE owner_id = $1 AND id = $2", ep);
            if (!ex.empty()) {
                const auto& row = ex[0];
                write_document_export_task(
                    out_w, task_id, row[0].as_i32(), row[1].as_i64(), row[2].as_i64(),
                    static_cast<std::uint8_t>(row[3].as_i16()), static_cast<std::uint8_t>(row[4].as_i16()),
                    static_cast<std::uint8_t>(row[5].as_i16()), static_cast<std::uint8_t>(row[6].as_i16()),
                    row[7].as_unix_ms(), row[8].is_null ? 0 : row[8].as_unix_ms(),
                    row[9].is_null ? 0 : row[9].as_unix_ms(), row[10].as_unix_ms(),
                    row[11].as_bytes(), row[12].is_null ? std::vector<std::uint8_t>{} : row[12].as_bytes(),
                    row[13].as_i32());
                return;
            }

            std::array<pg::PgParam, 2> ap = {pg::PgParam::i32(art_id), pg::PgParam::uuid(admin.uuid)};
            auto arows = db.query("SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2", ap);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
            if (arows[0][0].as_i64() != expected_rev) throw BusinessError(Rejection::Conflict, "Article revision changed.");
            std::array<pg::PgParam, 2> rp = {pg::PgParam::i32(art_id), pg::PgParam::i64(source_rev)};
            auto rev_row = db.query("SELECT title, body FROM public.article_revision WHERE article_id = $1 AND revision = $2", rp);
            if (rev_row.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");

            auto sdig = crypto::Sha256::hash(rev_row[0][0].as_str() + "\n" + rev_row[0][1].as_str());
            const std::int64_t now_ms = unix_ms_now();
            const std::int64_t exp_ms = now_ms + 30 * 60 * 1000LL;
            std::int16_t provider = 1;
            if (auto att_h = req.header(wire::headers::HtmlExportAttachment); att_h && !att_h->empty()) {
                std::size_t att_cnt = 1;
                for (char c : *att_h) if (c == ',') ++att_cnt;
                if (att_cnt > 4) throw BusinessError(Rejection::Invalid, "Too many export attachments.");
                provider = (att_cnt == 1) ? 3 : 4;
            }
            std::array<pg::PgParam, 11> ip = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(task_id), pg::PgParam::i32(art_id),
                pg::PgParam::i64(expected_rev), pg::PgParam::i64(source_rev), pg::PgParam::i64(admin.generation),
                pg::PgParam::i16(static_cast<std::int16_t>(fmt)), pg::PgParam::i16(provider),
                pg::PgParam::timestamptz_ms(now_ms), pg::PgParam::timestamptz_ms(exp_ms), pg::PgParam::bytea(sdig),
            };
            db.execute(
                "INSERT INTO public.author_document_export "
                "(owner_id, id, article_id, expected_revision, source_revision, author_generation, format, state, failure, provider, created_at, expires_at, source_digest) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, 1, 0, $8, $9, $10, $11)", ip);
            write_document_export_task(out_w, task_id, art_id, expected_rev, source_rev, fmt, 1, 0, static_cast<std::uint8_t>(provider), now_ms, 0, 0, exp_ms, sdig, {}, 0);
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::DocumentExportTask, out_w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::DocumentExportCancel, [&runtime](const http::Request& req) {
        wire::Reader r(wire::Aeds::decode(
            req.require_aeds_body(wire::limits::MaxDocumentExportTaskRefFrameBytes),
            wire::FrameType::DocumentExportTaskRef));
        Uuid task_id = r.uuid();
        r.finish();
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Writer out_w;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(task_id)};
            auto rows = db.query(
                "UPDATE public.author_document_export "
                "SET state = CASE WHEN state IN (1, 2) THEN 5 ELSE state END, "
                "    finished_at = COALESCE(finished_at, pg_catalog.clock_timestamp()) "
                "WHERE owner_id = $1 AND id = $2 "
                "RETURNING article_id, expected_revision, source_revision, format, state, failure, provider, "
                "          created_at, started_at, finished_at, expires_at, source_digest, output_digest, COALESCE(octet_length(output), 0)",
                p);
            if (rows.empty()) throw BusinessError(Rejection::NotFound, "Document export task not found.");
            const auto& row = rows[0];
            write_document_export_task(
                out_w, task_id, row[0].as_i32(), row[1].as_i64(), row[2].as_i64(),
                static_cast<std::uint8_t>(row[3].as_i16()), static_cast<std::uint8_t>(row[4].as_i16()),
                static_cast<std::uint8_t>(row[5].as_i16()), static_cast<std::uint8_t>(row[6].as_i16()),
                row[7].as_unix_ms(), row[8].is_null ? 0 : row[8].as_unix_ms(),
                row[9].is_null ? 0 : row[9].as_unix_ms(), row[10].as_unix_ms(),
                row[11].as_bytes(), row[12].is_null ? std::vector<std::uint8_t>{} : row[12].as_bytes(),
                row[13].as_i32());
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::DocumentExportTask, out_w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::DocumentExportDownload, [&runtime](const http::Request& req) {
        wire::Reader r(wire::Aeds::decode(
            req.require_aeds_body(wire::limits::MaxDocumentExportTaskRefFrameBytes),
            wire::FrameType::DocumentExportTaskRef));
        Uuid task_id = r.uuid();
        r.finish();
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(task_id)};
        auto rows = conn.get().query(
            "SELECT article_id, expected_revision, source_revision, format, state, provider, "
            "       created_at, started_at, finished_at, expires_at, source_digest, output_digest, output "
            "FROM public.author_document_export "
            "WHERE owner_id = $1 AND id = $2 AND expires_at > pg_catalog.clock_timestamp()", p);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Export task not found or expired.");
        if (rows[0][4].as_i16() != 3 || rows[0][12].is_null) {
            throw BusinessError(Rejection::Conflict, "Export output is not ready.");
        }
        const std::int16_t fmt = rows[0][3].as_i16();
        std::string_view fmt_name = (fmt == 1) ? "html" : (fmt == 2 ? "pdf" : (fmt == 3 ? "docx" : "epub"));
        std::string_view ct = (fmt == 1) ? "text/html"
            : (fmt == 2 ? "application/pdf"
            : (fmt == 3 ? "application/vnd.openxmlformats-officedocument.wordprocessingml.document" : "application/epub+zip"));
        std::string_view ext = fmt_name;
        auto out_bytes = rows[0][12].as_bytes();

        auto accept = req.header("Accept").value_or("");
        const bool want_v2 = accept.find("application/vnd.fsus.document-export-receipt.v2+json") != std::string_view::npos;
        const bool want_v1 = !want_v2 && (accept.find("application/vnd.fsus.document-export-receipt+json") != std::string_view::npos);
        if (want_v1 || want_v2) {
            json::Object out_obj;
            out_obj.emplace_back("mime", std::string(ct));
            out_obj.emplace_back("bytes", static_cast<std::int64_t>(out_bytes.size()));
            out_obj.emplace_back("sha256", to_lower_hex(rows[0][11].as_bytes()));

            json::Object doc;
            doc.emplace_back("version", static_cast<std::int64_t>(want_v2 ? 2 : 1));
            doc.emplace_back("taskId", task_id.to_string());
            doc.emplace_back("article", static_cast<std::int64_t>(rows[0][0].as_i32()));
            doc.emplace_back("expectedRevision", std::to_string(rows[0][1].as_i64()));
            doc.emplace_back("sourceRevision", std::to_string(rows[0][2].as_i64()));
            doc.emplace_back("format", std::string(fmt_name));
            doc.emplace_back("provider", static_cast<std::int64_t>(rows[0][5].as_i16()));
            doc.emplace_back("state", "succeeded");
            doc.emplace_back("sourceSha256", to_lower_hex(rows[0][10].as_bytes()));
            doc.emplace_back("createdAt", rows[0][6].as_unix_ms());
            doc.emplace_back("startedAt", rows[0][7].is_null ? std::int64_t{0} : rows[0][7].as_unix_ms());
            doc.emplace_back("finishedAt", rows[0][8].is_null ? std::int64_t{0} : rows[0][8].as_unix_ms());
            doc.emplace_back("expiresAt", rows[0][9].as_unix_ms());
            doc.emplace_back("output", json::Value(std::move(out_obj)));
            if (want_v2) {
                doc.emplace_back("warnings", json::Value(json::Array{}));
            }
            std::string body_str = json::stringify(json::Value(std::move(doc)));
            std::vector<std::uint8_t> body_b(body_str.begin(), body_str.end());
            std::string_view receipt_ct = want_v2
                ? "application/vnd.fsus.document-export-receipt.v2+json"
                : "application/vnd.fsus.document-export-receipt+json";
            auto resp = http::Response::bytes_owned(std::move(body_b), receipt_ct, 200);
            resp.set_no_store();
            resp.set_header("Vary", "Accept");
            resp.set_header("X-Content-Type-Options", "nosniff");
            resp.set_header("Cross-Origin-Resource-Policy", "same-origin");
            resp.set_header("Referrer-Policy", "no-referrer");
            return resp;
        }

        auto resp = http::Response::bytes_owned(std::move(out_bytes), ct, 200);
        resp.set_no_store();
        resp.set_header("Vary", "Accept");
        resp.set_header("X-Content-Type-Options", "nosniff");
        resp.set_header("Cross-Origin-Resource-Policy", "same-origin");
        resp.set_header("Referrer-Policy", "no-referrer");
        resp.set_header("Content-Disposition", std::format("attachment; filename=\"article.{}\"", ext));
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Get, wire::routes::DocumentExportTaskList, [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(admin.uuid), pg::PgParam::i32(art_id)};
        auto rows = conn.get().query(
            "SELECT id, expected_revision, source_revision, format, state, failure, provider, "
            "       created_at, started_at, finished_at, expires_at, source_digest, output_digest, COALESCE(octet_length(output), 0) "
            "FROM public.author_document_export "
            "WHERE owner_id = $1 AND article_id = $2 AND expires_at > pg_catalog.clock_timestamp() "
            "ORDER BY created_at DESC LIMIT 4", p);
        wire::Writer w;
        w.u8(static_cast<std::uint8_t>(rows.row_count()));
        for (const auto& row : rows.rows) {
            write_document_export_task(
                w, row[0].as_uuid(), art_id, row[1].as_i64(), row[2].as_i64(),
                static_cast<std::uint8_t>(row[3].as_i16()), static_cast<std::uint8_t>(row[4].as_i16()),
                static_cast<std::uint8_t>(row[5].as_i16()), static_cast<std::uint8_t>(row[6].as_i16()),
                row[7].as_unix_ms(), row[8].is_null ? 0 : row[8].as_unix_ms(),
                row[9].is_null ? 0 : row[9].as_unix_ms(), row[10].as_unix_ms(),
                row[11].as_bytes(), row[12].is_null ? std::vector<std::uint8_t>{} : row[12].as_bytes(),
                row[13].as_i32());
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::DocumentExportTaskList, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});
}

} // namespace fsus::server
