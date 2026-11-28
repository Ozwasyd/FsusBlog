module fsus.contracts;

import std;
import fsus.types;
import fsus.resources;
import fsus.json;
import fsus.crypto;
import fsus.markdown;
import fsus.aeds;

namespace fsus::contracts {

namespace {

[[nodiscard]] std::uint32_t murmur3_mix(std::uint32_t value) noexcept {
    return std::rotl(value * 0xcc9e2d51u, 15) * 0x1b873593u;
}

[[nodiscard]] std::uint32_t hash_utf8_bytes(std::span<const std::uint8_t> bytes) noexcept {
    std::uint32_t h = 0;
    std::size_t off = 0;
    while (bytes.size() - off >= 4) {
        h = std::rotl(h ^ murmur3_mix(read_u32_le(bytes.data() + off)), 13) * 5u + 0xe6546b64u;
        off += 4;
    }
    std::uint32_t tail = 0;
    for (std::size_t i = 0; off + i < bytes.size(); ++i) {
        tail |= static_cast<std::uint32_t>(bytes[off + i]) << (8 * i);
    }
    h ^= murmur3_mix(tail) ^ static_cast<std::uint32_t>(bytes.size());
    h = (h ^ (h >> 16)) * 0x85ebca6bu;
    h = (h ^ (h >> 13)) * 0xc2b2ae35u;
    return h ^ (h >> 16);
}

[[nodiscard]] std::uint32_t hash_term(std::string_view sv) noexcept {
    return hash_utf8_bytes(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(sv.data()), sv.size()));
}

void append_utf8_cp(std::string& out, char32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

[[nodiscard]] char32_t next_utf8_cp(std::string_view sv, std::size_t& idx) noexcept {
    if (idx >= sv.size()) return U'\0';
    auto b0 = static_cast<std::uint8_t>(sv[idx]);
    if (b0 < 0x80) { ++idx; return b0; }
    if ((b0 & 0xE0) == 0xC0 && idx + 1 < sv.size()) {
        char32_t cp = ((b0 & 0x1Fu) << 6) | (static_cast<std::uint8_t>(sv[idx + 1]) & 0x3Fu);
        idx += 2;
        return cp;
    }
    if ((b0 & 0xF0) == 0xE0 && idx + 2 < sv.size()) {
        char32_t cp = ((b0 & 0x0Fu) << 12) |
                      ((static_cast<std::uint8_t>(sv[idx + 1]) & 0x3Fu) << 6) |
                      (static_cast<std::uint8_t>(sv[idx + 2]) & 0x3Fu);
        idx += 3;
        return cp;
    }
    if ((b0 & 0xF8) == 0xF0 && idx + 3 < sv.size()) {
        char32_t cp = ((b0 & 0x07u) << 18) |
                      ((static_cast<std::uint8_t>(sv[idx + 1]) & 0x3Fu) << 12) |
                      ((static_cast<std::uint8_t>(sv[idx + 2]) & 0x3Fu) << 6) |
                      (static_cast<std::uint8_t>(sv[idx + 3]) & 0x3Fu);
        idx += 4;
        return cp;
    }
    ++idx;
    return U'\uFFFD';
}

[[nodiscard]] constexpr bool is_cjk_cp(char32_t cp) noexcept {
    return (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0x3040 && cp <= 0x30FF) ||
           (cp >= 0xAC00 && cp <= 0xD7AF) ||
           (cp >= 0x20000 && cp <= 0x2EBEF);
}

[[nodiscard]] constexpr bool is_word_cp(char32_t cp) noexcept {
    if (cp < 0x80) {
        return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9');
    }
    if (is_cjk_cp(cp)) return false;
    // General Latin/Greek/Cyrillic letters
    return (cp >= 0x00C0 && cp <= 0x024F) || (cp >= 0x0370 && cp <= 0x052F);
}

struct AnalyzerTables {
    std::unordered_map<char32_t, std::u32string> case_fold;
    std::unordered_map<char32_t, char32_t> tc_to_sc;
    std::unordered_set<std::string> stopwords;

    static const AnalyzerTables& instance() {
        static const AnalyzerTables tbl = build();
        return tbl;
    }

    static AnalyzerTables build() {
        AnalyzerTables t;
        // Parse Unicode 17 CaseFolding.txt ("XXXX; [CF]; YYYY...; # ...")
        std::string_view cf = resources::unicode17_case_folding_txt();
        std::size_t pos = 0;
        while (pos < cf.size()) {
            std::size_t nl = cf.find('\n', pos);
            std::string_view line = (nl == std::string_view::npos) ? cf.substr(pos) : cf.substr(pos, nl - pos);
            pos = (nl == std::string_view::npos) ? cf.size() : nl + 1;
            if (line.empty() || line[0] == '#') continue;
            auto s1 = line.find(';');
            if (s1 == std::string_view::npos) continue;
            auto s2 = line.find(';', s1 + 1);
            if (s2 == std::string_view::npos) continue;
            auto s3 = line.find(';', s2 + 1);
            if (s3 == std::string_view::npos) continue;

            std::string_view status = line.substr(s1 + 1, s2 - s1 - 1);
            while (!status.empty() && status.front() == ' ') status.remove_prefix(1);
            while (!status.empty() && status.back() == ' ') status.remove_suffix(1);
            if (status != "C" && status != "F") continue;

            std::uint32_t src_cp = 0;
            std::string_view src_hex = line.substr(0, s1);
            std::from_chars(src_hex.data(), src_hex.data() + src_hex.size(), src_cp, 16);

            std::string_view dst_part = line.substr(s2 + 1, s3 - s2 - 1);
            std::u32string mapped;
            std::size_t dp = 0;
            while (dp < dst_part.size()) {
                while (dp < dst_part.size() && dst_part[dp] == ' ') ++dp;
                if (dp >= dst_part.size()) break;
                std::size_t sp = dst_part.find(' ', dp);
                std::string_view h = (sp == std::string_view::npos) ? dst_part.substr(dp) : dst_part.substr(dp, sp - dp);
                std::uint32_t dcp = 0;
                std::from_chars(h.data(), h.data() + h.size(), dcp, 16);
                if (dcp > 0) mapped.push_back(static_cast<char32_t>(dcp));
                dp = (sp == std::string_view::npos) ? dst_part.size() : sp + 1;
            }
            if (src_cp > 0 && !mapped.empty()) {
                t.case_fold.emplace(static_cast<char32_t>(src_cp), std::move(mapped));
            }
        }

        // Parse search-sc-tc-map.json
        if (auto sc_json = json::parse(resources::search_sc_tc_map_json())) {
            if (sc_json->is_object()) {
                auto map_pair = [&](std::string_view k, std::string_view v) {
                    std::size_t ki = 0, vi = 0;
                    char32_t kcp = next_utf8_cp(k, ki);
                    char32_t vcp = next_utf8_cp(v, vi);
                    if (kcp > 0 && vcp > 0 && ki == k.size() && vi == v.size()) {
                        t.tc_to_sc[kcp] = vcp;
                    }
                };
                for (const auto& [k, val] : sc_json->as_object()) {
                    if (val.is_string()) {
                        map_pair(k, val.as_str());
                    } else if (val.is_object()) {
                        for (const auto& [ik, iv] : val.as_object()) {
                            if (iv.is_string()) map_pair(ik, iv.as_str());
                        }
                    }
                }
            }
        }

        t.stopwords = {"the", "and", "for", "with", "that", "this", "from", "are", "was", "were", "的", "了", "和", "是", "在"};
        return t;
    }

    void fold_append(char32_t cp, std::u32string& out) const {
        // Fullwidth ASCII normalization (FF01..FF5E -> 0021..007E)
        if (cp >= 0xFF01 && cp <= 0xFF5E) cp = cp - 0xFF01 + 0x0021;
        else if (cp == 0x3000) cp = U' ';

        if (cp < 0x80) {
            if (cp >= U'A' && cp <= U'Z') cp = cp - U'A' + U'a';
            out.push_back(cp);
            return;
        }
        if (auto it = case_fold.find(cp); it != case_fold.end()) {
            for (char32_t fc : it->second) {
                if (auto tc = tc_to_sc.find(fc); tc != tc_to_sc.end()) out.push_back(tc->second);
                else out.push_back(fc);
            }
            return;
        }
        if (auto tc = tc_to_sc.find(cp); tc != tc_to_sc.end()) {
            out.push_back(tc->second);
            return;
        }
        out.push_back(cp);
    }
};

struct TokenSpan {
    std::string term;
    std::uint32_t hash32 = 0;
    int position = 0;
    int width = 1;
    std::size_t byte_start = 0;
    std::size_t byte_end = 0;
    bool is_stopword = false;
};

[[nodiscard]] std::vector<TokenSpan> tokenize_text(std::string_view text, bool is_query, int& io_pos) {
    const auto& tables = AnalyzerTables::instance();
    struct MappedChar {
        char32_t cp;
        std::size_t byte_start;
        std::size_t byte_end;
    };
    std::vector<MappedChar> chars;
    chars.reserve(text.size());

    std::size_t idx = 0;
    std::u32string folded_buf;
    while (idx < text.size()) {
        std::size_t start_b = idx;
        char32_t raw_cp = next_utf8_cp(text, idx);
        std::size_t end_b = idx;
        folded_buf.clear();
        tables.fold_append(raw_cp, folded_buf);
        for (char32_t fcp : folded_buf) {
            chars.push_back({fcp, start_b, end_b});
        }
    }

    std::vector<TokenSpan> tokens;
    std::size_t i = 0;
    while (i < chars.size() && tokens.size() < 32768) {
        char32_t c = chars[i].cp;
        if (is_word_cp(c)) {
            std::size_t run_start = i;
            std::string word;
            while (i < chars.size() && is_word_cp(chars[i].cp) && word.size() < 128) {
                append_utf8_cp(word, chars[i].cp);
                ++i;
            }
            if (!word.empty()) {
                TokenSpan ts;
                ts.hash32 = hash_term(word);
                ts.position = io_pos++;
                ts.width = static_cast<int>(i - run_start);
                ts.byte_start = chars[run_start].byte_start;
                ts.byte_end = chars[i - 1].byte_end;
                ts.is_stopword = tables.stopwords.contains(word);
                ts.term = std::move(word);
                tokens.push_back(std::move(ts));
            }
        } else if (is_cjk_cp(c)) {
            std::size_t run_start = i;
            while (i < chars.size() && is_cjk_cp(chars[i].cp)) ++i;
            const std::size_t run_len = i - run_start;
            if (run_len == 1) {
                std::string uni;
                append_utf8_cp(uni, chars[run_start].cp);
                TokenSpan ts;
                ts.hash32 = hash_term(uni);
                ts.position = io_pos++;
                ts.width = 1;
                ts.byte_start = chars[run_start].byte_start;
                ts.byte_end = chars[run_start].byte_end;
                ts.is_stopword = tables.stopwords.contains(uni);
                ts.term = std::move(uni);
                tokens.push_back(std::move(ts));
            } else {
                for (std::size_t k = 0; k < run_len; ++k) {
                    if (!is_query) {
                        // Index mode: emit both CJK unigrams and overlapping bigrams for exact recall
                        std::string uni;
                        append_utf8_cp(uni, chars[run_start + k].cp);
                        TokenSpan u_ts;
                        u_ts.hash32 = hash_term(uni);
                        u_ts.position = io_pos + static_cast<int>(k);
                        u_ts.width = 1;
                        u_ts.byte_start = chars[run_start + k].byte_start;
                        u_ts.byte_end = chars[run_start + k].byte_end;
                        u_ts.is_stopword = tables.stopwords.contains(uni);
                        u_ts.term = std::move(uni);
                        tokens.push_back(std::move(u_ts));
                    }
                    if (k + 1 < run_len) {
                        std::string bi;
                        append_utf8_cp(bi, chars[run_start + k].cp);
                        append_utf8_cp(bi, chars[run_start + k + 1].cp);
                        TokenSpan b_ts;
                        b_ts.hash32 = hash_term(bi);
                        b_ts.position = io_pos + static_cast<int>(k);
                        b_ts.width = 2;
                        b_ts.byte_start = chars[run_start + k].byte_start;
                        b_ts.byte_end = chars[run_start + k + 1].byte_end;
                        b_ts.term = std::move(bi);
                        tokens.push_back(std::move(b_ts));
                    }
                }
                io_pos += static_cast<int>(run_len);
            }
        } else {
            ++i;
        }
    }
    return tokens;
}

void write_varint(std::vector<std::uint8_t>& out, std::uint32_t v) {
    while (v >= 128u) {
        out.push_back(static_cast<std::uint8_t>(v | 128u));
        v >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(v));
}

[[nodiscard]] constexpr std::uint8_t quantize_tf(int v) noexcept {
    if (v <= 10) return static_cast<std::uint8_t>(v);
    if (v <= 12) return 11;
    if (v <= 15) return 12;
    if (v <= 20) return 13;
    if (v <= 30) return 14;
    if (v <= 50) return 15;
    if (v <= 100) return 16;
    return 17;
}

[[nodiscard]] constexpr std::size_t align8(std::size_t v) noexcept {
    return (v + 7uz) & ~7uz;
}

struct CorpusPosition {
    int offset = 0;
    std::uint8_t field = 0; // 1=Title, 4=Body
    int width = 1;
    bool operator==(const CorpusPosition&) const noexcept = default;
    auto operator<=>(const CorpusPosition&) const noexcept = default;
};

struct CorpusFreq {
    int title_tf = 0;
    int meta_tf = 0;
    int body_tf = 0;
    std::vector<CorpusPosition> positions;
};

struct IndexedCorpusDoc {
    const PublishedArticleRecord* article = nullptr;
    std::unordered_map<std::uint32_t, CorpusFreq> terms;
    int doc_length = 1;
    std::size_t estimated_bytes = 0;
};

[[nodiscard]] IndexedCorpusDoc build_corpus_doc(const PublishedArticleRecord& a, const markdown::ExtractedSearchDocument& ext) {
    IndexedCorpusDoc doc;
    doc.article = &a;

    int total_len = 0;
    int max_pos_end = 0;
    std::size_t pos_count = 0;

    auto ingest = [&](std::string_view text, std::uint8_t wire_field, int& pos_cursor) {
        auto toks = tokenize_text(text, false, pos_cursor);
        total_len += pos_cursor;
        for (const auto& tk : toks) {
            auto& f = doc.terms[tk.hash32];
            if (wire_field == 1) ++f.title_tf;
            else if (wire_field == 4) ++f.body_tf;
            else ++f.meta_tf;

            if (!tk.is_stopword && (wire_field == 1 || wire_field == 4) && f.positions.size() < 256) {
                f.positions.push_back(CorpusPosition{tk.position, wire_field, tk.width});
                max_pos_end = std::max(max_pos_end, tk.position + tk.width);
                ++pos_count;
            }
        }
    };

    int p_title = 0, p_sum = 0, p_cat = 0, p_body = 0;
    ingest(a.title, 1, p_title);
    ingest(a.summary, 0, p_sum);
    if (a.category_id > 0) ingest(a.category_name, 0, p_cat);
    for (const auto& t : a.tags) {
        int p_tag = 0;
        ingest(t.name, 0, p_tag);
    }
    ingest(ext.body_text, 4, p_body);

    doc.doc_length = std::max(1, std::max(total_len, max_pos_end));
    std::size_t text_bytes = a.title.size() + a.summary.size() +
                             (a.category_id > 0 ? 16 + a.category_name.size() : 0);
    for (const auto& t : a.tags) text_bytes += 18 + t.name.size();
    doc.estimated_bytes = wire::layouts::SearchDocumentRecordSize + text_bytes +
                          doc.terms.size() * 40 + pos_count * 7;
    return doc;
}

// Encodes one FSPK v4 / FHS2 v4 shard package (1:1 with LocalSearchCorpus.Package)
[[nodiscard]] std::vector<std::uint8_t> encode_fspk_v4_shard(std::span<const IndexedCorpusDoc> docs) {
    using namespace wire;
    struct PostingItem {
        std::int32_t article_id;
        const CorpusFreq* tf;
    };
    std::map<std::uint32_t, std::vector<PostingItem>> inverted;
    for (const auto& d : docs) {
        for (const auto& [h, freq] : d.terms) {
            inverted[h].push_back(PostingItem{d.article->id, &freq});
        }
    }

    struct TermRow {
        std::uint32_t hash;
        float idf;
        std::int32_t offset;
        std::int32_t length;
        bool has_positions;
    };
    std::vector<TermRow> term_rows;
    term_rows.reserve(inverted.size());
    std::vector<std::uint8_t> posting_bytes;
    posting_bytes.reserve(inverted.size() * 16);

    for (auto& [hash, plist] : inverted) {
        auto start = static_cast<std::int32_t>(posting_bytes.size());
        write_varint(posting_bytes, static_cast<std::uint32_t>(plist.size()));
        std::int32_t prev_id = 0;
        bool has_pos = false;
        for (const auto& p : plist) {
            write_varint(posting_bytes, static_cast<std::uint32_t>(p.article_id - prev_id));
            prev_id = p.article_id;
            posting_bytes.push_back(quantize_tf(p.tf->title_tf));
            posting_bytes.push_back(quantize_tf(p.tf->meta_tf));
            posting_bytes.push_back(quantize_tf(p.tf->body_tf));
            if (p.tf->positions.empty()) {
                write_varint(posting_bytes, 0);
            } else {
                has_pos = true;
                auto sorted_pos = p.tf->positions;
                std::sort(sorted_pos.begin(), sorted_pos.end());
                sorted_pos.erase(std::unique(sorted_pos.begin(), sorted_pos.end()), sorted_pos.end());
                write_varint(posting_bytes, static_cast<std::uint32_t>(sorted_pos.size()));
                int prior_off = 0;
                for (const auto& cp : sorted_pos) {
                    write_varint(posting_bytes, static_cast<std::uint32_t>(cp.offset - prior_off));
                    write_varint(posting_bytes, static_cast<std::uint32_t>(cp.width));
                    write_varint(posting_bytes, static_cast<std::uint32_t>(cp.field));
                    prior_off = cp.offset;
                }
            }
        }
        float idf = static_cast<float>(std::log(1.0 + (static_cast<double>(docs.size()) - static_cast<double>(plist.size()) + 0.5) /
                                                      (static_cast<double>(plist.size()) + 0.5)));
        term_rows.push_back(TermRow{
            hash, idf, start, static_cast<std::int32_t>(posting_bytes.size()) - start, has_pos
        });
    }

    std::vector<std::uint8_t> strings_blob;
    auto append_str = [&](std::string_view sv) -> std::pair<std::int32_t, std::uint16_t> {
        if (sv.empty()) return {0, 0};
        auto off = static_cast<std::int32_t>(strings_blob.size());
        const auto* ptr = reinterpret_cast<const std::uint8_t*>(sv.data());
        strings_blob.insert(strings_blob.end(), ptr, ptr + sv.size());
        return {off, static_cast<std::uint16_t>(sv.size())};
    };

    std::map<std::int32_t, std::string_view> cat_map;
    std::map<std::int32_t, std::string_view> tag_map;
    for (const auto& d : docs) {
        if (d.article->category_id > 0) cat_map.emplace(d.article->category_id, d.article->category_name);
        for (const auto& t : d.article->tags) tag_map.emplace(t.id, t.name);
    }

    struct DictEntry {
        std::int32_t id;
        std::pair<std::int32_t, std::uint16_t> slice;
    };
    std::vector<DictEntry> categories;
    std::unordered_map<std::int32_t, std::uint16_t> cat_idx;
    for (const auto& [cid, cname] : cat_map) {
        cat_idx[cid] = static_cast<std::uint16_t>(categories.size());
        categories.push_back(DictEntry{cid, append_str(cname)});
    }

    std::vector<DictEntry> tags;
    std::unordered_map<std::int32_t, std::uint16_t> tag_idx;
    for (const auto& [tid, tname] : tag_map) {
        tag_idx[tid] = static_cast<std::uint16_t>(tags.size());
        tags.push_back(DictEntry{tid, append_str(tname)});
    }

    struct DocSlices {
        std::pair<std::int32_t, std::uint16_t> title;
        std::pair<std::int32_t, std::uint16_t> summary;
    };
    std::vector<DocSlices> doc_slices(docs.size());
    std::vector<std::uint16_t> tag_refs;
    double sum_doc_len = 0.0;
    for (std::size_t i = 0; i < docs.size(); ++i) {
        const auto& a = *docs[i].article;
        doc_slices[i] = DocSlices{append_str(a.title), append_str(a.summary)};
        for (const auto& t : a.tags) tag_refs.push_back(tag_idx[t.id]);
        sum_doc_len += static_cast<double>(docs[i].doc_length);
    }

    const std::size_t term_start = layouts::SearchShardHeaderSize;
    const std::size_t doc_start = align8(term_start + term_rows.size() * layouts::SearchTermRecordSize);
    const std::size_t cat_start = align8(doc_start + docs.size() * layouts::SearchDocumentRecordSize);
    const std::size_t tag_start = align8(cat_start + categories.size() * layouts::SearchDictionaryRecordSize);
    const std::size_t tag_ref_start = align8(tag_start + tags.size() * layouts::SearchDictionaryRecordSize);
    const std::size_t string_start = align8(tag_ref_start + tag_refs.size() * 2);
    const std::size_t posting_start = align8(string_start + strings_blob.size());
    const std::size_t shard_size = posting_start + posting_bytes.size();

    std::vector<std::uint8_t> pkg(layouts::SearchPackagePayloadOffset + shard_size, 0);
    write_u32_le(pkg.data() + 0, layouts::SearchPackageMagic);
    write_u32_le(pkg.data() + 4, layouts::SearchArtifactVersion);
    write_i32_le(pkg.data() + 8, 1);
    write_i32_le(pkg.data() + layouts::SearchPackageEntryOffset + 8, static_cast<std::int32_t>(layouts::SearchPackagePayloadOffset));
    write_i32_le(pkg.data() + layouts::SearchPackageEntryOffset + 12, static_cast<std::int32_t>(shard_size));

    std::uint8_t* shard = pkg.data() + layouts::SearchPackagePayloadOffset;
    const std::array<std::int32_t, 17> hdr_fields = {
        static_cast<std::int32_t>(layouts::SearchShardMagic),
        static_cast<std::int32_t>(layouts::SearchArtifactVersion),
        0,
        1,
        static_cast<std::int32_t>(term_rows.size()),
        static_cast<std::int32_t>(docs.size()),
        static_cast<std::int32_t>(categories.size()),
        static_cast<std::int32_t>(tags.size()),
        static_cast<std::int32_t>(tag_refs.size()),
        static_cast<std::int32_t>(term_start),
        static_cast<std::int32_t>(doc_start),
        static_cast<std::int32_t>(cat_start),
        static_cast<std::int32_t>(tag_start),
        static_cast<std::int32_t>(tag_ref_start),
        static_cast<std::int32_t>(string_start),
        static_cast<std::int32_t>(posting_start),
        static_cast<std::int32_t>(posting_bytes.size()),
    };
    for (std::size_t i = 0; i < hdr_fields.size(); ++i) {
        write_i32_le(shard + i * 4, hdr_fields[i]);
    }
    float avgdl = docs.empty() ? 1.0f : static_cast<float>(sum_doc_len / static_cast<double>(docs.size()));
    write_u32_le(shard + 68, std::bit_cast<std::uint32_t>(avgdl));

    for (std::size_t i = 0; i < term_rows.size(); ++i) {
        std::uint8_t* r = shard + term_start + i * layouts::SearchTermRecordSize;
        write_u32_le(r + 0, term_rows[i].hash);
        write_u32_le(r + 4, std::bit_cast<std::uint32_t>(term_rows[i].idf));
        write_i32_le(r + 8, term_rows[i].offset);
        write_i32_le(r + 12, term_rows[i].length);
        write_i32_le(r + 16, term_rows[i].has_positions ? 1 : 0);
    }

    std::int32_t tag_off = 0;
    for (std::size_t i = 0; i < docs.size(); ++i) {
        const auto& d = docs[i];
        const auto& a = *d.article;
        std::uint8_t* r = shard + doc_start + i * layouts::SearchDocumentRecordSize;
        write_i32_le(r + 0, a.id);
        write_u16_le(r + 4, a.category_id > 0 ? cat_idx[a.category_id] : static_cast<std::uint16_t>(0xFFFFu));
        write_u16_le(r + 6, static_cast<std::uint16_t>(a.tags.size()));
        write_i32_le(r + 8, tag_off);
        write_i32_le(r + 20, d.doc_length);
        write_i64_le(r + 24, a.published_at_ms);
        write_i32_le(r + 32, doc_slices[i].title.first);
        write_u16_le(r + 36, doc_slices[i].title.second);
        write_i32_le(r + 40, doc_slices[i].summary.first);
        write_u16_le(r + 44, doc_slices[i].summary.second);
        write_i64_le(r + 52, a.revision);
        write_i32_le(r + 60, a.revision_no > 0 ? a.revision_no : static_cast<std::int32_t>(a.revision));
        write_i64_le(r + 64, a.published_generation);
        write_i32_le(r + 72, a.publication_no > 0 ? a.publication_no : 1);
        tag_off += static_cast<std::int32_t>(a.tags.size());
    }

    for (std::size_t i = 0; i < categories.size(); ++i) {
        std::uint8_t* r = shard + cat_start + i * layouts::SearchDictionaryRecordSize;
        write_i32_le(r + 0, categories[i].id);
        write_i32_le(r + 4, categories[i].slice.first);
        write_u16_le(r + 8, categories[i].slice.second);
    }
    for (std::size_t i = 0; i < tags.size(); ++i) {
        std::uint8_t* r = shard + tag_start + i * layouts::SearchDictionaryRecordSize;
        write_i32_le(r + 0, tags[i].id);
        write_i32_le(r + 4, tags[i].slice.first);
        write_u16_le(r + 8, tags[i].slice.second);
    }
    for (std::size_t i = 0; i < tag_refs.size(); ++i) {
        write_u16_le(shard + tag_ref_start + i * 2, tag_refs[i]);
    }
    if (!strings_blob.empty()) std::memcpy(shard + string_start, strings_blob.data(), strings_blob.size());
    if (!posting_bytes.empty()) std::memcpy(shard + posting_start, posting_bytes.data(), posting_bytes.size());
    return pkg;
}

struct ServerPosting {
    std::uint32_t doc_idx = 0;
    float weighted_tf = 0.0f;
};

struct SnippetResult {
    wire::PublicSearchSnippetField field = wire::PublicSearchSnippetField::None;
    std::string snippet;
    std::vector<wire::PublicSearchHighlight> highlights;
};

[[nodiscard]] SnippetResult extract_snippet_and_highlights(
    const PublishedArticleRecord& a,
    std::string_view plain_body,
    const std::unordered_set<std::uint32_t>& query_hashes) {
    auto try_field = [&](std::string_view src, wire::PublicSearchSnippetField fkind) -> std::optional<SnippetResult> {
        if (src.empty()) return std::nullopt;
        int dummy_pos = 0;
        auto toks = tokenize_text(src, false, dummy_pos);
        std::vector<std::pair<std::size_t, std::size_t>> matched_bytes;
        for (const auto& tk : toks) {
            if (query_hashes.contains(tk.hash32) && tk.byte_end > tk.byte_start) {
                matched_bytes.emplace_back(tk.byte_start, tk.byte_end);
            }
        }
        if (matched_bytes.empty()) return std::nullopt;
        std::sort(matched_bytes.begin(), matched_bytes.end());

        // Center snippet window around first match within <= 320 bytes (well under 640 limit)
        std::size_t win_start = matched_bytes[0].first > 80 ? matched_bytes[0].first - 80 : 0;
        while (win_start > 0 && (static_cast<std::uint8_t>(src[win_start]) & 0xC0u) == 0x80u) --win_start;
        std::size_t win_end = std::min(src.size(), win_start + 320);
        while (win_end > win_start && win_end < src.size() && (static_cast<std::uint8_t>(src[win_end]) & 0xC0u) == 0x80u) --win_end;

        std::string_view slice = src.substr(win_start, win_end - win_start);
        // Normalize control newlines/tabs to spaces (1-to-1 ASCII byte replacement preserves UTF-8 & UTF-16 offsets!)
        std::string clean(slice);
        for (char& ch : clean) {
            if (ch == '\r' || ch == '\n' || ch == '\t' || ch == '\0') ch = ' ';
        }

        // Map byte offsets in `clean` to UTF-16 code unit offsets
        std::vector<std::int32_t> byte_to_u16(clean.size() + 1, -1);
        std::size_t bi = 0;
        std::int32_t u16 = 0;
        while (bi < clean.size()) {
            byte_to_u16[bi] = u16;
            auto b = static_cast<std::uint8_t>(clean[bi]);
            if (b < 0x80) { bi += 1; u16 += 1; }
            else if ((b & 0xE0) == 0xC0) { bi += 2; u16 += 1; }
            else if ((b & 0xF0) == 0xE0) { bi += 3; u16 += 1; }
            else { bi += 4; u16 += 2; }
        }
        byte_to_u16[clean.size()] = u16;

        // Merge overlapping byte ranges inside [win_start, win_end]
        std::vector<std::pair<std::size_t, std::size_t>> merged;
        for (auto [ms, me] : matched_bytes) {
            if (ms < win_start || me > win_end) continue;
            std::size_t rs = ms - win_start;
            std::size_t re = me - win_start;
            if (merged.empty() || rs > merged.back().second) {
                merged.emplace_back(rs, re);
            } else {
                merged.back().second = std::max(merged.back().second, re);
            }
        }

        SnippetResult res;
        res.field = fkind;
        res.snippet = std::move(clean);
        for (auto [rs, re] : merged) {
            if (res.highlights.size() >= wire::limits::PublicSearchMaxHighlights) break;
            if (rs < byte_to_u16.size() && re < byte_to_u16.size()) {
                std::int32_t us = byte_to_u16[rs];
                std::int32_t ue = byte_to_u16[re];
                if (us >= 0 && ue > us) {
                    res.highlights.push_back(wire::PublicSearchHighlight{us, ue});
                }
            }
        }
        if (res.highlights.empty()) return std::nullopt;
        return res;
    };

    if (auto r = try_field(a.summary, wire::PublicSearchSnippetField::Summary)) return *r;
    if (auto r = try_field(plain_body, wire::PublicSearchSnippetField::Body)) return *r;
    if (auto r = try_field(a.title, wire::PublicSearchSnippetField::Title)) return *r;
    return SnippetResult{};
}

} // namespace

struct PublicSearchEngine::Impl {
    struct DocMeta {
        PublishedArticleRecord article;
        std::string plain_body;
        float doc_len = 1.0f;
    };

