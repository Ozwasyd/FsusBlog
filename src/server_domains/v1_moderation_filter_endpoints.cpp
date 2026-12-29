module;
#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__x86_64__) && defined(__SSE2__)
#include <immintrin.h>
#endif

module fsus.server.domains;

import std;
import fsus.types;
import fsus.resources;
import fsus.sys;
import fsus.crypto;
import fsus.pqc;
import fsus.keystore;
import fsus.json;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;

namespace fsus::server {

namespace {

// =============================================================================
// 128 KiB BMP Traditional->Simplified Chinese + SIMD ASCII Lowercase Normalizer
// =============================================================================
struct NormStats {
    std::size_t alpha = 0;
    std::size_t upper = 0;
    bool has_repeat_6 = false;
};

struct TcScNormalizer {
    std::array<std::uint16_t, 65536> bmp_map{};
    bool ascii_fast_safe_ = true;

    TcScNormalizer() {
        for (std::uint32_t i = 0; i < 65536; ++i) bmp_map[i] = static_cast<std::uint16_t>(i);
        for (std::uint16_t c = 'A'; c <= 'Z'; ++c) bmp_map[c] = static_cast<std::uint16_t>(c - 'A' + 'a');
        if (auto doc = json::parse(resources::search_sc_tc_map_json()); doc && doc->is_object()) {
            const json::Value* map_v = doc->find("traditionalToSimplified");
            if (!map_v || !map_v->is_object()) map_v = &(*doc);
            for (const auto& [k, v] : map_v->as_object()) {
                auto decode_first = [](std::string_view sv) -> std::uint32_t {
                    if (sv.empty()) return 0;
                    const unsigned char b0 = static_cast<unsigned char>(sv[0]);
                    if (b0 < 0x80) return b0;
                    if ((b0 & 0xE0) == 0xC0 && sv.size() >= 2)
                        return ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(sv[1]) & 0x3Fu);
                    if ((b0 & 0xF0) == 0xE0 && sv.size() >= 3)
                        return ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(sv[1]) & 0x3Fu) << 6) |
                               (static_cast<unsigned char>(sv[2]) & 0x3Fu);
                    return 0;
                };
                const std::uint32_t from = decode_first(k);
                const std::uint32_t to = decode_first(v.as_str());
                if (from > 0 && from < 65536 && to > 0 && to < 65536) {
                    bmp_map[from] = static_cast<std::uint16_t>(to);
                }
            }
        }
        for (std::uint16_t c = 0; c < 128; ++c) {
            const std::uint16_t expected = (c >= 'A' && c <= 'Z') ? static_cast<std::uint16_t>(c + 32) : c;
            if (bmp_map[c] != expected) {
                ascii_fast_safe_ = false;
                break;
            }
        }
    }

    // Single-pass SIMD ASCII fast path computing normalized lowercase UTF-8 + alpha/upper/repeat-6 stats.
    [[nodiscard]] NormStats normalize_with_stats(std::string_view input, std::string& out) const {
        NormStats stats{};
        out.clear();
        const std::size_t n = input.size();
        if (n == 0) return stats;

        const auto* const src = reinterpret_cast<const std::uint8_t*>(input.data());
        std::size_t i = 0;
        std::uint8_t prev_byte = 0;
        std::size_t cur_run = 0;

        auto track_byte = [&](std::uint8_t b) noexcept {
            if (cur_run > 0 && b == prev_byte) {
                ++cur_run;
                if (cur_run >= 6) stats.has_repeat_6 = true;
            } else {
                prev_byte = b;
                cur_run = 1;
            }
        };

        // Fast path: stream pure-ASCII prefix directly into uninitialized output buffer using SIMD.
        if (ascii_fast_safe_) {
            std::size_t ascii_done = 0;
            out.resize_and_overwrite(n, [&](char* raw_dst, std::size_t) noexcept -> std::size_t {
                auto* dst = reinterpret_cast<std::uint8_t*>(raw_dst);
#if defined(__aarch64__) || defined(__ARM_NEON)
                const uint8x16_t vA = vdupq_n_u8(static_cast<std::uint8_t>('A'));
                const uint8x16_t vZ = vdupq_n_u8(static_cast<std::uint8_t>('Z'));
                const uint8x16_t va = vdupq_n_u8(static_cast<std::uint8_t>('a'));
                const uint8x16_t vz = vdupq_n_u8(static_cast<std::uint8_t>('z'));
                const uint8x16_t v20 = vdupq_n_u8(0x20u);
                const uint8x16_t v1 = vdupq_n_u8(1u);
                while (i + 16 <= n) {
                    const uint8x16_t v = vld1q_u8(src + i);
                    if (vmaxvq_u8(v) >= 0x80u) [[unlikely]] break;
                    const uint8x16_t is_up = vandq_u8(vcgeq_u8(v, vA), vcleq_u8(v, vZ));
                    const uint8x16_t lo = vorrq_u8(v, vandq_u8(is_up, v20));
                    const uint8x16_t is_al = vandq_u8(vcgeq_u8(lo, va), vcleq_u8(lo, vz));
                    vst1q_u8(dst + i, lo);
                    stats.upper += static_cast<std::size_t>(vaddvq_u8(vandq_u8(is_up, v1)));
                    stats.alpha += static_cast<std::size_t>(vaddvq_u8(vandq_u8(is_al, v1)));
                    if (!stats.has_repeat_6) {
                        const uint8x16_t prev_v = vextq_u8(vdupq_n_u8(prev_byte), lo, 15);
                        const uint8x16_t eq = vceqq_u8(lo, prev_v);
                        if (vmaxvq_u8(eq) != 0u) {
                            for (std::size_t k = 0; k < 16; ++k) track_byte(dst[i + k]);
                        } else {
                            prev_byte = dst[i + 15];
                            cur_run = 1;
                        }
                    }
                    i += 16;
                }
#elif defined(__x86_64__) && defined(__SSE2__)
                if (n >= 32 && fsus::detail::has_avx2()) {
                    [&]() __attribute__((target("avx2"))) {
                        for (; i + 32 <= n; i += 32) {
                            const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
                            if (_mm256_movemask_epi8(v)) break;
                            const auto upper = _mm256_cmpgt_epi8(v, _mm256_set1_epi8('A' - 1))
                                             & _mm256_cmpgt_epi8(_mm256_set1_epi8('Z' + 1), v);
                            const auto lo = v | (upper & _mm256_set1_epi8(32));
                            const auto alpha = _mm256_cmpgt_epi8(lo, _mm256_set1_epi8('a' - 1))
                                             & _mm256_cmpgt_epi8(_mm256_set1_epi8('z' + 1), lo);
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), lo);
                            stats.upper += std::popcount(static_cast<unsigned>(_mm256_movemask_epi8(upper)));
                            stats.alpha += std::popcount(static_cast<unsigned>(_mm256_movemask_epi8(alpha)));
                            if (stats.has_repeat_6) continue;
                            const auto prior = _mm256_permute2x128_si256(_mm256_set1_epi8(prev_byte), lo, 0x21);
                            const auto shifted = _mm256_alignr_epi8(lo, prior, 15);
                            if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(lo, shifted))) {
                                for (std::size_t k = 0; k < 32; ++k) track_byte(dst[i + k]);
                            } else {
                                prev_byte = dst[i + 31];
                                cur_run = 1;
                            }
                        }
                    }();
                }
                const __m128i vA_off = _mm_set1_epi8(static_cast<char>(-128 - 'A'));
                const __m128i v26 = _mm_set1_epi8(static_cast<char>(-128 + 26));
                const __m128i va_off = _mm_set1_epi8(static_cast<char>(-128 - 'a'));
                const __m128i v20 = _mm_set1_epi8(0x20);
                while (i + 16 <= n) {
                    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
                    if (_mm_movemask_epi8(v) != 0) [[unlikely]] break;
                    const __m128i is_up = _mm_cmplt_epi8(_mm_add_epi8(v, vA_off), v26);
                    const __m128i lo = _mm_or_si128(v, _mm_and_si128(is_up, v20));
                    const __m128i is_al = _mm_cmplt_epi8(_mm_add_epi8(lo, va_off), v26);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), lo);
                    stats.upper += static_cast<std::size_t>(std::popcount(static_cast<unsigned>(_mm_movemask_epi8(is_up))));
                    stats.alpha += static_cast<std::size_t>(std::popcount(static_cast<unsigned>(_mm_movemask_epi8(is_al))));
                    if (!stats.has_repeat_6) {
                        const __m128i shifted = _mm_or_si128(_mm_slli_si128(lo, 1), _mm_cvtsi32_si128(static_cast<int>(prev_byte)));
                        const unsigned eq_mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(lo, shifted)));
                        if (eq_mask != 0u) {
                            for (std::size_t k = 0; k < 16; ++k) track_byte(dst[i + k]);
                        } else {
                            prev_byte = dst[i + 15];
                            cur_run = 1;
                        }
                    }
                    i += 16;
                }
#endif
                while (i < n && src[i] < 0x80u) {
                    std::uint8_t b = src[i];
                    if (static_cast<unsigned>(b - static_cast<std::uint8_t>('A')) <= 25u) {
                        ++stats.upper;
                        ++stats.alpha;
                        b = static_cast<std::uint8_t>(b | 0x20u);
                    } else if (static_cast<unsigned>(b - static_cast<std::uint8_t>('a')) <= 25u) {
                        ++stats.alpha;
                    }
                    dst[i] = b;
                    if (!stats.has_repeat_6) track_byte(b);
                    ++i;
                }
                ascii_done = i;
                return ascii_done;
            });
            if (ascii_done == n) return stats;
        } else {
            out.reserve(n);
        }

        // Mixed / UTF-8 tail: decode BMP codepoints via 128 KiB uint16_t table + fast-handle embedded ASCII.
        auto emit_byte = [&](std::uint8_t b) {
            out.push_back(static_cast<char>(b));
            if (!stats.has_repeat_6) track_byte(b);
        };
        while (i < n) {
            const std::uint8_t b0 = src[i];
            if (b0 < 0x80u) {
                if (static_cast<unsigned>(b0 - static_cast<std::uint8_t>('A')) <= 25u) {
                    ++stats.upper;
                    ++stats.alpha;
                } else if (static_cast<unsigned>(b0 - static_cast<std::uint8_t>('a')) <= 25u) {
                    ++stats.alpha;
                }
                const std::uint16_t cp = bmp_map[b0];
                ++i;
                if (cp < 0x80u) {
                    emit_byte(static_cast<std::uint8_t>(cp));
                } else if (cp < 0x800u) {
                    emit_byte(static_cast<std::uint8_t>(0xC0u | (cp >> 6)));
                    emit_byte(static_cast<std::uint8_t>(0x80u | (cp & 0x3Fu)));
                } else {
                    emit_byte(static_cast<std::uint8_t>(0xE0u | (cp >> 12)));
                    emit_byte(static_cast<std::uint8_t>(0x80u | ((cp >> 6) & 0x3Fu)));
                    emit_byte(static_cast<std::uint8_t>(0x80u | (cp & 0x3Fu)));
                }
                continue;
            }
            std::uint32_t cp = b0;
            std::size_t adv = 1;
            if ((b0 & 0xE0u) == 0xC0u && i + 1 < n) {
                cp = ((b0 & 0x1Fu) << 6) | (src[i + 1] & 0x3Fu);
                adv = 2;
            } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < n) {
                cp = ((b0 & 0x0Fu) << 12) | ((src[i + 1] & 0x3Fu) << 6) | (src[i + 2] & 0x3Fu);
                adv = 3;
            } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < n) {
                for (std::size_t k = 0; k < 4; ++k) emit_byte(src[i + k]);
                i += 4;
                continue;
            }
            i += adv;
            if (cp < 65536u) cp = bmp_map[cp];
            // Strip zero-width & obfuscation punctuation between chars
            if (cp == 0x200Bu || cp == 0x200Cu || cp == 0x200Du || cp == 0xFEFFu) continue;
            if (cp < 0x80u) {
                emit_byte(static_cast<std::uint8_t>(cp));
            } else if (cp < 0x800u) {
                emit_byte(static_cast<std::uint8_t>(0xC0u | (cp >> 6)));
                emit_byte(static_cast<std::uint8_t>(0x80u | (cp & 0x3Fu)));
            } else {
                emit_byte(static_cast<std::uint8_t>(0xE0u | (cp >> 12)));
                emit_byte(static_cast<std::uint8_t>(0x80u | ((cp >> 6) & 0x3Fu)));
                emit_byte(static_cast<std::uint8_t>(0x80u | (cp & 0x3Fu)));
            }
        }
        return stats;
    }

    [[nodiscard]] std::string normalize(std::string_view input) const {
        std::string out;
        (void)normalize_with_stats(input, out);
        return out;
    }
};

const TcScNormalizer& tc_sc_normalizer() {
    static const TcScNormalizer norm;
    return norm;
}