    std::int64_t generation = 1;
    std::vector<DocMeta> docs;
    std::unordered_map<std::int32_t, std::size_t> doc_idx_by_id;
    std::unordered_map<std::uint32_t, std::vector<ServerPosting>> postings;
    float avgdl = 1.0f;

    std::vector<std::vector<std::uint8_t>> local_pages;
    std::string local_etag;

    std::vector<std::vector<std::uint8_t>> wide_pages;
    std::vector<std::string> wide_page_sha256;
    std::vector<std::uint8_t> wide_manifest_aeds;
    std::string wide_manifest_digest_hex;
};

PublicSearchEngine::PublicSearchEngine() : impl_(std::make_unique<Impl>()) {}
PublicSearchEngine::~PublicSearchEngine() = default;
PublicSearchEngine::PublicSearchEngine(PublicSearchEngine&&) noexcept = default;
PublicSearchEngine& PublicSearchEngine::operator=(PublicSearchEngine&&) noexcept = default;

void PublicSearchEngine::build(
    std::int64_t generation,
    std::span<const PublishedArticleRecord> articles,
    bool build_local_corpus,
    bool build_wide_corpus) {
    auto next = std::make_unique<Impl>();
    next->generation = generation;
    next->docs.reserve(articles.size());

    double total_len = 0.0;
    for (std::size_t idx = 0; idx < articles.size(); ++idx) {
        const auto& a = articles[idx];
        auto ext = markdown::extract_for_search(a.body_markdown);

        std::unordered_map<std::uint32_t, float> doc_weights;
        int total_toks = 0;
        auto add_weighted = [&](std::string_view s, float weight) {
            if (s.empty()) return;
            int pos = 0;
            auto tks = tokenize_text(s, false, pos);
            total_toks += pos;
            for (const auto& tk : tks) {
                if (!tk.is_stopword) doc_weights[tk.hash32] += weight;
            }
        };

        add_weighted(a.title, 4.5f);
        add_weighted(a.summary, 2.2f);
        if (a.category_id > 0) add_weighted(a.category_name, 3.0f);
        for (const auto& t : a.tags) add_weighted(t.name, 3.0f);
        for (const auto& h : ext.headings) add_weighted(h, 2.5f);
        for (const auto& c : ext.code_blocks) add_weighted(c, 1.4f);
        add_weighted(ext.body_text, 1.0f);

        float dlen = static_cast<float>(std::max(1, total_toks));
        total_len += dlen;
        for (const auto& [h, w] : doc_weights) {
            next->postings[h].push_back(ServerPosting{static_cast<std::uint32_t>(idx), w});
        }

        next->doc_idx_by_id[a.id] = idx;
        next->docs.push_back(Impl::DocMeta{a, std::move(ext.body_text), dlen});
    }
    next->avgdl = next->docs.empty() ? 1.0f : static_cast<float>(total_len / static_cast<double>(next->docs.size()));

    if (build_local_corpus || build_wide_corpus) {
        // Sort articles ascending by ID for FSPK v4 / WideSearchCorpusWire
        std::vector<const Impl::DocMeta*> asc;
        asc.reserve(next->docs.size());
        for (const auto& dm : next->docs) asc.push_back(&dm);
        std::sort(asc.begin(), asc.end(), [](const Impl::DocMeta* x, const Impl::DocMeta* y) {
            return x->article.id < y->article.id;
        });

        std::vector<IndexedCorpusDoc> corpus_docs;
        corpus_docs.reserve(asc.size());
        for (const auto* dm : asc) {
            markdown::ExtractedSearchDocument ext_min{dm->plain_body, {}, {}};
            corpus_docs.push_back(build_corpus_doc(dm->article, ext_min));
        }

        // Paginate into <= 200 docs and <= SearchCorpusPageBytes - 512 per FSPK v4 page
        std::vector<std::vector<std::uint8_t>> built_pages;
        struct PageMeta {
            std::int32_t number;
            std::int32_t doc_count;
            std::int32_t first_id;
            std::int32_t last_id;
            std::int64_t offset;
            std::int32_t length;
            std::array<std::uint8_t, 32> sha;
            std::string sha_hex;
        };
        std::vector<PageMeta> page_metas;
        std::int64_t running_offset = 0;

        auto emit_page = [&](std::span<const IndexedCorpusDoc> slice) {
            auto bytes = encode_fspk_v4_shard(slice);
            auto digest = crypto::Sha256::hash(bytes);
            std::string hex = to_lower_hex(digest);
            PageMeta pm{
                static_cast<std::int32_t>(built_pages.size() + 1),
                static_cast<std::int32_t>(slice.size()),
                slice.empty() ? 0 : slice.front().article->id,
                slice.empty() ? 0 : slice.back().article->id,
                running_offset,
                static_cast<std::int32_t>(bytes.size()),
                digest,
                hex,
            };
            running_offset += static_cast<std::int64_t>(bytes.size());
            built_pages.push_back(std::move(bytes));
            page_metas.push_back(std::move(pm));
        };

        if (corpus_docs.empty()) {
            emit_page({});
        } else {
            std::size_t start = 0;
            std::size_t projected = 0;
            for (std::size_t i = 0; i < corpus_docs.size(); ++i) {
                std::size_t count_in_page = i - start;
                if (count_in_page > 0 &&
                    (count_in_page >= wire::limits::SearchIndexPageSize ||
                     projected + corpus_docs[i].estimated_bytes > wire::limits::SearchCorpusPageBytes - 512)) {
                    emit_page(std::span<const IndexedCorpusDoc>(corpus_docs.data() + start, count_in_page));
                    start = i;
                    projected = 0;
                }
                projected += corpus_docs[i].estimated_bytes;
            }
            if (start < corpus_docs.size()) {
                emit_page(std::span<const IndexedCorpusDoc>(corpus_docs.data() + start, corpus_docs.size() - start));
            }
        }

        if (build_local_corpus && built_pages.size() <= wire::limits::SearchCorpusMaxPages &&
            static_cast<std::uint64_t>(running_offset) <= wire::limits::SearchCorpusTotalBytes) {
            crypto::Sha256 all_sha;
            for (const auto& pg : built_pages) all_sha.update(pg);
            next->local_etag = std::format("\"{}\"", to_lower_hex(all_sha.finalize()));
            next->local_pages = built_pages;
        }

        if (build_wide_corpus && built_pages.size() <= wire::limits::SearchWideCorpusMaxPages &&
            static_cast<std::uint64_t>(running_offset) <= wire::limits::SearchWideCorpusTotalBytes) {
            using namespace wire;
            std::vector<std::uint8_t> payload(
                layouts::SearchWideManifestHeaderSize + page_metas.size() * layouts::SearchWideManifestPageRecordSize, 0);
            std::uint8_t* entries = payload.data() + layouts::SearchWideManifestHeaderSize;
            for (std::size_t i = 0; i < page_metas.size(); ++i) {
                const auto& pm = page_metas[i];
                std::uint8_t* ent = entries + i * layouts::SearchWideManifestPageRecordSize;
                write_i32_le(ent + 0, pm.number);
                write_i32_le(ent + 4, pm.doc_count);
                write_i32_le(ent + 8, pm.first_id);
                write_i32_le(ent + 12, pm.last_id);
                write_i64_le(ent + 16, pm.offset);
                write_i32_le(ent + 24, pm.length);
                std::memcpy(ent + 28, pm.sha.data(), 32);
            }

            std::uint8_t totals[16];
            write_i32_le(totals + 0, static_cast<std::int32_t>(corpus_docs.size()));
            write_i32_le(totals + 4, static_cast<std::int32_t>(page_metas.size()));
            write_i64_le(totals + 8, running_offset);

            crypto::Sha256 msha;
            static constexpr std::string_view kManifestPrefix = "public-search-fspk-manifest-v1\0";
            msha.update(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(kManifestPrefix.data()), kManifestPrefix.size()));
            msha.update(totals);
            msha.update(std::span<const std::uint8_t>(entries, page_metas.size() * layouts::SearchWideManifestPageRecordSize));
            auto mdigest = msha.finalize();

            write_i32_le(payload.data() + 0, static_cast<std::int32_t>(layouts::SearchWideManifestVersion));
            write_i64_le(payload.data() + 4, generation);
            std::memcpy(payload.data() + 12, totals, 16);
            std::memcpy(payload.data() + 28, mdigest.data(), 32);

            next->wide_manifest_aeds = Aeds::encode(FrameType::PublicSearchWideManifest, payload);
            next->wide_manifest_digest_hex = to_lower_hex(mdigest);
            next->wide_pages = std::move(built_pages);
            for (auto& pm : page_metas) next->wide_page_sha256.push_back(std::move(pm.sha_hex));
        }
    }