// =============================================================================
// Compiled In-Memory Content Filter + Signed Token-Weight Anti-Spam Engine
// =============================================================================
struct UnifiedPatternMeta {
    std::int32_t sensitive_idx = -1;
    std::int32_t ad_idx = -1;
    std::int32_t spam_idx = -1;
    bool is_http = false;
};

struct CompiledFilterData {
    std::vector<std::string> sensitive_words;
    std::vector<std::string> ad_words;
    std::unordered_set<std::string> allow_words;

    // Single fused DFA scanning allow-filtered sensitive + ad + anti-spam tokens + "http" in ONE pass!
    FlatAcAutomaton unified_ac;
    std::vector<UnifiedPatternMeta> unified_meta;

    // Anti-spam signed token-weight scoring model
    std::string model_id = "builtin-v1";
    int model_version = 1;
    double bias = -2.2;
    double threshold = 0.75;
    std::unordered_map<std::string, double> token_weights;
    std::vector<double> spam_token_weights;
    double url_weight = 1.4;
    double repeat_char_weight = 1.6;
    double upper_ratio_weight = 0.9;

    void compile_unified_ac() {
        std::vector<std::string_view> pats;
        pats.reserve(sensitive_words.size() + ad_words.size() + token_weights.size() + 1);
        unified_meta.clear();
        unified_meta.reserve(sensitive_words.size() + ad_words.size() + token_weights.size() + 1);
        spam_token_weights.clear();
        spam_token_weights.reserve(token_weights.size());

        std::unordered_map<std::string_view, std::uint32_t> pat_index;
        pat_index.reserve(sensitive_words.size() + ad_words.size() + token_weights.size() + 1);
        auto intern = [&](std::string_view sv) -> std::uint32_t {
            auto [it, inserted] = pat_index.emplace(sv, static_cast<std::uint32_t>(pats.size()));
            if (inserted) {
                pats.push_back(sv);
                unified_meta.emplace_back();
            }
            return it->second;
        };

        // Pre-exclude allow_words at compile time so the hot scan path does zero hash lookups.
        for (std::size_t i = 0; i < sensitive_words.size(); ++i) {
            const auto& w = sensitive_words[i];
            if (w.empty() || allow_words.contains(w)) continue;
            const std::uint32_t pid = intern(w);
            if (unified_meta[pid].sensitive_idx < 0) {
                unified_meta[pid].sensitive_idx = static_cast<std::int32_t>(i);
            }
        }
        for (std::size_t i = 0; i < ad_words.size(); ++i) {
            const auto& w = ad_words[i];
            if (w.empty() || allow_words.contains(w)) continue;
            const std::uint32_t pid = intern(w);
            if (unified_meta[pid].ad_idx < 0) {
                unified_meta[pid].ad_idx = static_cast<std::int32_t>(i);
            }
        }
        for (const auto& [tok, w] : token_weights) {
            if (tok.empty()) continue;
            const std::int32_t sidx = static_cast<std::int32_t>(spam_token_weights.size());
            spam_token_weights.push_back(w);
            const std::uint32_t pid = intern(tok);
            unified_meta[pid].spam_idx = sidx;
        }
        static constexpr std::string_view kHttp = "http";
        unified_meta[intern(kHttp)].is_http = true;

        // norm is already lowercased/normalized by TcScNormalizer, so ascii_case_insensitive = false.
        unified_ac.build(pats, false);
    }
};

struct CompiledFilterSnapshot {
    std::int64_t generation = 1;
    // Shared immutable compiled automata & model so toggling global runtime switches is O(1) zero-copy.
    std::shared_ptr<const CompiledFilterData> data;

    // Global runtime override
    bool global_comments_enabled = true;
    bool global_anonymous_enabled = true;
    bool global_pre_moderation = true;
};

struct FilterEngineState {
    std::mutex writer_mu; // ONLY acquired by rare admin filter/policy updates, NEVER on read path!
    std::shared_ptr<const CompiledFilterSnapshot> canonical_snap;
    WaitFreeStripedRcu<CompiledFilterSnapshot> rcu_;
    std::atomic<bool> commit_unconfirmed{false};

    FilterEngineState() {
        auto data = std::make_shared<CompiledFilterData>();
        data->token_weights = {
            {"casino", 2.4}, {"crypto", 1.8}, {"viagra", 3.0}, {"free-money", 2.8},
            {"telegram", 1.2}, {"whatsapp", 1.2}, {"加微", 2.5}, {"代开发票", 3.2},
            {"博彩", 3.0}, {"兼职刷单", 3.2}, {"点击链接", 2.0}, {"vx", 1.5},
        };
        data->compile_unified_ac();
        auto init = std::make_shared<CompiledFilterSnapshot>();
        init->data = std::move(data);
        canonical_snap = init;
        rcu_.store(std::move(init));
    }

    // Strictly wait-free O(1) read (zero mutexes, zero CAS retries)
    [[nodiscard]] std::shared_ptr<const CompiledFilterSnapshot> snapshot() const {
        if (commit_unconfirmed.load(std::memory_order_acquire)) [[unlikely]] throw PublicUnavailableError();
        return rcu_.load();
    }

    [[nodiscard]] const CompiledFilterSnapshot& current_under_lock() const {
        if (commit_unconfirmed.load(std::memory_order_relaxed)) [[unlikely]] throw PublicUnavailableError();
        return *canonical_snap;
    }

    void publish_under_lock(const std::shared_ptr<const CompiledFilterSnapshot>& next) noexcept {
        canonical_snap = next;
        rcu_.store(next);
    }

    [[nodiscard]] std::shared_ptr<const CompiledFilterSnapshot> compile_under_lock(pg::PgConnection& db) {
        const auto& prev = current_under_lock();
        auto next_data = std::make_shared<CompiledFilterData>();
        next_data->token_weights = prev.data->token_weights;

        const auto& norm = tc_sc_normalizer();
        auto drows = db.query(
            "SELECT d.kind, v.content_text FROM public.v1_filter_dictionary d "
            "JOIN public.v1_filter_dictionary_version v ON v.dict_id = d.id AND v.version = d.current_version "
            "WHERE d.enabled");
        for (const auto& r : drows.rows) {
            std::string kind = r[0].as_str();
            std::string text = r[1].as_str();
            std::size_t pos = 0;
            while (pos < text.size()) {
                auto nl = text.find('\n', pos);
                std::string_view line = (nl == std::string_view::npos) ? std::string_view(text).substr(pos) : std::string_view(text).substr(pos, nl - pos);
                while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) line.remove_prefix(1);
                while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) line.remove_suffix(1);
                if (!line.empty() && !line.starts_with('#')) {
                    std::string nw = norm.normalize(line);
                    if (!nw.empty()) {
                        if (kind == "sensitive") next_data->sensitive_words.push_back(std::move(nw));
                        else if (kind == "ad") next_data->ad_words.push_back(std::move(nw));
                        else if (kind == "allow") next_data->allow_words.insert(std::move(nw));
                    }
                }
                if (nl == std::string_view::npos) break;
                pos = nl + 1;
            }
        }

        auto mrows = db.query(
            "SELECT id, version, threshold, weights_json FROM public.v1_antispam_model WHERE active ORDER BY version DESC LIMIT 1");
        if (!mrows.empty()) {
            next_data->model_id = mrows[0][0].as_str();
            next_data->model_version = mrows[0][1].as_i32();
            next_data->threshold = mrows[0][2].as_f64(0.75);
            if (auto wdoc = json::parse(mrows[0][3].as_str()); wdoc && wdoc->is_object()) {
                if (auto* b = wdoc->find("bias")) next_data->bias = b->as_f64(-2.2);
                if (auto* uw = wdoc->find("urlWeight")) next_data->url_weight = uw->as_f64(1.4);
                if (auto* tw = wdoc->find("tokens"); tw && tw->is_object()) {
                    next_data->token_weights.clear();
                    for (const auto& [tk, tv] : tw->as_object()) {
                        next_data->token_weights[norm.normalize(tk)] = tv.as_f64(0.0);
                    }
                }
            }
        }
        next_data->compile_unified_ac();

        auto next = std::make_shared<CompiledFilterSnapshot>(prev);
        next->data = std::move(next_data);
        ++next->generation;
        return next;
    }

    template <typename Mutate>
    std::shared_ptr<const CompiledFilterSnapshot> update_committed(
        pg::InstanceLease& lease, pg::PgConnection& db, Mutate&& mutate) {
        // Callers acquire a pool connection before taking this lock, as do flag writers.
        std::lock_guard lk(writer_mu);
        (void)current_under_lock();
        std::shared_ptr<const CompiledFilterSnapshot> next;
        lease.run_protected_tx_on(db, [&](pg::PgConnection& conn, pg::PgTransaction& tx) {
            mutate(conn);
            next = compile_under_lock(conn);
            lease.require_current();
            const auto fail_closed = [&] noexcept {
                // Do not wait for RCU slots or connection shutdown before rejecting new reads.
                commit_unconfirmed.store(true, std::memory_order_release);
                conn.close();
            };
            try {
                tx.commit();
            } catch (const pg::PgCommitRolledBackError&) {
                throw;
            } catch (const pg::PgError& error) {
                // A server integrity or serialization rejection followed by idle confirms rollback.
                if (!conn.is_healthy() || conn.in_transaction() ||
                    !(error.sqlstate.starts_with("23") || error.is_serialization_failure())) {
                    fail_closed();
                }
                throw;
            } catch (...) {
                fail_closed();
                throw;
            }
            // Publish before the wrapper's final lease check can report lost ownership.
            publish_under_lock(next);
        });
        return next;
    }
};

FilterEngineState& filter_engine() {
    static FilterEngineState eng;
    return eng;
}

} // namespace

void prewarm_moderation_filter(pg::PgConnection& db) {
    // Server startup calls this after schema admission and before binding the listener.
    // A failed dictionary/model load must prevent requests from using the empty seed snapshot.
    auto& engine = filter_engine();
    std::lock_guard lk(engine.writer_mu);
    engine.publish_under_lock(engine.compile_under_lock(db));
}

ContentScreeningDecision screen_comment_content_with_policy(
    const CommentScreeningPolicy& pol,
    std::string_view body,
    bool is_anonymous) {
    auto snap = filter_engine().snapshot();
    const auto& data = *snap->data;

    ContentScreeningDecision dec{};
    dec.requires_moderation = snap->global_pre_moderation;

    if (!snap->global_comments_enabled) {
        dec.blocked = true;
        dec.reason = "Comments are globally paused by moderation policy.";
        return dec;
    }
    if (is_anonymous && !snap->global_anonymous_enabled) {
        dec.blocked = true;
        dec.reason = "Anonymous comments are disabled by global policy.";
        return dec;
    }

    if (pol.has_art_pol) {
        if (pol.art_mode == "disabled" || pol.art_mode == "readonly") {
            dec.blocked = true;
            dec.reason = "Comments are closed for this article.";
            return dec;
        }
        if (is_anonymous && !pol.art_allow_anon) {
            dec.blocked = true;
            dec.reason = "Anonymous comments are disabled for this article.";
            return dec;
        }
        dec.requires_moderation = dec.requires_moderation || pol.art_pre_mod;
    }

    if (pol.has_reg_pol) {
        if (pol.reg_mode == "disabled" || pol.reg_mode == "readonly") {
            dec.blocked = true;
            dec.reason = "Comments are restricted in this legal jurisdiction.";
            return dec;
        }
        if (is_anonymous && !pol.reg_allow_anon) {
            dec.blocked = true;
            dec.reason = "Anonymous comments are restricted in this legal jurisdiction.";
            return dec;
        }
        dec.requires_moderation = dec.requires_moderation || pol.reg_pre_mod;
    }

    std::string norm;
    const NormStats stats = tc_sc_normalizer().normalize_with_stats(body, norm);

    // Single-pass fused DFA scan: sensitive (allow-filtered) + ad (allow-filtered) + "http" URLs + spam tokens.
    double z = data.bias;
    if (stats.has_repeat_6) z += data.repeat_char_weight;
    if (stats.alpha >= 16 && static_cast<double>(stats.upper) / static_cast<double>(stats.alpha) > 0.75) {
        z += data.upper_ratio_weight;
    }

    std::size_t urls = 0;
    const std::size_t ntok = data.spam_token_weights.size();
    const auto* const meta_arr = data.unified_meta.data();
    const std::size_t nmeta = data.unified_meta.size();
    if (ntok <= 256) {
        std::array<std::uint64_t, 4> seen{};
        data.unified_ac.scan(norm, [&](const FlatAcAutomaton::Match& m) {
            if (m.pattern_id >= nmeta) return true;
            const auto& meta = meta_arr[m.pattern_id];
            if (meta.sensitive_idx >= 0 && dec.matched_sensitive.size() < 8) {
                dec.matched_sensitive.push_back(data.sensitive_words[static_cast<std::size_t>(meta.sensitive_idx)]);
            }
            if (meta.ad_idx >= 0 && dec.matched_ad.size() < 8) {
                dec.matched_ad.push_back(data.ad_words[static_cast<std::size_t>(meta.ad_idx)]);
            }
            if (meta.is_http) ++urls;
            if (meta.spam_idx >= 0) {
                const std::size_t sidx = static_cast<std::size_t>(meta.spam_idx);
                const std::uint64_t bit = 1ULL << (sidx & 63u);
                if ((seen[sidx >> 6] & bit) == 0) {
                    seen[sidx >> 6] |= bit;
                    z += data.spam_token_weights[sidx];
                }
            }
            return true;
        });
    } else {
        std::vector<std::uint8_t> seen(ntok, 0);
        data.unified_ac.scan(norm, [&](const FlatAcAutomaton::Match& m) {
            if (m.pattern_id >= nmeta) return true;
            const auto& meta = meta_arr[m.pattern_id];
            if (meta.sensitive_idx >= 0 && dec.matched_sensitive.size() < 8) {
                dec.matched_sensitive.push_back(data.sensitive_words[static_cast<std::size_t>(meta.sensitive_idx)]);
            }
            if (meta.ad_idx >= 0 && dec.matched_ad.size() < 8) {
                dec.matched_ad.push_back(data.ad_words[static_cast<std::size_t>(meta.ad_idx)]);
            }
            if (meta.is_http) ++urls;
            if (meta.spam_idx >= 0) {
                const std::size_t sidx = static_cast<std::size_t>(meta.spam_idx);
                if (!seen[sidx]) {
                    seen[sidx] = 1;
                    z += data.spam_token_weights[sidx];
                }
            }
            return true;
        });
    }
    if (urls > 0) z += data.url_weight * static_cast<double>(std::min<std::size_t>(urls, 4));
    dec.spam_score = 1.0 / (1.0 + std::exp(-z));

    if (!dec.matched_sensitive.empty() && pol.auto_block_kw) {
        dec.blocked = true;
        dec.reason = "Comment rejected by sensitive content filter.";
        return dec;
    }
    if (!dec.matched_ad.empty() || dec.spam_score >= data.threshold) {
        dec.requires_moderation = true;
        if (dec.spam_score >= 0.96) {
            dec.blocked = true;
            dec.reason = "Comment rejected by anti-spam model.";
        }
    }
    return dec;
}