    impl_ = std::move(next);
}

std::vector<SearchHit> PublicSearchEngine::search(
    std::string_view query_text,
    std::optional<std::int32_t> category_id,
    std::optional<std::int32_t> tag_id,
    std::size_t limit) const {
    std::vector<SearchHit> results;
    if (!impl_ || impl_->docs.empty()) return results;

    int qpos = 0;
    auto raw_qtokens = tokenize_text(query_text, true, qpos);
    std::vector<std::uint32_t> unique_hashes;
    std::unordered_set<std::uint32_t> qhash_set;
    for (const auto& tk : raw_qtokens) {
        if (!tk.is_stopword && qhash_set.insert(tk.hash32).second) {
            unique_hashes.push_back(tk.hash32);
        }
    }
    if (unique_hashes.empty()) {
        for (const auto& tk : raw_qtokens) {
            if (qhash_set.insert(tk.hash32).second) unique_hashes.push_back(tk.hash32);
        }
    }
    if (unique_hashes.empty()) return results;

    const std::size_t N = impl_->docs.size();
    std::vector<double> doc_scores(N, 0.0);
    std::vector<std::uint32_t> doc_matched_terms(N, 0);

    constexpr double k1 = 1.2;
    constexpr double b = 0.75;

    for (std::uint32_t h : unique_hashes) {
        auto it = impl_->postings.find(h);
        if (it == impl_->postings.end()) continue;
        const auto& plist = it->second;
        double df = static_cast<double>(plist.size());
        double idf = std::log(1.0 + (static_cast<double>(N) - df + 0.5) / (df + 0.5));
        for (const auto& sp : plist) {
            double tf = static_cast<double>(sp.weighted_tf);
            double dl = static_cast<double>(impl_->docs[sp.doc_idx].doc_len);
            double norm = k1 * (1.0 - b + b * (dl / static_cast<double>(impl_->avgdl)));
            double term_score = idf * ((tf * (k1 + 1.0)) / (tf + norm));
            doc_scores[sp.doc_idx] += term_score;
            doc_matched_terms[sp.doc_idx] += 1;
        }
    }

    struct Candidate {
        std::size_t doc_idx;
        double score;
        wire::PublicSearchMatchTier tier;
    };
    std::vector<Candidate> cands;
    const auto required_primary = static_cast<std::uint32_t>(unique_hashes.size());

    for (std::size_t i = 0; i < N; ++i) {
        if (doc_matched_terms[i] == 0) continue;
        const auto& a = impl_->docs[i].article;
        if (category_id.has_value() && a.category_id != *category_id) continue;
        if (tag_id.has_value()) {
            bool has_tag = false;
            for (const auto& t : a.tags) {
                if (t.id == *tag_id) { has_tag = true; break; }
            }
            if (!has_tag) continue;
        }
        auto tier = (doc_matched_terms[i] >= required_primary)
                        ? wire::PublicSearchMatchTier::Primary
                        : wire::PublicSearchMatchTier::Relaxed;
        cands.push_back(Candidate{i, doc_scores[i], tier});
    }

    std::sort(cands.begin(), cands.end(), [&](const Candidate& x, const Candidate& y) {
        if (x.tier != y.tier) return static_cast<int>(x.tier) < static_cast<int>(y.tier);
        if (std::abs(x.score - y.score) > 1e-9) return x.score > y.score;
        const auto& ax = impl_->docs[x.doc_idx].article;
        const auto& ay = impl_->docs[y.doc_idx].article;
        if (ax.published_at_ms != ay.published_at_ms) return ax.published_at_ms > ay.published_at_ms;
        return ax.id > ay.id;
    });

    const std::size_t take_n = std::min(cands.size(), limit);
    results.reserve(take_n);
    for (std::size_t i = 0; i < take_n; ++i) {
        const auto& dm = impl_->docs[cands[i].doc_idx];
        auto snip = extract_snippet_and_highlights(dm.article, dm.plain_body, qhash_set);
        results.push_back(SearchHit{
            dm.article.id,
            cands[i].score,
            cands[i].tier,
            snip.field,
            std::move(snip.snippet),
            std::move(snip.highlights),
        });
    }
    return results;
}