ContentScreeningDecision screen_comment_content(
    ServerRuntimeContext&,
    pg::PgConnection& db,
    std::int32_t article_id,
    std::string_view region_code,
    std::string_view body,
    bool is_anonymous) {
    auto snap = filter_engine().snapshot();
    if (!snap->global_comments_enabled || (is_anonymous && !snap->global_anonymous_enabled)) {
        CommentScreeningPolicy empty_pol{};
        return screen_comment_content_with_policy(empty_pol, body, is_anonymous);
    }

    // Pipeline per-article & regional legal policy checks in ONE PG v3 RTT (0 RTTs if neither applies!).
    CommentScreeningPolicy pol{};
    const bool check_art = article_id > 0;
    const bool check_reg = !region_code.empty();
    if (check_art || check_reg) {
        const std::array<pg::PgParam, 1> ap = {pg::PgParam::i32(article_id)};
        const std::array<pg::PgParam, 1> rp = {pg::PgParam::text_view(region_code)};
        std::array<pg::PgPipelineItem, 2> pipe{};
        std::size_t n = 0;
        if (check_art) {
            pipe[n++] = {
                "SELECT comment_mode, allow_anonymous, require_pre_moderation FROM public.v1_article_comment_policy WHERE article_id = $1",
                ap,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 3) {
                        pol.has_art_pol = true;
                        pol.art_mode = rv.as_str(0);
                        pol.art_allow_anon = rv.as_bool(1);
                        pol.art_pre_mod = rv.as_bool(2);
                    }
                },
                false,
            };
        }
        if (check_reg) {
            pipe[n++] = {
                "SELECT comment_mode, require_pre_moderation, allow_anonymous, auto_block_keywords FROM public.v1_region_legal_policy WHERE region_code = $1",
                rp,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 4) {
                        pol.has_reg_pol = true;
                        pol.reg_mode = rv.as_str(0);
                        pol.reg_pre_mod = rv.as_bool(1);
                        pol.reg_allow_anon = rv.as_bool(2);
                        pol.auto_block_kw = rv.as_bool(3);
                    }
                },
                false,
            };
        }
        db.execute_pipeline_discard(std::span(pipe).first(n));
    }
    return screen_comment_content_with_policy(pol, body, is_anonymous);
}