std::vector<std::uint8_t> PublicSearchEngine::encode_legacy_fas4_frame(
    std::int64_t /*generation*/,
    std::span<const SearchHit> hits,
    std::span<const PublishedArticleRecord> all_articles) const {
    using namespace wire;
    std::unordered_map<std::int32_t, const PublishedArticleRecord*> by_id;
    by_id.reserve(all_articles.size());
    for (const auto& a : all_articles) by_id[a.id] = &a;

    std::vector<const PublishedArticleRecord*> matched;
    matched.reserve(hits.size());
    std::size_t var_bytes = 0;
    for (const auto& h : hits) {
        auto it = by_id.find(h.article_id);
        if (it == by_id.end()) continue;
        const auto* a = it->second;
        matched.push_back(a);
        var_bytes += a->summary.size() + a->tags.size() * layouts::ArticleSearchTagPodSize;
    }

    constexpr std::size_t kItemFixed = layouts::ArticleSearchItemPodSize + 8 + layouts::ArticlePublicationCoordinateBytes;
    const std::size_t total_len = 12 + matched.size() * kItemFixed + var_bytes;
    if (total_len > limits::MaxPayloadBytes) throw ProtocolError("FAS4 search payload exceeds byte limit");

    std::vector<std::uint8_t> bytes(total_len, 0);
    write_u32_le(bytes.data() + 0, layouts::ArticleSearchV4Magic);
    write_u32_le(bytes.data() + 4, layouts::ArticleSearchV4Version);
    write_i32_le(bytes.data() + 8, static_cast<std::int32_t>(matched.size()));

    auto copy_utf8_trunc = [](std::uint8_t* dst, std::size_t cap, std::string_view src) {
        std::size_t len = std::min(cap, src.size());
        while (len < src.size() && len > 0 && (static_cast<std::uint8_t>(src[len]) & 0xC0u) == 0x80u) --len;
        if (len > 0) std::memcpy(dst, src.data(), len);
    };

    std::size_t off = 12;
    for (const auto* a : matched) {
        std::uint8_t* rec = bytes.data() + off;
        write_i32_le(rec + layouts::ArticleIdOffset, a->id);
        write_i32_le(rec + layouts::ArticleViewsOffset, a->views);
        write_i64_le(rec + layouts::ArticleCreatedAtOffset, a->created_at_ms);
        write_i32_le(rec + layouts::ArticleCategoryIdOffset, a->category_id);
        copy_utf8_trunc(rec + layouts::ArticleSearchTitleOffset, layouts::ArticleSearchTitleBytes, a->title);
        if (a->category_id > 0) {
            copy_utf8_trunc(rec + layouts::ArticleSearchCategoryOffset, layouts::ArticleSearchCategoryBytes, a->category_name);
        }
        write_i32_le(rec + layouts::ArticleSearchSummaryOffset, 0);
        write_i32_le(rec + layouts::ArticleSearchSummaryOffset + 4, static_cast<std::int32_t>(a->summary.size()));
        rec[layouts::ArticleSearchDeletedOffset + 1] = 1;
        off += layouts::ArticleSearchItemPodSize;

        write_i32_le(bytes.data() + off, static_cast<std::int32_t>(a->tags.size()));
        off += 4;
        for (const auto& t : a->tags) {
            std::uint8_t* trec = bytes.data() + off;
            write_i32_le(trec + 0, t.id);
            copy_utf8_trunc(trec + 4, layouts::ArticleSearchTagPodSize - 4, t.name);
            off += layouts::ArticleSearchTagPodSize;
        }

        write_i32_le(bytes.data() + off, static_cast<std::int32_t>(a->summary.size()));
        off += 4;
        if (!a->summary.empty()) {
            std::memcpy(bytes.data() + off, a->summary.data(), a->summary.size());
            off += a->summary.size();
        }

        std::uint8_t* coord = bytes.data() + off;
        write_i64_le(coord + 0, a->revision);
        write_i32_le(coord + 8, a->revision_no > 0 ? a->revision_no : static_cast<std::int32_t>(a->revision));
        write_i64_le(coord + 12, a->published_generation);
        write_i32_le(coord + 20, a->publication_no > 0 ? a->publication_no : 1);
        off += layouts::ArticlePublicationCoordinateBytes;
    }

    return Aeds::encode(FrameType::ArticleSearch, bytes);
}

std::vector<std::uint8_t> PublicSearchEngine::encode_public_search_v2_frame(
    std::int64_t generation,
    std::int32_t total_matches,
    std::span<const SearchHit> page_hits,
    std::span<const PublishedArticleRecord> all_articles,
    std::string_view next_cursor) const {
    using namespace wire;
    std::unordered_map<std::int32_t, const PublishedArticleRecord*> by_id;
    by_id.reserve(all_articles.size());
    for (const auto& a : all_articles) by_id[a.id] = &a;

    PublicSearchResult rec{};
    rec.generation = generation;
    rec.profile_version = static_cast<std::int32_t>(limits::SearchFas4Profile);
    rec.analyzer_version = static_cast<std::int32_t>(limits::SearchAnalyzerVersion);
    rec.total_count = total_matches;
    rec.total_relation = PublicSearchTotalRelation::Exact;
    rec.has_more = !next_cursor.empty();
    rec.next_cursor = std::string(next_cursor);

    std::int32_t prim = 0;
    std::int32_t relx = 0;
    for (const auto& h : page_hits) {
        auto it = by_id.find(h.article_id);
        if (it == by_id.end()) continue;
        const auto& a = *it->second;
        if (h.match_tier == PublicSearchMatchTier::Primary) ++prim;
        else ++relx;

        PublicSearchHit wh{};
        wh.id = a.id;
        wh.revision = a.revision;
        wh.revision_no = a.revision_no > 0 ? a.revision_no : static_cast<std::int32_t>(a.revision);
        wh.publication = a.published_generation;
        wh.publication_no = a.publication_no > 0 ? a.publication_no : 1;
        wh.published_at_unix_ms = a.published_at_ms;
        wh.created_at_unix_ms = a.created_at_ms;
        wh.views = a.views;
        wh.category_id = a.category_id;
        wh.category_name = (a.category_id > 0) ? a.category_name : std::string{};
        for (const auto& t : a.tags) {
            wh.tags.push_back(PublicSearchTag{t.id, t.name});
        }
        wh.title = a.title;
        wh.summary = a.summary;
        wh.match_tier = h.match_tier;
        wh.snippet_field = h.snippet_field;
        wh.snippet = h.snippet;
        wh.highlights = h.highlights;
        rec.items.push_back(std::move(wh));
    }
    // Ensure Exact relation invariant holds across full unpaginated total
    if (total_matches >= prim + relx) {
        rec.primary_count = prim + (total_matches - (prim + relx));
        rec.relaxed_count = relx;
    } else {
        rec.primary_count = total_matches;
        rec.relaxed_count = 0;
    }
    return Aeds::encode_record(rec);
}