void map_v1_moderation_filter_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // 1. Public Comment Policy
    router.add(Method::Get, "/api/binary/comment/policy", [&runtime](const http::Request& req) {
        auto region = std::string(req.header("X-Fsus-Region").value_or("default"));
        auto art_q = req.query_bounded("articleId", 12);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto snap = filter_engine().snapshot();
        json::Object out;
        out.emplace_back("globalEnabled", snap->global_comments_enabled);
        out.emplace_back("allowAnonymous", snap->global_anonymous_enabled);
        out.emplace_back("requirePreModeration", snap->global_pre_moderation);
        out.emplace_back("region", region);
        if (art_q && !art_q->empty()) {
            std::int32_t aid = 0;
            std::from_chars(art_q->data(), art_q->data() + art_q->size(), aid);
            auto r = conn.get().query_args("SELECT comment_mode, allow_anonymous, require_pre_moderation, max_depth FROM public.v1_article_comment_policy WHERE article_id = $1",
                aid);
            if (!r.empty()) {
                out.emplace_back("articleMode", r[0][0].as_str());
                out.emplace_back("articleAllowAnonymous", r[0][1].as_bool());
                out.emplace_back("articlePreModeration", r[0][2].as_bool());
                out.emplace_back("maxDepth", static_cast<std::int64_t>(r[0][3].as_i32()));
            }
        }
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query});

    // 2. Moderation Overview & Runtime Status
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/moderation/overview", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        std::int64_t pending = 0, dicts = 0, regions = 0;
        (void)db.query_each(
            "SELECT (SELECT COUNT(*) FROM public.comment WHERE moderation_status = 0 AND NOT deleted), "
            "       (SELECT COUNT(*) FROM public.v1_filter_dictionary WHERE enabled), "
            "       (SELECT COUNT(*) FROM public.v1_region_legal_policy)",
            {}, [&](const pg::PgRowView& rv) {
                pending = rv.as_i64(0);
                dicts = rv.as_i64(1);
                regions = rv.as_i64(2);
            });
        auto snap = filter_engine().snapshot();
        const auto& data = *snap->data;
        return json::obj(
            "pendingComments", pending,
            "enabledDictionaries", dicts,
            "sensitiveWordCount", data.sensitive_words.size(),
            "adWordCount", data.ad_words.size(),
            "regionPolicyCount", regions,
            "modelId", data.model_id,
            "modelThreshold", data.threshold,
            "generation", snap->generation);
    });

    add_admin_route(router, runtime, Method::Get, "/api/binary/author/moderation/runtime/status", [](pg::PgConnection&, const AuthenticatedActor&, const http::Request&) {
        auto snap = filter_engine().snapshot();
        const auto& data = *snap->data;
        return json::obj(
            "globalCommentsEnabled", snap->global_comments_enabled,
            "globalAnonymousEnabled", snap->global_anonymous_enabled,
            "globalPreModeration", snap->global_pre_moderation,
            "filterGeneration", snap->generation,
            "sensitiveTerms", data.sensitive_words.size(),
            "adTerms", data.ad_words.size());
    });

    router.add(Method::Post, "/api/binary/author/moderation/runtime/global-state", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto& eng = filter_engine();
        std::lock_guard lk(eng.writer_mu);
        auto next = std::make_shared<CompiledFilterSnapshot>(eng.current_under_lock());
        next->generation += 1;
        if (auto* v = doc.find("globalCommentsEnabled")) next->global_comments_enabled = v->as_bool(true);
        if (auto* v = doc.find("globalAnonymousEnabled")) next->global_anonymous_enabled = v->as_bool(true);
        if (auto* v = doc.find("globalPreModeration")) next->global_pre_moderation = v->as_bool(true);
        eng.publish_under_lock(next);
        return aeds_json_resp(json::obj("updated", true, "generation", next->generation));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, "/api/binary/author/moderation/runtime/region-state", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string rcode = std::string(doc.str_or("regionCode"));
        if (rcode.empty() || rcode.size() > 16) throw BusinessError(Rejection::Invalid, "Invalid regionCode.");
        std::string mode = std::string(doc.str_or("commentMode", "moderated"));
        bool pre_mod = doc.bool_or("requirePreModeration", true);
        bool allow_anon = doc.bool_or("allowAnonymous", true);
        bool auto_kw = doc.bool_or("autoBlockKeywords", true);

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.v1_region_legal_policy "
                "(region_code, comment_mode, require_pre_moderation, allow_anonymous, auto_block_keywords, policy_json, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (region_code) DO UPDATE SET comment_mode = EXCLUDED.comment_mode, "
                "require_pre_moderation = EXCLUDED.require_pre_moderation, allow_anonymous = EXCLUDED.allow_anonymous, "
                "auto_block_keywords = EXCLUDED.auto_block_keywords, policy_json = EXCLUDED.policy_json, updated_at = EXCLUDED.updated_at",
                rcode, mode, pre_mod, allow_anon, auto_kw, json::stringify(doc));
        });
        return aeds_json_resp(json::obj("regionCode", rcode, "commentMode", mode, "updated", true));
    }, {RatePolicy::Command, true});

    // 3. Content Filter Dictionaries (List, Upsert+Reload, Enable, Disable, Rollback)
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/moderation/dictionaries", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query(
            "SELECT d.id, d.kind, d.name, d.enabled, d.current_version, COALESCE(v.word_count, 0), COALESCE(v.sha384_hex, '') "
            "FROM public.v1_filter_dictionary d "
            "LEFT JOIN public.v1_filter_dictionary_version v ON v.dict_id = d.id AND v.version = d.current_version "
            "ORDER BY d.id ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "id", r[0].as_str(),
                "kind", r[1].as_str(),
                "name", r[2].as_str(),
                "enabled", r[3].as_bool(),
                "currentVersion", static_cast<std::int64_t>(r[4].as_i32()),
                "wordCount", static_cast<std::int64_t>(r[5].as_i32()),
                "sha384", r[6].as_str()));
        }
        return json::obj("dictionaries", std::move(arr), "generation", filter_engine().snapshot()->generation);
    });

    router.add(Method::Post, "/api/binary/author/moderation/dictionaries/reload", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req, 2 * 1024 * 1024);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        auto compiled = filter_engine().update_committed(runtime.lease, conn.get(), [&](pg::PgConnection& db) {
            // Optional inline dictionary upsert before hot-reloading FlatAcAutomaton
            if (doc.find("id") && doc.find("content")) {
                std::string id = std::string(doc.find("id")->as_str());
                std::string kind = std::string(doc.str_or("kind", "sensitive"));
                std::string name = std::string(doc.str_or("name", id));
                std::string content = std::string(doc.find("content")->as_str());
                std::string note = std::string(doc.str_or("note"));
                std::int32_t wcnt = 0;
                for (std::size_t pos = 0; pos < content.size();) {
                    auto nl = content.find('\n', pos);
                    if (nl == std::string::npos) { if (pos < content.size()) ++wcnt; break; }
                    if (nl > pos) ++wcnt;
                    pos = nl + 1;
                }
                std::string sha = to_lower_hex(crypto::Sha384::hash(content));
                auto cur = db.scalar_args("SELECT current_version FROM public.v1_filter_dictionary WHERE id = $1 FOR UPDATE", id);
                std::int32_t next_ver = cur ? (cur->as_i32() + 1) : 1;
                db.execute_args("INSERT INTO public.v1_filter_dictionary (id, kind, name, enabled, current_version, updated_at) "
                    "VALUES ($1, $2, $3, true, $4, pg_catalog.clock_timestamp()) "
                    "ON CONFLICT (id) DO UPDATE SET kind = EXCLUDED.kind, name = EXCLUDED.name, current_version = EXCLUDED.current_version, updated_at = EXCLUDED.updated_at",
                    id, kind, name, next_ver);
                db.execute_args("INSERT INTO public.v1_filter_dictionary_version (dict_id, version, content_text, word_count, sha384_hex, note) "
                    "VALUES ($1, $2, $3, $4, $5, $6)",
                    id, next_ver, content, wcnt, sha, note);
            }
        });
        return aeds_json_resp(json::obj(
            "reloaded", true,
            "generation", compiled->generation,
            "sensitiveTerms", compiled->data->sensitive_words.size(),
            "adTerms", compiled->data->ad_words.size()));
    }, {RatePolicy::Command, true});

    auto toggle_dict = [&runtime](const http::Request& req, bool enable) {
        std::string did = std::string(req.route_param("dictionaryId").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        filter_engine().update_committed(runtime.lease, conn.get(), [&](pg::PgConnection& db) {
            if (db.execute_args("UPDATE public.v1_filter_dictionary SET enabled = $1, updated_at = pg_catalog.clock_timestamp() WHERE id = $2",
                enable, did) == 0) {
                throw BusinessError(Rejection::NotFound, "Dictionary not found.");
            }
        });
        return aeds_json_resp(json::obj("id", did, "enabled", enable));
    };
    router.add(Method::Post, "/api/binary/author/moderation/dictionaries/{dictionaryId}/enable", [toggle_dict](const http::Request& req) { return toggle_dict(req, true); }, {RatePolicy::Command, true});
    router.add(Method::Post, "/api/binary/author/moderation/dictionaries/{dictionaryId}/disable", [toggle_dict](const http::Request& req) { return toggle_dict(req, false); }, {RatePolicy::Command, true});

    router.add(Method::Post, "/api/binary/author/moderation/dictionaries/rollback", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string did = std::string(doc.str_or("id"));
        std::int32_t ver = doc.i32_or("version", 0);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        filter_engine().update_committed(runtime.lease, conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> vp = {pg::PgParam::text(did), pg::PgParam::i32(ver)};
            if (!db.scalar("SELECT 1 FROM public.v1_filter_dictionary_version WHERE dict_id = $1 AND version = $2", vp)) {
                throw BusinessError(Rejection::NotFound, "Target dictionary version not found.");
            }
            db.execute("UPDATE public.v1_filter_dictionary SET current_version = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $1", vp);
        });
        return aeds_json_resp(json::obj("id", did, "rolledBackTo", static_cast<std::int64_t>(ver)));
    }, {RatePolicy::Command, true});

    // 4. Signed Token-Weight Anti-Spam Model (Status, Reload/Install, Rollback, Runtime Score, Replay Preview)
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/moderation/model/status", [](pg::PgConnection&, const AuthenticatedActor&, const http::Request&) {
        auto snap = filter_engine().snapshot();
        const auto& data = *snap->data;
        return json::obj(
            "modelId", data.model_id,
            "version", static_cast<std::int64_t>(data.model_version),
            "threshold", data.threshold,
            "bias", data.bias,
            "tokenCount", data.token_weights.size());
    });

    router.add(Method::Post, "/api/binary/author/moderation/model/reload", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        auto compiled = filter_engine().update_committed(runtime.lease, conn.get(), [&](pg::PgConnection& db) {
            if (doc.find("id") && doc.find("weights")) {
                std::string mid = std::string(doc.find("id")->as_str());
                std::int32_t ver = doc.i32_or("version", 1);
                double thr = doc.f64_or("threshold", 0.75);
                std::string wjson = json::stringify(*doc.find("weights"));
                std::string sig;
                if (auto* s = doc.find("signatureHex")) {
                    sig = std::string(s->as_str());
                } else if (auto signer = runtime.get_pq_signer(); signer && signer->ready()) {
                    sig = to_lower_hex(signer->sign_ml_dsa_65(as_bytes(wjson), as_bytes("fsus:antispam-model:v3"), true));
                } else {
                    sig = to_lower_hex(crypto::hmac_sha384(runtime.audit_hmac_key(), as_bytes(wjson)));
                }
                db.execute("UPDATE public.v1_antispam_model SET active = false WHERE active");
                db.execute_args("INSERT INTO public.v1_antispam_model (id, version, threshold, weights_json, signature_hex, active) "
                    "VALUES ($1, $2, $3::double precision, $4, $5, true) "
                    "ON CONFLICT (id) DO UPDATE SET version = EXCLUDED.version, threshold = EXCLUDED.threshold, "
                    "weights_json = EXCLUDED.weights_json, signature_hex = EXCLUDED.signature_hex, active = true",
                    mid, ver, std::to_string(thr), wjson, sig);
            }
        });
        return aeds_json_resp(json::obj("reloaded", true, "modelId", compiled->data->model_id, "threshold", compiled->data->threshold));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, "/api/binary/author/moderation/model/rollback", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string mid = std::string(doc.str_or("id"));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        filter_engine().update_committed(runtime.lease, conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::text(mid)};
            if (!db.scalar("SELECT 1 FROM public.v1_antispam_model WHERE id = $1", p)) {
                throw BusinessError(Rejection::NotFound, "Anti-spam model not found.");
            }
            db.execute("UPDATE public.v1_antispam_model SET active = false");
            db.execute("UPDATE public.v1_antispam_model SET active = true WHERE id = $1", p);
        });
        return aeds_json_resp(json::obj("rolledBackTo", mid));
    }, {RatePolicy::Command, true});

    auto preview_score = [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string text = std::string(doc.str_or("text"));
        std::string region = std::string(doc.str_or("regionCode"));
        std::int32_t aid = doc.i32_or("articleId", 0);
        bool is_anon = doc.bool_or("anonymous", false);

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto dec = screen_comment_content(runtime, conn.get(), aid, region, text, is_anon);

        json::Array sens, ads;
        for (const auto& w : dec.matched_sensitive) sens.emplace_back(w);
        for (const auto& w : dec.matched_ad) ads.emplace_back(w);
        return aeds_json_resp(json::obj(
            "blocked", dec.blocked,
            "requiresModeration", dec.requires_moderation,
            "spamScore", dec.spam_score,
            "reason", dec.reason,
            "matchedSensitive", std::move(sens),
            "matchedAd", std::move(ads)));
    };
    router.add(Method::Post, "/api/binary/author/moderation/model/runtime", preview_score, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/author/moderation/replay/preview", preview_score, {RatePolicy::Query, true});

    // 5. Multi-Region Legal Policies, Groups, Templates, Effective Policy, Article/Thread/Anonymous Policies
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/moderation/policies", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT region_code, comment_mode, require_pre_moderation, allow_anonymous, auto_block_keywords FROM public.v1_region_legal_policy ORDER BY region_code ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "regionCode", r[0].as_str(),
                "commentMode", r[1].as_str(),
                "requirePreModeration", r[2].as_bool(),
                "allowAnonymous", r[3].as_bool(),
                "autoBlockKeywords", r[4].as_bool()));
        }
        return json::obj("policies", std::move(arr));
    });

    add_admin_route(router, runtime, Method::Get, "/api/binary/author/moderation/regions", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT region_code, comment_mode FROM public.v1_region_legal_policy ORDER BY region_code ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj("regionCode", r[0].as_str(), "commentMode", r[1].as_str()));
        }
        return json::obj("regions", std::move(arr));
    });

    add_admin_route(router, runtime, Method::Get, "/api/binary/author/moderation/region-groups", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT id, name, description FROM public.v1_region_policy_group ORDER BY id ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj("id", r[0].as_str(), "name", r[1].as_str(), "description", r[2].as_str()));
        }
        return json::obj("groups", std::move(arr));
    });

    add_admin_route(router, runtime, Method::Get, "/api/binary/author/moderation/policy-templates", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT id, name, policy_json FROM public.v1_region_policy_template ORDER BY id ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj("id", r[0].as_str(), "name", r[1].as_str(), "policyJson", r[2].as_str()));
        }
        return json::obj("templates", std::move(arr));
    });

    auto resolve_effective = [](pg::PgConnection& db, std::string_view rcode) {
        auto snap = filter_engine().snapshot();
        json::Object o;
        o.emplace_back("regionCode", std::string(rcode));
        std::string mode = snap->global_comments_enabled ? "moderated" : "disabled";
        bool pre_mod = snap->global_pre_moderation;
        bool allow_anon = snap->global_anonymous_enabled;
        bool auto_kw = true;
        auto r = db.query_args("SELECT comment_mode, require_pre_moderation, allow_anonymous, auto_block_keywords FROM public.v1_region_legal_policy WHERE region_code = $1",
            rcode);
        if (!r.empty()) {
            mode = r[0][0].as_str();
            pre_mod = pre_mod || r[0][1].as_bool();
            allow_anon = allow_anon && r[0][2].as_bool();
            auto_kw = r[0][3].as_bool();
        }
        o.emplace_back("commentMode", mode);
        o.emplace_back("requirePreModeration", pre_mod);
        o.emplace_back("allowAnonymous", allow_anon);
        o.emplace_back("autoBlockKeywords", auto_kw);
        return json::Value(std::move(o));
    };

    add_admin_route(router, runtime, Method::Get, "/api/binary/author/moderation/effective-policy/{regionCode}", [resolve_effective](pg::PgConnection& db, const AuthenticatedActor&, const http::Request& req) {
        return resolve_effective(db, req.route_param("regionCode").value_or("default"));
    });

    router.add(Method::Post, "/api/binary/author/moderation/effective-policy/preview", [&runtime, resolve_effective](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::string rcode = std::string(doc.str_or("regionCode", "default"));
        return aeds_json_resp(resolve_effective(conn.get(), rcode));
    }, {RatePolicy::Query, true});

    add_admin_route(router, runtime, Method::Get, "/api/binary/author/moderation/anonymous-comment-policy", [](pg::PgConnection&, const AuthenticatedActor&, const http::Request&) {
        auto snap = filter_engine().snapshot();
        return json::obj(
            "enabled", snap->global_anonymous_enabled,
            "requirePreModeration", snap->global_pre_moderation);
    });

    router.add(Method::Put, "/api/binary/author/moderation/anonymous-comment-policy", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto& eng = filter_engine();
        std::lock_guard lk(eng.writer_mu);
        auto next = std::make_shared<CompiledFilterSnapshot>(eng.current_under_lock());
        if (auto* v = doc.find("enabled")) next->global_anonymous_enabled = v->as_bool(true);
        if (auto* v = doc.find("requirePreModeration")) next->global_pre_moderation = v->as_bool(true);
        eng.publish_under_lock(next);
        return aeds_json_resp(json::obj(
            "enabled", next->global_anonymous_enabled,
            "requirePreModeration", next->global_pre_moderation));
    }, {RatePolicy::Command, true});

    router.add(Method::Get, "/api/binary/author/moderation/articles/{articleId:int}/comment-policy", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto r = conn.get().query_args("SELECT comment_mode, allow_anonymous, require_pre_moderation, max_depth FROM public.v1_article_comment_policy WHERE article_id = $1",
            aid);
        return aeds_json_resp(json::obj(
            "articleId", static_cast<std::int64_t>(aid),
            "commentMode", r.empty() ? "open" : r[0][0].as_str(),
            "allowAnonymous", r.empty() ? true : r[0][1].as_bool(),
            "requirePreModeration", r.empty() ? true : r[0][2].as_bool(),
            "maxDepth", static_cast<std::int64_t>(r.empty() ? 32 : r[0][3].as_i32())));
    }, {RatePolicy::Query, true});

    router.add(Method::Put, "/api/binary/author/moderation/articles/{articleId:int}/comment-policy", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string mode = std::string(doc.str_or("commentMode", "open"));
        bool allow_anon = doc.bool_or("allowAnonymous", true);
        bool pre_mod = doc.bool_or("requirePreModeration", true);
        std::int32_t max_d = doc.find("maxDepth") ? static_cast<std::int32_t>(std::clamp<std::int64_t>(doc.find("maxDepth")->as_i64(32), 1, 64)) : 32;
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.v1_article_comment_policy (article_id, comment_mode, allow_anonymous, require_pre_moderation, max_depth, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (article_id) DO UPDATE SET comment_mode = EXCLUDED.comment_mode, "
                "allow_anonymous = EXCLUDED.allow_anonymous, require_pre_moderation = EXCLUDED.require_pre_moderation, "
                "max_depth = EXCLUDED.max_depth, updated_at = EXCLUDED.updated_at",
                aid, mode, allow_anon, pre_mod, max_d);
        });
        return aeds_json_resp(json::obj("articleId", static_cast<std::int64_t>(aid), "commentMode", mode, "updated", true));
    }, {RatePolicy::Command, true});

    router.add(Method::Put, "/api/binary/author/moderation/articles/{articleId:int}/comment-threads/{rootId:long}", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        std::int64_t rid = 0;
        if (auto rsv = req.route_param("rootId")) std::from_chars(rsv->data(), rsv->data() + rsv->size(), rid);
        auto doc = decode_aeds_json_body(req);
        bool locked = doc.bool_or("locked", false);
        std::int32_t slow = doc.find("slowModeSeconds") ? static_cast<std::int32_t>(std::max<std::int64_t>(0, doc.find("slowModeSeconds")->as_i64(0))) : 0;
        std::string reason = std::string(doc.str_or("reason"));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.v1_thread_comment_policy (article_id, root_comment_id, locked, slow_mode_seconds, reason, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (article_id, root_comment_id) DO UPDATE SET locked = EXCLUDED.locked, "
                "slow_mode_seconds = EXCLUDED.slow_mode_seconds, reason = EXCLUDED.reason, updated_at = EXCLUDED.updated_at",
                aid, rid, locked, slow, reason);
        });
        return aeds_json_resp(json::obj("articleId", static_cast<std::int64_t>(aid), "rootCommentId", rid, "locked", locked));
    }, {RatePolicy::Command, true});
}

} // namespace fsus::server