std::span<const std::uint8_t> PublicSearchEngine::local_fspk_package() const noexcept {
    if (!impl_ || impl_->local_pages.empty()) return {};
    return impl_->local_pages[0];
}

std::string_view PublicSearchEngine::local_fspk_etag() const noexcept {
    return impl_ ? std::string_view(impl_->local_etag) : std::string_view{};
}

std::size_t PublicSearchEngine::local_fspk_page_count() const noexcept {
    return impl_ ? impl_->local_pages.size() : 0;
}

std::span<const std::uint8_t> PublicSearchEngine::local_fspk_page(std::size_t page_index) const noexcept {
    if (!impl_ || page_index >= impl_->local_pages.size()) return {};
    return impl_->local_pages[page_index];
}

std::span<const std::uint8_t> PublicSearchEngine::wide_manifest_frame() const noexcept {
    if (!impl_) return {};
    return impl_->wide_manifest_aeds;
}

std::string_view PublicSearchEngine::wide_manifest_digest() const noexcept {
    return impl_ ? std::string_view(impl_->wide_manifest_digest_hex) : std::string_view{};
}

std::optional<std::span<const std::uint8_t>> PublicSearchEngine::wide_shard_page(std::size_t page_index) const noexcept {
    if (!impl_ || page_index >= impl_->wide_pages.size()) return std::nullopt;
    return std::span<const std::uint8_t>(impl_->wide_pages[page_index]);
}

std::string_view PublicSearchEngine::wide_shard_page_sha256(std::size_t page_index) const noexcept {
    if (!impl_ || page_index >= impl_->wide_page_sha256.size()) return {};
    return impl_->wide_page_sha256[page_index];
}

} // namespace fsus::contracts
