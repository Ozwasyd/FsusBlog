module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

module fsus.js;

import std;
import fsus.types;
import fsus.json;

namespace fsus::js {

namespace {

struct JsError : std::runtime_error {
    bool uncatchable = false;
    explicit JsError(std::string_view m, bool uncatch = false)
        : std::runtime_error(std::string(m)), uncatchable(uncatch) {}
};

// Pure deterministic ES Module subset Register-Frame Bytecode VM matching V2 PurePluginInterpreter.cs
struct JsVal;
struct JsObj;
struct JsArr;
struct JsFn;
struct JsProto;
struct FastRegExp;
struct JsArena;

enum class JsTag : std::uint8_t {
    Undef = 0,
    Null = 1,
    Bool = 2,
    Num = 3,
    Str = 4,
    Obj = 5,
    Arr = 6,
    Fn = 7,
};

struct JsVal {
    union Payload {
        double num;
        std::uint64_t bits;
        const std::string* str;
        JsObj* obj;
        JsArr* arr;
        JsFn* fn;
        constexpr Payload() noexcept : bits(0) {}
    } u{};
    JsTag tag = JsTag::Undef;

    constexpr JsVal() noexcept = default;
    constexpr explicit JsVal(std::nullptr_t) noexcept : tag(JsTag::Null) {}
    constexpr explicit JsVal(bool b) noexcept : tag(JsTag::Bool) { u.bits = b ? 1ULL : 0ULL; }
    constexpr explicit JsVal(double d) noexcept : tag(JsTag::Num) { u.num = d; }
    constexpr explicit JsVal(const std::string* s) noexcept : tag(JsTag::Str) { u.str = s; }
    constexpr explicit JsVal(JsObj* o) noexcept : tag(JsTag::Obj) { u.obj = o; }
    constexpr explicit JsVal(JsArr* a) noexcept : tag(JsTag::Arr) { u.arr = a; }
    constexpr explicit JsVal(JsFn* f) noexcept : tag(JsTag::Fn) { u.fn = f; }
    JsVal(const char*) = delete;

    [[nodiscard]] inline bool is_undef() const noexcept { return tag == JsTag::Undef; }
    [[nodiscard]] inline bool is_null() const noexcept { return tag == JsTag::Null; }
    [[nodiscard]] inline bool is_bool() const noexcept { return tag == JsTag::Bool; }
    [[nodiscard]] inline bool is_num() const noexcept { return tag == JsTag::Num; }
    [[nodiscard]] inline bool is_str() const noexcept { return tag == JsTag::Str; }
    [[nodiscard]] inline bool is_obj() const noexcept { return tag == JsTag::Obj; }
    [[nodiscard]] inline bool is_arr() const noexcept { return tag == JsTag::Arr; }
    [[nodiscard]] inline bool is_fn() const noexcept { return tag == JsTag::Fn; }

    inline void set_undef() noexcept { tag = JsTag::Undef; }
    inline void set_null() noexcept { tag = JsTag::Null; }
    inline void set_bool(bool b) noexcept { u.bits = b ? 1ULL : 0ULL; tag = JsTag::Bool; }
    inline void set_num(double d) noexcept { u.num = d; tag = JsTag::Num; }
    inline void set_str(const std::string* s) noexcept { u.str = s; tag = JsTag::Str; }
    inline void set_obj(JsObj* o) noexcept { u.obj = o; tag = JsTag::Obj; }
    inline void set_arr(JsArr* a) noexcept { u.arr = a; tag = JsTag::Arr; }
    inline void set_fn(JsFn* f) noexcept { u.fn = f; tag = JsTag::Fn; }

    [[nodiscard]] inline bool as_bool_unchecked() const noexcept { return u.bits != 0; }
    [[nodiscard]] inline double as_num_unchecked() const noexcept { return u.num; }
    [[nodiscard]] inline const std::string& as_str_unchecked() const noexcept { return *u.str; }
    [[nodiscard]] inline JsObj* as_obj_unchecked() const noexcept { return u.obj; }
    [[nodiscard]] inline JsArr* as_arr_unchecked() const noexcept { return u.arr; }
    [[nodiscard]] inline JsFn* as_fn_unchecked() const noexcept { return u.fn; }

    [[nodiscard]] inline bool truthy() const noexcept {
        switch (tag) {
            case JsTag::Undef:
            case JsTag::Null: return false;
            case JsTag::Bool: return u.bits != 0;
            case JsTag::Num: return u.num != 0.0 && !std::isnan(u.num);
            case JsTag::Str: return !u.str->empty();
            default: return true;
        }
    }

    [[nodiscard]] std::string to_str() const {
        switch (tag) {
            case JsTag::Undef: return "undefined";
            case JsTag::Null: return "null";
            case JsTag::Bool: return u.bits ? "true" : "false";
            case JsTag::Num: {
                double d = u.num;
                if (std::floor(d) == d && std::abs(d) < 1e15) {
                    return std::to_string(static_cast<std::int64_t>(d));
                }
                return std::format("{}", d);
            }
            case JsTag::Str: return *u.str;
            default: return "[object Object]";
        }
    }
};
static_assert(sizeof(JsVal) == 16 && std::is_trivially_copyable_v<JsVal>);

struct JsAstLit {
    JsTag tag = JsTag::Undef;
    bool b = false;
    double num = 0.0;
    std::string str;

    [[nodiscard]] bool is_undef() const noexcept { return tag == JsTag::Undef; }
    [[nodiscard]] bool is_null() const noexcept { return tag == JsTag::Null; }
    [[nodiscard]] bool is_bool() const noexcept { return tag == JsTag::Bool; }
    [[nodiscard]] bool is_num() const noexcept { return tag == JsTag::Num; }
    [[nodiscard]] bool is_str() const noexcept { return tag == JsTag::Str; }
};

[[nodiscard]] inline bool js_strict_eq(const JsVal& a, const JsVal& b) noexcept {
    if (a.tag != b.tag) return false;
    switch (a.tag) {
        case JsTag::Undef:
        case JsTag::Null: return true;
        case JsTag::Bool: return a.u.bits == b.u.bits;
        case JsTag::Num: return a.u.num == b.u.num;
        case JsTag::Str: return a.u.str == b.u.str || *a.u.str == *b.u.str;
        case JsTag::Obj: return a.u.obj == b.u.obj;
        case JsTag::Arr: return a.u.arr == b.u.arr;
        case JsTag::Fn: return a.u.fn == b.u.fn;
    }
    return false;
}

[[nodiscard]] inline double js_fmod(double a, double b) noexcept {
    if (b != 0.0 && std::abs(a) < 4503599627370496.0 && std::abs(b) < 4503599627370496.0) [[likely]] {
        const auto ia = static_cast<std::int64_t>(a);
        const auto ib = static_cast<std::int64_t>(b);
        if (static_cast<double>(ia) == a && static_cast<double>(ib) == b) [[likely]] {
            const std::int64_t rem = ia % ib;
            return (rem == 0 && a < 0.0) ? -0.0 : static_cast<double>(rem);
        }
    }
    return std::fmod(a, b);
}

[[nodiscard]] inline std::uint64_t js_deadline_ticks_from_ms(int ms) noexcept {
    static const std::uint64_t kTicksPerSec = fast_monotonic_ticks_per_sec();
    const std::uint64_t delta = (static_cast<std::uint64_t>(ms) * kTicksPerSec + 999ULL) / 1000ULL;
    return fast_monotonic_ticks() + delta;
}

struct RuntimeLimits {
    std::uint64_t deadline_ticks = 0;
    std::size_t statements = 0;
    std::size_t recursion = 0;
    std::size_t approx_bytes = 0;

    inline void tick(std::size_t alloc_add = 0) {
        if (++statements > MaxStatements) [[unlikely]] throw JsError("Statement budget exceeded", true);
        approx_bytes += alloc_add;
        if (approx_bytes > MaxMemoryBytes) [[unlikely]] throw JsError("Memory budget exceeded", true);
        if ((statements & 63u) == 0 && fast_monotonic_ticks() > deadline_ticks) [[unlikely]] throw JsError("Execution timeout", true);
    }
};

// =============================================================================
// Fast ASCII Literal/Alternation RegExp Engine + Thread-Local Compiled Cache
// =============================================================================
consteval std::array<std::uint8_t, 256> build_ascii_lower_lut() noexcept {
    std::array<std::uint8_t, 256> t{};
    for (std::size_t i = 0; i < 256; ++i) {
        t[i] = (i >= 'A' && i <= 'Z') ? static_cast<std::uint8_t>(i - 'A' + 'a') : static_cast<std::uint8_t>(i);
    }
    return t;
}

alignas(64) constexpr auto kAsciiLowerLut = build_ascii_lower_lut();

[[nodiscard]] inline bool ascii_ci_contains(std::string_view hay, std::string_view lower_needle, std::uint8_t first_mask) noexcept {
    const std::size_t m = lower_needle.size();
    if (m == 0) return true;
    const std::size_t n = hay.size();
    if (m > n) return false;
    const auto* hp = reinterpret_cast<const std::uint8_t*>(hay.data());
    const auto* np = reinterpret_cast<const std::uint8_t*>(lower_needle.data());
    const std::uint8_t n0 = np[0];
    const std::size_t limit = n - m;
    std::size_t i = 0;
    if constexpr (std::endian::native == std::endian::little) {
        if (limit >= 7) {
            const std::uint64_t mask8 = static_cast<std::uint64_t>(first_mask) * 0x0101010101010101ULL;
            const std::uint64_t n0_8 = static_cast<std::uint64_t>(n0) * 0x0101010101010101ULL;
            for (; i + 7 <= limit; i += 8) {
                std::uint64_t w;
                std::memcpy(&w, hp + i, 8);
                const std::uint64_t x = (w | mask8) ^ n0_8;
                std::uint64_t hits = (x - 0x0101010101010101ULL) & ~x & 0x8080808080808080ULL;
                while (hits != 0) {
                    const std::size_t pos = i + (static_cast<std::size_t>(std::countr_zero(hits)) >> 3);
                    std::size_t j = 1;
                    while (j < m && kAsciiLowerLut[hp[pos + j]] == np[j]) ++j;
                    if (j == m) return true;
                    hits &= hits - 1ULL;
                }
            }
        }
    }
    for (; i <= limit; ++i) {
        if ((hp[i] | first_mask) != n0) continue;
        std::size_t j = 1;
        while (j < m && kAsciiLowerLut[hp[i + j]] == np[j]) ++j;
        if (j == m) return true;
    }
    return false;
}

[[nodiscard]] inline bool ascii_ci_equals(std::string_view a, std::string_view lower_b) noexcept {
    if (a.size() != lower_b.size()) return false;
    const auto* ap = reinterpret_cast<const std::uint8_t*>(a.data());
    const auto* bp = reinterpret_cast<const std::uint8_t*>(lower_b.data());
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (kAsciiLowerLut[ap[i]] != bp[i]) return false;
    }
    return true;
}

// =============================================================================
// Linear-Time Stackless Thompson NFA / PikeVM RegExp Engine (Zero std::regex!)
// Guarantees O(N * M) worst-case time (zero ReDoS), RuntimeLimits metering,
// plus O(N) memchr/memmem fast path for literal alternations.
// =============================================================================
enum class NfaOp : std::uint8_t {
    Match = 0,
    Byte,
    Bitset,
    Any,
    AnchorStart,
    AnchorEnd,
    WordBound,
    NotWordBound,
    Jmp,
    Split,
};

struct NfaInst {
    NfaOp op = NfaOp::Match;
    std::uint8_t byte_val = 0;
    std::uint16_t out1 = 0;
    std::uint16_t out2 = 0;
};

struct NfaBitset {
    std::array<std::uint64_t, 4> words{};
    inline void set(std::uint8_t b) noexcept { words[b >> 6] |= (1ULL << (b & 63u)); }
    [[nodiscard]] inline bool test(std::uint8_t b) const noexcept {
        return ((words[b >> 6] >> (b & 63u)) & 1ULL) != 0ULL;
    }
    inline void invert() noexcept {
        for (auto& w : words) w = ~w;
    }
    inline void or_with(const NfaBitset& o) noexcept {
        for (std::size_t i = 0; i < 4; ++i) words[i] |= o.words[i];
    }
    inline void apply_icase() noexcept {
        for (std::uint8_t c = 'a'; c <= 'z'; ++c) {
            const std::uint8_t u = static_cast<std::uint8_t>(c - 'a' + 'A');
            if (test(c) || test(u)) { set(c); set(u); }
        }
    }
};

[[nodiscard]] inline bool nfa_is_word_byte(std::uint8_t b) noexcept {
    return (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == '_';
}

struct NfaProgram {
    static constexpr std::size_t kMaxInsts = 2048;
    static constexpr std::uint32_t kMaxRepeat = 64;

    std::vector<NfaInst> insts;
    std::vector<NfaBitset> bitsets;
    std::uint16_t start_pc = 0;
    bool anchored_start = false;
    bool icase = false;
    bool has_start_filter = false;
    std::uint8_t single_start_mode = 0; // 0=bitset, 1=exact byte, 2=ascii letter ci (lower in single_start_byte)
    std::uint8_t single_start_byte = 0;
    NfaBitset start_filter{};
    std::vector<std::uint16_t> start_states;

    static void add_class_escape(NfaBitset& bs, char esc) noexcept {
        auto add_digits = [&]() { for (int c = '0'; c <= '9'; ++c) bs.set(static_cast<std::uint8_t>(c)); };
        auto add_word = [&]() {
            add_digits();
            for (int c = 'a'; c <= 'z'; ++c) bs.set(static_cast<std::uint8_t>(c));
            for (int c = 'A'; c <= 'Z'; ++c) bs.set(static_cast<std::uint8_t>(c));
            bs.set('_');
        };
        auto add_space = [&]() {
            bs.set(' '); bs.set('\t'); bs.set('\n'); bs.set('\r'); bs.set('\f'); bs.set('\v');
        };
        switch (esc) {
            case 'd': add_digits(); break;
            case 'D': { NfaBitset t; for (int c = '0'; c <= '9'; ++c) t.set(static_cast<std::uint8_t>(c)); t.invert(); bs.or_with(t); break; }
            case 'w': add_word(); break;
            case 'W': {
                NfaBitset t;
                for (int c = '0'; c <= '9'; ++c) t.set(static_cast<std::uint8_t>(c));
                for (int c = 'a'; c <= 'z'; ++c) t.set(static_cast<std::uint8_t>(c));
                for (int c = 'A'; c <= 'Z'; ++c) t.set(static_cast<std::uint8_t>(c));
                t.set('_');
                t.invert();
                bs.or_with(t);
                break;
            }
            case 's': add_space(); break;
            case 'S': {
                NfaBitset t;
                t.set(' '); t.set('\t'); t.set('\n'); t.set('\r'); t.set('\f'); t.set('\v');
                t.invert();
                bs.or_with(t);
                break;
            }
            default: break;
        }
    }

    struct Compiler {
        std::string_view pat;
        std::size_t pos = 0;
        bool icase = false;
        int depth = 0;
        NfaProgram& prog;

        struct Frag {
            std::uint16_t start = 0;
            std::vector<std::uint32_t> outs; // (pc << 1) | (0=out1, 1=out2)
        };

        std::uint16_t emit(NfaInst inst) {
            if (prog.insts.size() >= kMaxInsts) throw JsError("RegExp pattern too complex");
            const auto pc = static_cast<std::uint16_t>(prog.insts.size());
            prog.insts.push_back(inst);
            return pc;
        }

        std::uint16_t add_bitset(NfaBitset bs) {
            if (icase) bs.apply_icase();
            const auto idx = static_cast<std::uint16_t>(prog.bitsets.size());
            prog.bitsets.push_back(bs);
            return idx;
        }

        void patch(const std::vector<std::uint32_t>& outs, std::uint16_t target) {
            for (std::uint32_t ref : outs) {
                NfaInst& ins = prog.insts[ref >> 1];
                if (ref & 1u) ins.out2 = target;
                else ins.out1 = target;
            }
        }

        static std::vector<std::uint32_t> join_outs(std::vector<std::uint32_t> a, const std::vector<std::uint32_t>& b) {
            a.insert(a.end(), b.begin(), b.end());
            return a;
        }

        Frag make_empty() {
            const auto pc = emit(NfaInst{NfaOp::Jmp, 0, 0, 0});
            return Frag{pc, {static_cast<std::uint32_t>(pc) << 1}};
        }

        Frag concat(Frag a, Frag b) {
            patch(a.outs, b.start);
            return Frag{a.start, std::move(b.outs)};
        }

        Frag alt(Frag a, Frag b) {
            const auto pc = emit(NfaInst{NfaOp::Split, 0, a.start, b.start});
            return Frag{pc, join_outs(std::move(a.outs), b.outs)};
        }

        Frag clone_frag(std::size_t atom_start_pos, std::size_t atom_end_pos) {
            const std::size_t saved_pos = pos;
            const std::string_view saved_pat = pat;
            pat = saved_pat.substr(atom_start_pos, atom_end_pos - atom_start_pos);
            pos = 0;
            Frag f = parse_atom();
            pat = saved_pat;
            pos = saved_pos;
            return f;
        }

        [[nodiscard]] int hex_val(char c) const noexcept {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
            if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
            return -1;
        }

        [[nodiscard]] std::uint8_t parse_escape_byte(bool in_class, bool& is_shorthand, char& shorthand_ch) {
            if (pos >= pat.size()) throw JsError("Invalid RegExp pattern");
            const char c = pat[pos++];
            is_shorthand = false;
            switch (c) {
                case 'd': case 'D': case 'w': case 'W': case 's': case 'S':
                    is_shorthand = true;
                    shorthand_ch = c;
                    return 0;
                case 'n': return '\n';
                case 'r': return '\r';
                case 't': return '\t';
                case 'f': return '\f';
                case 'v': return '\v';
                case '0': return '\0';
                case 'x': {
                    if (pos + 2 <= pat.size()) {
                        const int h1 = hex_val(pat[pos]);
                        const int h2 = hex_val(pat[pos + 1]);
                        if (h1 >= 0 && h2 >= 0) {
                            pos += 2;
                            return static_cast<std::uint8_t>((h1 << 4) | h2);
                        }
                    }
                    return 'x';
                }
                default:
                    if (!in_class && c >= '1' && c <= '9') throw JsError("Invalid RegExp pattern");
                    return static_cast<std::uint8_t>(c);
            }
        }

        Frag parse_class() {
            bool negate = false;
            if (pos < pat.size() && pat[pos] == '^') { negate = true; ++pos; }
            NfaBitset bs{};
            bool first = true;
            bool closed = false;
            while (pos < pat.size()) {
                if (!first && pat[pos] == ']') { ++pos; closed = true; break; }
                first = false;
                bool is_sh = false;
                char sh_ch = 0;
                std::uint8_t ch = 0;
                if (pat[pos] == '\\') {
                    ++pos;
                    ch = parse_escape_byte(true, is_sh, sh_ch);
                } else {
                    ch = static_cast<std::uint8_t>(pat[pos++]);
                }
                if (is_sh) {
                    add_class_escape(bs, sh_ch);
                    continue;
                }
                if (pos + 1 < pat.size() && pat[pos] == '-' && pat[pos + 1] != ']') {
                    ++pos; // consume '-'
                    bool is_sh2 = false;
                    char sh_ch2 = 0;
                    std::uint8_t hi = 0;
                    if (pat[pos] == '\\') {
                        ++pos;
                        hi = parse_escape_byte(true, is_sh2, sh_ch2);
                        if (is_sh2) throw JsError("Invalid RegExp pattern");
                    } else {
                        hi = static_cast<std::uint8_t>(pat[pos++]);
                    }
                    if (hi < ch) throw JsError("Invalid RegExp pattern");
                    for (unsigned v = ch; v <= hi; ++v) bs.set(static_cast<std::uint8_t>(v));
                } else {
                    bs.set(ch);
                }
            }
            if (!closed) throw JsError("Invalid RegExp pattern");
            if (icase) bs.apply_icase();
            if (negate) bs.invert();
            const auto bidx = static_cast<std::uint16_t>(prog.bitsets.size());
            prog.bitsets.push_back(bs);
            const auto pc = emit(NfaInst{NfaOp::Bitset, 0, 0, bidx});
            return Frag{pc, {static_cast<std::uint32_t>(pc) << 1}};
        }

        Frag parse_atom() {
            if (pos >= pat.size()) throw JsError("Invalid RegExp pattern");
            const char c = pat[pos++];
            switch (c) {
                case '^': {
                    const auto pc = emit(NfaInst{NfaOp::AnchorStart, 0, 0, 0});
                    return Frag{pc, {static_cast<std::uint32_t>(pc) << 1}};
                }
                case '$': {
                    const auto pc = emit(NfaInst{NfaOp::AnchorEnd, 0, 0, 0});
                    return Frag{pc, {static_cast<std::uint32_t>(pc) << 1}};
                }
                case '.': {
                    const auto pc = emit(NfaInst{NfaOp::Any, 0, 0, 0});
                    return Frag{pc, {static_cast<std::uint32_t>(pc) << 1}};
                }
                case '[':
                    return parse_class();
                case '(': {
                    if (++depth > 32) throw JsError("RegExp pattern too complex");
                    if (pos < pat.size() && pat[pos] == '?') {
                        if (pos + 1 < pat.size() && pat[pos + 1] == ':') {
                            pos += 2; // non-capturing group (?:...)
                        } else {
                            throw JsError("Invalid RegExp pattern"); // reject lookarounds fail-closed
                        }
                    }
                    Frag inner = parse_alt();
                    if (pos >= pat.size() || pat[pos] != ')') throw JsError("Invalid RegExp pattern");
                    ++pos;
                    --depth;
                    return inner;
                }
                case '\\': {
                    if (pos >= pat.size()) throw JsError("Invalid RegExp pattern");
                    if (pat[pos] == 'b' || pat[pos] == 'B') {
                        const NfaOp op = (pat[pos++] == 'b') ? NfaOp::WordBound : NfaOp::NotWordBound;
                        const auto pc = emit(NfaInst{op, 0, 0, 0});
                        return Frag{pc, {static_cast<std::uint32_t>(pc) << 1}};
                    }
                    bool is_sh = false;
                    char sh_ch = 0;
                    const std::uint8_t b = parse_escape_byte(false, is_sh, sh_ch);
                    if (is_sh) {
                        NfaBitset bs{};
                        add_class_escape(bs, sh_ch);
                        const auto bidx = add_bitset(bs);
                        const auto pc = emit(NfaInst{NfaOp::Bitset, 0, 0, bidx});
                        return Frag{pc, {static_cast<std::uint32_t>(pc) << 1}};
                    }
                    const std::uint8_t folded = icase ? kAsciiLowerLut[b] : b;
                    const auto pc = emit(NfaInst{NfaOp::Byte, folded, 0, 0});
                    return Frag{pc, {static_cast<std::uint32_t>(pc) << 1}};
                }
                case '*': case '+': case '?': case ')': case '|':
                    throw JsError("Invalid RegExp pattern");
                default: {
                    const std::uint8_t b = static_cast<std::uint8_t>(c);
                    const std::uint8_t folded = icase ? kAsciiLowerLut[b] : b;
                    const auto pc = emit(NfaInst{NfaOp::Byte, folded, 0, 0});
                    return Frag{pc, {static_cast<std::uint32_t>(pc) << 1}};
                }
            }
        }

        Frag parse_piece() {
            const std::size_t atom_start = pos;
            Frag f = parse_atom();
            const std::size_t atom_end = pos;
            if (pos >= pat.size()) return f;

            const char q = pat[pos];
            if (q == '*' || q == '+' || q == '?') {
                ++pos;
                if (pos < pat.size() && pat[pos] == '?') ++pos; // lazy modifier (same boolean match)
                if (q == '?') {
                    const auto sp = emit(NfaInst{NfaOp::Split, 0, f.start, 0});
                    return Frag{sp, join_outs(std::move(f.outs), {((static_cast<std::uint32_t>(sp) << 1) | 1u)})};
                }
                if (q == '*') {
                    const auto sp = emit(NfaInst{NfaOp::Split, 0, f.start, 0});
                    patch(f.outs, sp);
                    return Frag{sp, {((static_cast<std::uint32_t>(sp) << 1) | 1u)}};
                }
                // '+'
                const auto sp = emit(NfaInst{NfaOp::Split, 0, f.start, 0});
                patch(f.outs, sp);
                return Frag{f.start, {((static_cast<std::uint32_t>(sp) << 1) | 1u)}};
            }
            if (q == '{') {
                const std::size_t save = pos;
                ++pos;
                std::uint32_t min_r = 0;
                std::size_t d1 = 0;
                while (pos < pat.size() && pat[pos] >= '0' && pat[pos] <= '9') {
                    min_r = min_r * 10u + static_cast<std::uint32_t>(pat[pos++] - '0');
                    if (++d1 > 4) throw JsError("RegExp pattern too complex");
                }
                bool unbounded = false;
                std::uint32_t max_r = min_r;
                if (d1 > 0 && pos < pat.size() && pat[pos] == ',') {
                    ++pos;
                    if (pos < pat.size() && pat[pos] == '}') {
                        unbounded = true;
                    } else {
                        max_r = 0;
                        std::size_t d2 = 0;
                        while (pos < pat.size() && pat[pos] >= '0' && pat[pos] <= '9') {
                            max_r = max_r * 10u + static_cast<std::uint32_t>(pat[pos++] - '0');
                            if (++d2 > 4) throw JsError("RegExp pattern too complex");
                        }
                        if (d2 == 0) { pos = save; return f; }
                    }
                }
                if (d1 == 0 || pos >= pat.size() || pat[pos] != '}') {
                    pos = save;
                    return f;
                }
                ++pos; // consume '}'
                if (pos < pat.size() && pat[pos] == '?') ++pos;
                if ((!unbounded && max_r < min_r) || min_r > kMaxRepeat || (!unbounded && max_r > kMaxRepeat)) {
                    throw JsError("RegExp pattern too complex");
                }

                Frag res = (min_r == 0) ? make_empty() : std::move(f);
                if (min_r == 0) {
                    // Discard initial compiled atom from the fragment chain (still harmless unreachable insts)
                }
                for (std::uint32_t k = 1; k < min_r; ++k) {
                    res = concat(std::move(res), clone_frag(atom_start, atom_end));
                }
                if (unbounded) {
                    Frag tail = (min_r == 0) ? std::move(f) : clone_frag(atom_start, atom_end);
                    const auto sp = emit(NfaInst{NfaOp::Split, 0, tail.start, 0});
                    patch(tail.outs, sp);
                    Frag star{sp, {((static_cast<std::uint32_t>(sp) << 1) | 1u)}};
                    res = (min_r == 0) ? std::move(star) : concat(std::move(res), std::move(star));
                } else {
                    for (std::uint32_t k = min_r; k < max_r; ++k) {
                        Frag opt_atom = (k == 0) ? std::move(f) : clone_frag(atom_start, atom_end);
                        const auto sp = emit(NfaInst{NfaOp::Split, 0, opt_atom.start, 0});
                        Frag opt_frag{sp, join_outs(std::move(opt_atom.outs), {((static_cast<std::uint32_t>(sp) << 1) | 1u)})};
                        res = (min_r == 0 && k == 0) ? std::move(opt_frag) : concat(std::move(res), std::move(opt_frag));
                    }
                }
                return res;
            }
            return f;
        }

        Frag parse_concat() {
            if (pos >= pat.size() || pat[pos] == '|' || pat[pos] == ')') return make_empty();
            Frag f = parse_piece();
            while (pos < pat.size() && pat[pos] != '|' && pat[pos] != ')') {
                f = concat(std::move(f), parse_piece());
            }
            return f;
        }

        Frag parse_alt() {
            Frag f = parse_concat();
            while (pos < pat.size() && pat[pos] == '|') {
                ++pos;
                f = alt(std::move(f), parse_concat());
            }
            return f;
        }
    };

    static NfaProgram compile(std::string_view pat, bool icase) {
        NfaProgram prog{};
        prog.icase = icase;
        prog.insts.reserve(std::min<std::size_t>(pat.size() * 2 + 8, kMaxInsts));
        Compiler c{pat, 0, icase, 0, prog};
        auto frag = c.parse_alt();
        if (c.pos != pat.size()) throw JsError("Invalid RegExp pattern");
        const auto match_pc = c.emit(NfaInst{NfaOp::Match, 0, 0, 0});
        c.patch(frag.outs, match_pc);
        prog.start_pc = frag.start;
        prog.anchored_start = (prog.insts[frag.start].op == NfaOp::AnchorStart);
        // Precompute exact start-byte prefilter for unanchored patterns (strict O(N*M) ReDoS-safe!)
        if (!prog.anchored_start) {
            std::vector<std::uint8_t> vis(prog.insts.size(), 0);
            std::vector<std::uint16_t> stk;
            stk.push_back(prog.start_pc);
            bool ok = true;
            NfaBitset sf{};
            std::vector<std::uint16_t> sstates;
            while (!stk.empty()) {
                const std::uint16_t pc = stk.back();
                stk.pop_back();
                if (vis[pc]) continue;
                vis[pc] = 1;
                const NfaInst& ins = prog.insts[pc];
                switch (ins.op) {
                    case NfaOp::Jmp:
                        stk.push_back(ins.out1);
                        break;
                    case NfaOp::Split:
                        stk.push_back(ins.out2);
                        stk.push_back(ins.out1);
                        break;
                    case NfaOp::Byte:
                        sf.set(ins.byte_val);
                        if (prog.icase && ins.byte_val >= 'a' && ins.byte_val <= 'z') {
                            sf.set(static_cast<std::uint8_t>(ins.byte_val - 'a' + 'A'));
                        }
                        sstates.push_back(pc);
                        break;
                    case NfaOp::Bitset:
                        sf.or_with(prog.bitsets[ins.out2]);
                        sstates.push_back(pc);
                        break;
                    default:
                        // Match / Any / AnchorStart / AnchorEnd / WordBound / NotWordBound -> disable start filter
                        ok = false;
                        break;
                }
                if (!ok) break;
            }
            if (ok && !sstates.empty()) {
                prog.has_start_filter = true;
                prog.start_filter = sf;
                prog.start_states = std::move(sstates);
                int pop = 0;
                std::uint8_t first_b = 0, second_b = 0;
                for (std::size_t w = 0; w < 4; ++w) pop += std::popcount(sf.words[w]);
                if (pop == 1 || pop == 2) {
                    int found = 0;
                    for (int b = 0; b < 256; ++b) {
                        if (sf.test(static_cast<std::uint8_t>(b))) {
                            if (found == 0) first_b = static_cast<std::uint8_t>(b);
                            else second_b = static_cast<std::uint8_t>(b);
                            ++found;
                        }
                    }
                    if (pop == 1) {
                        prog.single_start_mode = 1;
                        prog.single_start_byte = first_b;
                    } else if (first_b >= 'A' && first_b <= 'Z' && second_b == static_cast<std::uint8_t>(first_b + 32)) {
                        prog.single_start_mode = 2;
                        prog.single_start_byte = second_b;
                    }
                }
            }
        }
        return prog;
    }

    [[nodiscard]] std::size_t find_next_start(const std::uint8_t* data, std::size_t pos, std::size_t n) const noexcept {
        if (single_start_mode == 1) {
            const void* hit = std::memchr(data + pos, single_start_byte, n - pos);
            return hit ? static_cast<std::size_t>(static_cast<const std::uint8_t*>(hit) - data) : n;
        }
        if (single_start_mode == 2) {
            const std::uint8_t low = single_start_byte;
#if defined(__aarch64__) || defined(__ARM_NEON)
            const uint8x16_t v_low = vdupq_n_u8(low);
            const uint8x16_t v_20 = vdupq_n_u8(0x20u);
            while (pos + 16 <= n) {
                const uint8x16_t v = vld1q_u8(data + pos);
                const uint8x16_t eq = vceqq_u8(vorrq_u8(v, v_20), v_low);
                if (vmaxvq_u8(eq) != 0) {
                    for (std::size_t k = 0; k < 16; ++k) {
                        if ((data[pos + k] | 0x20u) == low) return pos + k;
                    }
                }
                pos += 16;
            }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
            const __m128i v_low = _mm_set1_epi8(static_cast<char>(low));
            const __m128i v_20 = _mm_set1_epi8(0x20);
            while (pos + 16 <= n) {
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
                const int mask = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_or_si128(v, v_20), v_low));
                if (mask != 0) return pos + static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(mask)));
                pos += 16;
            }
#endif
            while (pos < n && (data[pos] | 0x20u) != low) ++pos;
            return pos;
        }
        while (pos < n && !start_filter.test(data[pos])) ++pos;
        return pos;
    }

    [[nodiscard]] bool search(std::string_view input, RuntimeLimits* lim) const {
        struct Scratch {
            std::vector<std::uint16_t> curr;
            std::vector<std::uint16_t> next;
            std::vector<std::uint16_t> eps;
            std::vector<std::uint32_t> seen_gen;
            std::uint32_t gen = 1;
        };
        thread_local Scratch sc;
        const std::size_t n_insts = insts.size();
        if (sc.seen_gen.size() < n_insts) sc.seen_gen.assign(n_insts, 0);
        sc.curr.clear();
        sc.next.clear();

        auto next_gen = [&]() noexcept -> std::uint32_t {
            if (++sc.gen == 0) {
                std::fill(sc.seen_gen.begin(), sc.seen_gen.end(), 0u);
                sc.gen = 1;
            }
            return sc.gen;
        };

        const std::size_t n = input.size();
        const auto* data = reinterpret_cast<const std::uint8_t*>(input.data());
        bool matched = false;

        auto add_closure = [&](std::vector<std::uint16_t>& dst, std::uint16_t start, std::size_t pos, std::uint32_t g) noexcept {
            sc.eps.clear();
            sc.eps.push_back(start);
            while (!sc.eps.empty()) {
                const std::uint16_t pc = sc.eps.back();
                sc.eps.pop_back();
                if (sc.seen_gen[pc] == g) continue;
                sc.seen_gen[pc] = g;
                const NfaInst& ins = insts[pc];
                switch (ins.op) {
                    case NfaOp::Match:
                        matched = true;
                        return;
                    case NfaOp::Jmp:
                        sc.eps.push_back(ins.out1);
                        break;
                    case NfaOp::Split:
                        sc.eps.push_back(ins.out2);
                        sc.eps.push_back(ins.out1);
                        break;
                    case NfaOp::AnchorStart:
                        if (pos == 0) sc.eps.push_back(ins.out1);
                        break;
                    case NfaOp::AnchorEnd:
                        if (pos == n) sc.eps.push_back(ins.out1);
                        break;
                    case NfaOp::WordBound: {
                        const bool prev_w = (pos > 0) && nfa_is_word_byte(data[pos - 1]);
                        const bool cur_w = (pos < n) && nfa_is_word_byte(data[pos]);
                        if (prev_w != cur_w) sc.eps.push_back(ins.out1);
                        break;
                    }
                    case NfaOp::NotWordBound: {
                        const bool prev_w = (pos > 0) && nfa_is_word_byte(data[pos - 1]);
                        const bool cur_w = (pos < n) && nfa_is_word_byte(data[pos]);
                        if (prev_w == cur_w) sc.eps.push_back(ins.out1);
                        break;
                    }
                    default:
                        dst.push_back(pc);
                        break;
                }
            }
        };

        bool at_start_only = false;
        if (has_start_filter) {
            sc.curr.assign(start_states.begin(), start_states.end());
            at_start_only = true;
        } else {
            std::uint32_t cur_g = next_gen();
            add_closure(sc.curr, start_pc, 0, cur_g);
            if (matched) return true;
        }

        for (std::size_t pos = 0; pos < n; ++pos) {
            if (has_start_filter && at_start_only) {
                const std::size_t next_pos = find_next_start(data, pos, n);
                if (lim != nullptr && ((next_pos >> 6) != (pos >> 6))) lim->tick(0);
                if (next_pos >= n) return false;
                pos = next_pos;
            } else if (lim != nullptr && (pos & 63u) == 63u) [[unlikely]] {
                lim->tick(0);
            }
            const std::uint8_t raw = data[pos];
            const std::uint8_t folded = icase ? kAsciiLowerLut[raw] : raw;
            sc.next.clear();
            const std::uint32_t ng = next_gen();

            for (std::uint16_t pc : sc.curr) {
                const NfaInst& ins = insts[pc];
                bool ok = false;
                if (ins.op == NfaOp::Byte) {
                    ok = (folded == ins.byte_val);
                } else if (ins.op == NfaOp::Bitset) {
                    ok = bitsets[ins.out2].test(raw);
                } else if (ins.op == NfaOp::Any) {
                    ok = (raw != '\n' && raw != '\r');
                }
                if (ok) {
                    add_closure(sc.next, ins.out1, pos + 1, ng);
                    if (matched) return true;
                }
            }
            if (has_start_filter && sc.next.empty()) {
                sc.curr.assign(start_states.begin(), start_states.end());
                at_start_only = true;
                continue;
            }
            if (!anchored_start) {
                add_closure(sc.next, start_pc, pos + 1, ng);
                if (matched) return true;
            } else if (sc.next.empty()) {
                return false;
            }
            at_start_only = false;
            sc.curr.swap(sc.next);
        }
        return false;
    }
};

struct FastRegExp {
    struct Branch {
        std::string needle;
        bool anchor_start = false;
        bool anchor_end = false;
        std::uint8_t first_mask = 0;
    };
    std::string source;
    bool icase = false;
    bool use_fast_alts = false;
    std::vector<Branch> branches;
    NfaProgram nfa;

    [[nodiscard]] bool test(std::string_view input, RuntimeLimits* lim = nullptr) const {
        if (use_fast_alts) [[likely]] {
            if (!icase) {
                for (const auto& b : branches) {
                    if (b.anchor_start && b.anchor_end) {
                        if (input == b.needle) return true;
                    } else if (b.anchor_start) {
                        if (input.starts_with(b.needle)) return true;
                    } else if (b.anchor_end) {
                        if (input.ends_with(b.needle)) return true;
                    } else {
                        if (b.needle.empty() || input.find(b.needle) != std::string_view::npos) return true;
                    }
                }
                return false;
            }
            for (const auto& b : branches) {
                if (b.anchor_start && b.anchor_end) {
                    if (ascii_ci_equals(input, b.needle)) return true;
                } else if (b.anchor_start) {
                    if (input.size() >= b.needle.size() && ascii_ci_equals(input.substr(0, b.needle.size()), b.needle)) return true;
                } else if (b.anchor_end) {
                    if (input.size() >= b.needle.size() && ascii_ci_equals(input.substr(input.size() - b.needle.size()), b.needle)) return true;
                } else {
                    if (ascii_ci_contains(input, b.needle, b.first_mask)) return true;
                }
            }
            return false;
        }
        return nfa.search(input, lim);
    }

    static std::shared_ptr<const FastRegExp> compile(std::string_view pat, bool icase) {
        auto re = std::make_shared<FastRegExp>();
        re->source.assign(pat);
        re->icase = icase;

        bool can_fast = true;
        std::vector<Branch> brs;
        std::size_t pos = 0;
        while (pos <= pat.size()) {
            // Scan to next unescaped '|'
            std::size_t bar = std::string_view::npos;
            for (std::size_t i = pos; i < pat.size(); ++i) {
                if (pat[i] == '\\') { ++i; continue; }
                if (pat[i] == '|') { bar = i; break; }
            }
            std::string_view part = (bar == std::string_view::npos) ? pat.substr(pos) : pat.substr(pos, bar - pos);
            Branch b{};
            if (!part.empty() && part.front() == '^') { b.anchor_start = true; part.remove_prefix(1); }
            if (!part.empty() && part.back() == '$') {
                // Only treat trailing '$' as anchor if NOT escaped by an odd number of backslashes!
                std::size_t bs_cnt = 0;
                for (std::size_t k = part.size() - 1; k > 0 && part[k - 1] == '\\'; --k) ++bs_cnt;
                if ((bs_cnt & 1uz) == 0uz) {
                    b.anchor_end = true;
                    part.remove_suffix(1);
                }
            }
            b.needle.reserve(part.size());
            for (std::size_t i = 0; i < part.size(); ++i) {
                const unsigned char ch = static_cast<unsigned char>(part[i]);
                if (ch == '\\') {
                    if (i + 1 >= part.size()) { can_fast = false; break; }
                    const unsigned char nc = static_cast<unsigned char>(part[++i]);
                    unsigned char lit = 0;
                    if (nc == 'n') lit = '\n';
                    else if (nc == 'r') lit = '\r';
                    else if (nc == 't') lit = '\t';
                    else if (nc == '.' || nc == '/' || nc == '-' || nc == '\\' || nc == '(' || nc == ')' ||
                             nc == '[' || nc == ']' || nc == '{' || nc == '}' || nc == '+' || nc == '*' ||
                             nc == '?' || nc == '^' || nc == '$' || nc == '|' || nc == ':' || nc == '_' ||
                             nc == ',' || nc == ';' || nc == '!' || nc == '@' || nc == '#' || nc == '%' ||
                             nc == '&' || nc == '=' || nc == '~' || nc == '\'' || nc == '"' || nc == '`' ||
                             nc == '<' || nc == '>') {
                        lit = nc;
                    } else {
                        can_fast = false;
                        break;
                    }
                    b.needle.push_back(static_cast<char>(icase ? kAsciiLowerLut[lit] : lit));
                    continue;
                }
                if (ch == '.' || ch == '+' || ch == '*' || ch == '?' ||
                    ch == '(' || ch == ')' || ch == '[' || ch == ']' || ch == '{' || ch == '}' ||
                    ch == '^' || ch == '$' || (icase && ch >= 0x80u)) {
                    can_fast = false;
                    break;
                }
                b.needle.push_back(static_cast<char>(icase ? kAsciiLowerLut[ch] : ch));
            }
            if (!can_fast) break;
            if (icase && !b.needle.empty()) {
                const auto c0 = static_cast<unsigned char>(b.needle[0]);
                b.first_mask = (c0 >= 'a' && c0 <= 'z') ? 0x20u : 0x00u;
            }
            brs.push_back(std::move(b));
            if (bar == std::string_view::npos) break;
            pos = bar + 1;
        }

        if (can_fast) {
            re->use_fast_alts = true;
            re->branches = std::move(brs);
            return re;
        }
        re->nfa = NfaProgram::compile(pat, icase);
        return re;
    }
};

[[nodiscard]] inline std::uint64_t js_hash_str(std::string_view sv) noexcept {
    const auto h = static_cast<std::uint64_t>(TransparentStringHash{}(sv));
    return h ? h : 1ULL;
}

[[nodiscard]] std::shared_ptr<const FastRegExp> get_cached_regexp(std::string_view pat, bool icase) {
    struct Entry {
        std::uint64_t hash = 0;
        bool icase = false;
        std::shared_ptr<const FastRegExp> re;
    };
    thread_local std::array<Entry, 64> cache{};
    const std::uint64_t h = js_hash_str(pat) ^ (icase ? 0x9E3779B97F4A7C15ULL : 0ULL);
    Entry& e = cache[h & 63u];
    if (e.hash == h && e.icase == icase && e.re && e.re->source == pat) [[likely]] {
        return e.re;
    }
    auto compiled = FastRegExp::compile(pat, icase);
    e.hash = h;
    e.icase = icase;
    e.re = compiled;
    return compiled;
}

using NativeFnPtr = JsVal(*)(RuntimeLimits&, std::span<const JsVal>);

struct JsFn {
    const JsProto* proto = nullptr;
    std::vector<JsVal*> upvals;
    NativeFnPtr native_ptr = nullptr;
    std::function<JsVal(RuntimeLimits&, std::span<const JsVal>)> native_closure;
};

struct JsObj {
    static constexpr std::uint32_t kEmptyBucket = 0xFFFFFFFFu;
    bool frozen = false;
    std::vector<std::pair<std::string, JsVal>> props;
    std::vector<std::uint64_t> prop_hashes;
    std::vector<std::uint32_t> hash_buckets;
    std::shared_ptr<const FastRegExp> regex_data;

    void rehash(std::size_t cap) {
        hash_buckets.assign(cap, kEmptyBucket);
        const std::size_t mask = cap - 1;
        if (prop_hashes.size() < props.size()) {
            prop_hashes.resize(props.size());
            for (std::size_t i = 0; i < props.size(); ++i) {
                prop_hashes[i] = js_hash_str(props[i].first);
            }
        }
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(props.size()); ++i) {
            std::size_t slot = static_cast<std::size_t>(prop_hashes[i]) & mask;
            while (hash_buckets[slot] != kEmptyBucket) slot = (slot + 1) & mask;
            hash_buckets[slot] = i;
        }
    }

    [[nodiscard]] std::size_t find_idx(std::string_view k) const noexcept {
        if (hash_buckets.empty()) [[likely]] {
            for (std::size_t i = 0; i < props.size(); ++i) {
                if (props[i].first == k) return i;
            }
            return std::string_view::npos;
        }
        const std::uint64_t h = js_hash_str(k);
        const std::size_t mask = hash_buckets.size() - 1;
        std::size_t slot = static_cast<std::size_t>(h) & mask;
        for (;;) {
            const std::uint32_t idx = hash_buckets[slot];
            if (idx == kEmptyBucket) return std::string_view::npos;
            if (prop_hashes[idx] == h && props[idx].first == k) return idx;
            slot = (slot + 1) & mask;
        }
    }

    [[nodiscard]] bool has_own(std::string_view k) const noexcept {
        if (find_idx(k) != std::string_view::npos) return true;
        if (regex_data && (k == "source" || k == "test")) return true;
        return false;
    }
    [[nodiscard]] JsVal get(std::string_view k) const;
    void set(std::string_view k, JsVal val) {
        if (frozen) [[unlikely]] throw JsError("Cannot modify frozen object");
        if (hash_buckets.empty()) {
            for (auto& [pk, pv] : props) {
                if (pk == k) { pv = val; return; }
            }
            props.emplace_back(std::string(k), val);
            if (props.size() > 8) rehash(32);
            return;
        }
        const std::uint64_t h = js_hash_str(k);
        const std::size_t mask = hash_buckets.size() - 1;
        std::size_t slot = static_cast<std::size_t>(h) & mask;
        for (;;) {
            const std::uint32_t idx = hash_buckets[slot];
            if (idx == kEmptyBucket) break;
            if (prop_hashes[idx] == h && props[idx].first == k) {
                props[idx].second = val;
                return;
            }
            slot = (slot + 1) & mask;
        }
        const auto new_idx = static_cast<std::uint32_t>(props.size());
        props.emplace_back(std::string(k), val);
        prop_hashes.push_back(h);
        if ((props.size() * 10) >= (hash_buckets.size() * 7)) {
            rehash(hash_buckets.size() * 2);
        } else {
            hash_buckets[slot] = new_idx;
        }
    }
};

struct JsArr {
    bool frozen = false;
    std::vector<JsVal> items;
};

struct JsArena {
    template <typename T, std::size_t SlabSize>
    struct SlabPool {
        struct Slab { std::array<T, SlabSize> items{}; };
        std::vector<std::unique_ptr<Slab>> slabs;
        std::size_t used = 0;

        T* alloc_raw() {
            const std::size_t s = used / SlabSize;
            const std::size_t o = used % SlabSize;
            if (s >= slabs.size()) [[unlikely]] {
                slabs.push_back(std::make_unique<Slab>());
            }
            ++used;
            return &slabs[s]->items[o];
        }

        void reset() noexcept {
            if (slabs.size() > 1) slabs.resize(1);
            used = 0;
        }
    };

    SlabPool<JsObj, 64> objs;
    SlabPool<JsArr, 64> arrs;
    SlabPool<JsFn, 64> fns;
    SlabPool<JsVal, 128> boxes;
    SlabPool<std::string, 128> strings;
    std::size_t active_depth = 0;

    JsObj* new_obj(std::size_t reserve_props = 0) {
        JsObj* o = objs.alloc_raw();
        o->frozen = false;
        o->props.clear();
        o->prop_hashes.clear();
        o->hash_buckets.clear();
        if (reserve_props > o->props.capacity()) o->props.reserve(reserve_props);
        o->regex_data.reset();
        return o;
    }

    JsArr* new_arr(std::size_t reserve_items = 0) {
        JsArr* a = arrs.alloc_raw();
        a->frozen = false;
        a->items.clear();
        if (reserve_items > a->items.capacity()) a->items.reserve(reserve_items);
        return a;
    }

    JsFn* new_fn(const JsProto* proto = nullptr, NativeFnPtr native_ptr = nullptr) {
        JsFn* f = fns.alloc_raw();
        f->proto = proto;
        f->upvals.clear();
        f->native_ptr = native_ptr;
        f->native_closure = {};
        return f;
    }

    JsVal* new_box(JsVal init = JsVal{}) {
        JsVal* b = boxes.alloc_raw();
        *b = init;
        return b;
    }

    const std::string* new_string(std::string_view sv) {
        std::string* s = strings.alloc_raw();
        s->assign(sv.data(), sv.size());
        return s;
    }

    const std::string* new_string(const char* cstr) {
        return new_string(std::string_view(cstr));
    }

    const std::string* new_string(std::string&& str) {
        std::string* s = strings.alloc_raw();
        *s = std::move(str);
        return s;
    }

    void reset() noexcept {
        if (!objs.slabs.empty()) {
            const std::size_t n = std::min<std::size_t>(objs.used, 64);
            for (std::size_t i = 0; i < n; ++i) {
                auto& o = objs.slabs[0]->items[i];
                if (o.props.capacity() > 64) {
                    std::vector<std::pair<std::string, JsVal>>().swap(o.props);
                    std::vector<std::uint64_t>().swap(o.prop_hashes);
                    std::vector<std::uint32_t>().swap(o.hash_buckets);
                } else {
                    o.props.clear();
                    o.prop_hashes.clear();
                    o.hash_buckets.clear();
                }
                o.regex_data.reset();
                o.frozen = false;
            }
        }
        if (!arrs.slabs.empty()) {
            const std::size_t n = std::min<std::size_t>(arrs.used, 64);
            for (std::size_t i = 0; i < n; ++i) {
                auto& a = arrs.slabs[0]->items[i];
                if (a.items.capacity() > 256) std::vector<JsVal>().swap(a.items);
                else a.items.clear();
                a.frozen = false;
            }
        }
        if (!fns.slabs.empty()) {
            const std::size_t n = std::min<std::size_t>(fns.used, 64);
            for (std::size_t i = 0; i < n; ++i) {
                auto& f = fns.slabs[0]->items[i];
                f.native_closure = {};
                if (f.upvals.capacity() > 64) std::vector<JsVal*>().swap(f.upvals);
                else f.upvals.clear();
            }
        }
        if (!strings.slabs.empty()) {
            const std::size_t n = std::min<std::size_t>(strings.used, 128);
            for (std::size_t i = 0; i < n; ++i) {
                auto& s = strings.slabs[0]->items[i];
                if (s.capacity() > 1024) std::string().swap(s);
            }
        }
        objs.reset();
        arrs.reset();
        fns.reset();
        boxes.reset();
        strings.reset();
    }
};

inline JsArena& tls_js_arena() {
    thread_local JsArena arena;
    return arena;
}

struct JsArenaScope {
    JsArena& arena;
    JsArenaScope() : arena(tls_js_arena()) { ++arena.active_depth; }
    ~JsArenaScope() {
        if (--arena.active_depth == 0) arena.reset();
    }
};

JsVal JsObj::get(std::string_view k) const {
    if (const std::size_t idx = find_idx(k); idx != std::string_view::npos) {
        return props[idx].second;
    }
    if (regex_data) {
        if (k == "source") return JsVal{&regex_data->source};
        if (k == "test") {
            JsFn* tf = tls_js_arena().new_fn();
            auto re = regex_data;
            tf->native_closure = [re = std::move(re)](RuntimeLimits& l, std::span<const JsVal> ta) -> JsVal {
                if (ta.empty()) { l.tick(0); return JsVal{re->test({}, &l)}; }
                if (ta[0].is_str()) {
                    const auto& s = ta[0].as_str_unchecked();
                    if (s.size() > 16384) throw JsError("RegExp input too long");
                    l.tick(s.size());
                    return JsVal{re->test(s, &l)};
                }
                std::string s = ta[0].to_str();
                if (s.size() > 16384) throw JsError("RegExp input too long");
                l.tick(s.size());
                return JsVal{re->test(s, &l)};
            };
            return JsVal{tf};
        }
    }
    return JsVal{};
}

// =============================================================================
// Bytecode Instruction Set & Compiled Function Prototype (JsProto)
// =============================================================================
enum class MethodId : std::uint8_t {
    None = 0,
    Trim, ToLowerCase, ToUpperCase, StartsWith, EndsWith, Includes, IndexOf,
    Slice, Substring, Replace, ReplaceAll, Split,
    Join, Push, Map, Filter, Every,
    Test, Length,
};

[[nodiscard]] MethodId resolve_method_id(std::string_view name) noexcept {
    if (name == "trim") return MethodId::Trim;
    if (name == "test") return MethodId::Test;
    if (name == "length") return MethodId::Length;
    if (name == "push") return MethodId::Push;
    if (name == "map") return MethodId::Map;
    if (name == "filter") return MethodId::Filter;
    if (name == "replaceAll") return MethodId::ReplaceAll;
    if (name == "replace") return MethodId::Replace;
    if (name == "split") return MethodId::Split;
    if (name == "join") return MethodId::Join;
    if (name == "slice") return MethodId::Slice;
    if (name == "substring") return MethodId::Substring;
    if (name == "includes") return MethodId::Includes;
    if (name == "indexOf") return MethodId::IndexOf;
    if (name == "startsWith") return MethodId::StartsWith;
    if (name == "endsWith") return MethodId::EndsWith;
    if (name == "toLowerCase") return MethodId::ToLowerCase;
    if (name == "toUpperCase") return MethodId::ToUpperCase;
    if (name == "every") return MethodId::Every;
    return MethodId::None;
}

constexpr std::uint16_t kNoSlot = 0xFFFFu;
constexpr std::size_t kNoPc = std::numeric_limits<std::size_t>::max();

enum class Op : std::uint8_t {
    LoadUndef, LoadNull, LoadBool, LoadK, Move,
    GetGlobal,       // R[a] = stdlib.get(names[b]) or throw ReferenceError
    TypeofGlobal,    // R[a] = typeof(stdlib.try_get(names[b])) (never throws!)
    ThrowConst,      // throw TypeError: Assignment to constant variable
    ThrowRef,        // throw ReferenceError in strict mode: names[a]

    NewBox,          // boxes[a] = make_shared<JsVal>(b == kNoSlot ? undef : R[b])
    LoadBox,         // R[a] = *boxes[b]
    StoreBox,        // *boxes[a] = R[b]
    GetUpval,        // R[a] = *upvals[b]
    SetUpval,        // *upvals[a] = R[b]

    NewObj,          // R[a] = new JsObj (reserve b)
    NewArr,          // R[a] = new JsArr (reserve b)
    ArrPushReg,      // arr(R[a]).push(R[b])
    GetProp,         // R[a] = get_prop(R[b], names[c], flags=opt)
    SetProp,         // set_prop(R[a], names[b], R[c])
    GetIdx,          // R[a] = get_idx(R[b], R[c])

    Add, Sub, Mul, Div, Mod,
    AddK, SubK, MulK, ModK, // R[a] = R[b] op K[c] (fast numeric const ops)
    IncLocal,        // R[a] = old; R[b] = old + 1 (or -1 if flags==1) (postfix ++/--)

    Not, Neg, Pos, Typeof,

    Eq, Neq, Lt, Le, Gt, Ge,
    EqK, LeK,        // R[a] = R[b] == K[c] / R[b] <= K[c]

    Jmp, JmpFalse, JmpTrue, JmpNullish, JmpNotNullish, JmpNotUndef,

    ForOfPrep,       // R[a]=seq(verify arr), R[a+1]=0.0; if empty pc += sbx
    ForOfNext,       // R[a+2]=arr[idx++]; if done pc += sbx
    ForInPrep,       // R[a]=obj, R[a+1]=0.0; if !obj or empty pc += sbx
    ForInNext,       // R[a+2]=obj.props[idx++].first; if done pc += sbx

    Closure,         // R[a] = make closure(sub_protos[b])
    Call,            // call R[a](R[a+1..a+b]) -> R[a] (c unused)
    CallMethod,      // R[a] = method(R[a], names[b], R[a+1..a+c], flags=MethodId) (opt in high bit of flags!)
    Return,          // return R[a] (or undef if b == 0)
    ExportDefault,   // *out_export = R[a]

    EnterTry,        // push TryDesc[a] onto active tries
    LeaveTry,        // pop top try
    LeaveTryFinally, // mark top try in_finally=true, pending=None, jump to finally_pc
    EndFinally,      // pop top try and execute pending action (None/Jump/Return/Throw)
    ExitViaTry,      // unwind a tries for break/continue -> sbx target_pc
    JmpNeqK,         // if (!js_strict_eq(R[a], K[b])) pc += int16_t(c)
    JmpGtK,          // if (!(R[a] <= K[b])) pc += int16_t(c)
    JmpModNeq0,      // if (js_fmod(R[a], K[b]) != 0.0) pc += int16_t(c)
    ForIncLeK,       // R[a] += 1; if (flags ? R[a] < K[b] : R[a] <= K[b]) pc += int16_t(c)
    Throw,           // throw JsError(R[a].to_str())
};

struct Instr {
    Op op = Op::LoadUndef;
    std::uint8_t flags = 0;
    std::uint16_t a = 0;
    std::uint16_t b = 0;
    std::uint16_t c = 0;

    [[nodiscard]] inline std::int32_t sbx() const noexcept {
        return static_cast<std::int32_t>((static_cast<std::uint32_t>(c) << 16) | b);
    }
    inline void set_sbx(std::int32_t v) noexcept {
        const auto u = static_cast<std::uint32_t>(v);
        b = static_cast<std::uint16_t>(u & 0xFFFFu);
        c = static_cast<std::uint16_t>(u >> 16);
    }
};
static_assert(sizeof(Instr) == 8);

struct UpvalDesc {
    bool from_box = false;
    std::uint16_t idx = 0;
};

struct TryDesc {
    std::size_t catch_pc = kNoPc;
    std::size_t finally_pc = kNoPc;
    std::uint16_t catch_slot = kNoSlot;
    bool catch_boxed = false;
};

struct JsFastModK {
    std::uint64_t c = 0;
    std::uint32_t d = 0;
};

[[nodiscard]] inline JsFastModK make_js_fastmod_k(const JsVal& v) noexcept {
    if (v.is_num()) {
        const double rd = v.as_num_unchecked();
        if (rd >= 2.0 && rd <= 2147483647.0) {
            const auto d = static_cast<std::uint32_t>(rd);
            if (static_cast<double>(d) == rd) {
                return JsFastModK{(~0ULL / d) + 1ULL, d};
            }
        }
    }
    return JsFastModK{};
}

struct JsProto {
    std::vector<Instr> code;
    std::vector<JsVal> consts;
    std::vector<JsFastModK> const_fastmod;
    std::deque<std::string> const_strings;
    std::vector<std::string> names;
    std::vector<std::shared_ptr<const JsProto>> sub_protos;
    std::vector<UpvalDesc> upval_descs;
    std::vector<TryDesc> try_descs;
    std::uint16_t num_params = 0;
    std::uint16_t max_regs = 0;
    std::uint16_t num_boxes = 0;
};

// =============================================================================
// AST, Lexer & Parser (identical ES Module subset grammar)
// =============================================================================
struct Stmt;
struct Expr;
using StmtPtr = std::shared_ptr<Stmt>;
using ExprPtr = std::shared_ptr<Expr>;

enum class TokKind : std::uint8_t {
    Eof, Ident, Num, Str, Punct, KwExport, KwDefault, KwConst, KwLet, KwVar, KwFunction,
    KwAsync, KwAwait, KwReturn, KwIf, KwElse, KwFor, KwWhile, KwDo, KwOf, KwIn,
    KwBreak, KwContinue, KwTry, KwCatch, KwFinally, KwThrow, KwNew, KwTypeof, KwTrue, KwFalse, KwNull
};

struct Tok {
    TokKind kind = TokKind::Eof;
    std::string text;
    double num = 0.0;
};

std::vector<Tok> tokenize(std::string_view src) {
    std::vector<Tok> out;
    out.reserve(src.size() / 4 + 8);
    std::size_t i = 0;
    const std::size_t n = src.size();

    while (i < n) {
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { ++i; continue; }
        if (i + 1 < n && c == '/' && src[i + 1] == '/') {
            i += 2;
            while (i < n && src[i] != '\n') ++i;
            continue;
        }
        if (i + 1 < n && c == '/' && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) ++i;
            if (i + 1 >= n) throw JsError("Unterminated comment");
            i += 2;
            continue;
        }
        if (c == '`') {
            ++i;
            out.push_back(Tok{TokKind::Punct, "(", 0.0});
            bool first_part = true;
            std::string seg;
            auto emit_seg = [&]() {
                if (!first_part) out.push_back(Tok{TokKind::Punct, "+", 0.0});
                out.push_back(Tok{TokKind::Str, seg, 0.0});
                seg.clear();
                first_part = false;
            };
            while (i < n && src[i] != '`') {
                if (src[i] == '\\' && i + 1 < n) {
                    ++i;
                    char e = src[i++];
                    if (e == 'n') seg.push_back('\n');
                    else if (e == 'r') seg.push_back('\r');
                    else if (e == 't') seg.push_back('\t');
                    else seg.push_back(e);
                } else if (i + 1 < n && src[i] == '$' && src[i + 1] == '{') {
                    emit_seg();
                    i += 2;
                    int depth = 1;
                    std::size_t estart = i;
                    while (i < n && depth > 0) {
                        if (src[i] == '{') ++depth;
                        else if (src[i] == '}') --depth;
                        if (depth > 0) ++i;
                    }
                    if (depth != 0) throw JsError("Unterminated template expression");
                    auto sub_toks = tokenize(src.substr(estart, i - estart));
                    if (!sub_toks.empty() && sub_toks.back().kind == TokKind::Eof) sub_toks.pop_back();
                    out.push_back(Tok{TokKind::Punct, "+", 0.0});
                    out.push_back(Tok{TokKind::Punct, "(", 0.0});
                    for (auto& st : sub_toks) out.push_back(std::move(st));
                    out.push_back(Tok{TokKind::Punct, ")", 0.0});
                    ++i;
                } else {
                    seg.push_back(src[i++]);
                }
            }
            if (i >= n) throw JsError("Unterminated template literal");
            ++i;
            if (!seg.empty() || first_part) emit_seg();
            out.push_back(Tok{TokKind::Punct, ")", 0.0});
            continue;
        }
        if (c == '\'' || c == '"') {
            char quote = c;
            ++i;
            std::string s;
            while (i < n && src[i] != quote) {
                if (src[i] == '\\') {
                    ++i;
                    if (i >= n) throw JsError("Unterminated string escape");
                    switch (src[i]) {
                        case 'n': s.push_back('\n'); break;
                        case 'r': s.push_back('\r'); break;
                        case 't': s.push_back('\t'); break;
                        case '\\': s.push_back('\\'); break;
                        case '\'': s.push_back('\''); break;
                        case '"': s.push_back('"'); break;
                        default: s.push_back(src[i]); break;
                    }
                    ++i;
                } else {
                    s.push_back(src[i++]);
                }
            }
            if (i >= n) throw JsError("Unterminated string literal");
            ++i;
            out.push_back(Tok{TokKind::Str, std::move(s), 0.0});
            continue;
        }
        if (c >= '0' && c <= '9') {
            std::size_t start = i;
            while (i < n && ((src[i] >= '0' && src[i] <= '9') || src[i] == '.')) ++i;
            std::string num_s(src.substr(start, i - start));
            char* ep = nullptr;
            double dv = std::strtod(num_s.c_str(), &ep);
            if (!ep || *ep != '\0') throw JsError("Invalid number");
            out.push_back(Tok{TokKind::Num, std::move(num_s), dv});
            continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$') {
            std::size_t start = i;
            while (i < n && ((src[i] >= 'a' && src[i] <= 'z') || (src[i] >= 'A' && src[i] <= 'Z') ||
                             (src[i] >= '0' && src[i] <= '9') || src[i] == '_' || src[i] == '$')) ++i;
            std::string id(src.substr(start, i - start));
            if (id == "eval" || id == "Function" || id == "import") {
                throw JsError("Dynamic compilation or external import forbidden");
            }
            TokKind k = TokKind::Ident;
            if (id == "export") k = TokKind::KwExport;
            else if (id == "default") k = TokKind::KwDefault;
            else if (id == "const") k = TokKind::KwConst;
            else if (id == "let") k = TokKind::KwLet;
            else if (id == "var") k = TokKind::KwVar;
            else if (id == "function") k = TokKind::KwFunction;
            else if (id == "async") k = TokKind::KwAsync;
            else if (id == "await") k = TokKind::KwAwait;
            else if (id == "return") k = TokKind::KwReturn;
            else if (id == "if") k = TokKind::KwIf;
            else if (id == "else") k = TokKind::KwElse;
            else if (id == "for") k = TokKind::KwFor;
            else if (id == "while") k = TokKind::KwWhile;
            else if (id == "do") k = TokKind::KwDo;
            else if (id == "of") k = TokKind::KwOf;
            else if (id == "in") k = TokKind::KwIn;
            else if (id == "break") k = TokKind::KwBreak;
            else if (id == "continue") k = TokKind::KwContinue;
            else if (id == "try") k = TokKind::KwTry;
            else if (id == "catch") k = TokKind::KwCatch;
            else if (id == "finally") k = TokKind::KwFinally;
            else if (id == "throw") k = TokKind::KwThrow;
            else if (id == "new") k = TokKind::KwNew;
            else if (id == "typeof") k = TokKind::KwTypeof;
            else if (id == "true") k = TokKind::KwTrue;
            else if (id == "false") k = TokKind::KwFalse;
            else if (id == "null") k = TokKind::KwNull;
            out.push_back(Tok{k, std::move(id), 0.0});
            continue;
        }
        if (i + 2 < n) {
            std::string_view tri = src.substr(i, 3);
            if (tri == "===" || tri == "!==") {
                out.push_back(Tok{TokKind::Punct, std::string(tri), 0.0});
                i += 3;
                continue;
            }
        }
        if (i + 1 < n) {
            std::string_view two = src.substr(i, 2);
            if (two == "=>" || two == "==" || two == "!=" || two == "<=" || two == ">=" ||
                two == "&&" || two == "||" || two == "+=" || two == "-=" ||
                two == "++" || two == "--" || two == "??" || two == "?.") {
                out.push_back(Tok{TokKind::Punct, std::string(two), 0.0});
                i += 2;
                continue;
            }
        }
        out.push_back(Tok{TokKind::Punct, std::string(1, c), 0.0});
        ++i;
    }
    out.push_back(Tok{TokKind::Eof, "", 0.0});
    return out;
}

struct Expr {
    enum class Kind : std::uint8_t {
        Lit, Ident, ObjLit, ArrLit, FnExpr, Member, OptMember, Index, Call, Unary, Binary, Cond, Assign, Postfix
    } kind = Kind::Lit;
    JsAstLit lit;
    std::string text;
    ExprPtr a, b, c;
    std::vector<ExprPtr> list;
    std::vector<std::pair<std::string, ExprPtr>> obj_entries;
    std::vector<std::pair<std::string, ExprPtr>> fn_params;
    std::vector<StmtPtr> fn_body;
};

struct Stmt {
    enum class Kind : std::uint8_t {
        Block, VarDecl, ExprStmt, ReturnStmt, IfStmt, WhileStmt, DoWhileStmt, ForClassicStmt,
        ForOfStmt, ForInStmt, BreakStmt, ContinueStmt, TryStmt, ThrowStmt, ExportDefault
    } kind = Kind::ExprStmt;
    bool is_const = false;
    std::string name;
    ExprPtr expr;
    ExprPtr expr2;
    StmtPtr init_s, then_s, else_s, finally_s;
    std::vector<StmtPtr> block;
};

class JsParser {
public:
    explicit JsParser(std::vector<Tok> toks) : toks_(std::move(toks)) {}

    std::vector<StmtPtr> parse_module() {
        std::vector<StmtPtr> stmts;
        while (peek().kind != TokKind::Eof) {
            if (eat_punct(";")) continue;
            stmts.push_back(parse_stmt());
        }
        return stmts;
    }

private:
    std::vector<Tok> toks_;
    std::size_t p_ = 0;

    const Tok& peek(std::size_t off = 0) const {
        return (p_ + off < toks_.size()) ? toks_[p_ + off] : toks_.back();
    }
    const Tok& next() { return toks_[p_ < toks_.size() - 1 ? p_++ : p_]; }
    bool eat_punct(std::string_view s) {
        if (peek().kind == TokKind::Punct && peek().text == s) { ++p_; return true; }
        return false;
    }
    void req_punct(std::string_view s) {
        if (!eat_punct(s)) throw JsError(std::format("Expected '{}', got '{}'", s, peek().text));
    }
    void eat_semi() { (void)eat_punct(";"); }

    std::vector<std::pair<std::string, ExprPtr>> parse_param_list() {
        req_punct("(");
        std::vector<std::pair<std::string, ExprPtr>> params;
        if (!eat_punct(")")) {
            while (true) {
                if (peek().kind != TokKind::Ident) throw JsError("Expected parameter name");
                std::string pname = next().text;
                ExprPtr def_expr;
                if (eat_punct("=")) def_expr = parse_expr();
                params.emplace_back(std::move(pname), std::move(def_expr));
                if (eat_punct(")")) break;
                req_punct(",");
            }
        }
        return params;
    }

    StmtPtr parse_stmt() {
        const auto& t = peek();
        if (t.kind == TokKind::Punct && t.text == "{") {
            ++p_;
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Block;
            while (!eat_punct("}")) {
                if (peek().kind == TokKind::Eof) throw JsError("Unterminated block");
                if (eat_punct(";")) continue;
                s->block.push_back(parse_stmt());
            }
            return s;
        }
        if (t.kind == TokKind::KwExport) {
            ++p_;
            if (peek().kind != TokKind::KwDefault) throw JsError("Only 'export default' is supported");
            ++p_;
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ExportDefault;
            s->expr = parse_expr();
            eat_semi();
            return s;
        }
        if (t.kind == TokKind::KwConst || t.kind == TokKind::KwLet || t.kind == TokKind::KwVar) {
            bool is_c = (t.kind == TokKind::KwConst);
            ++p_;
            if (peek().kind != TokKind::Ident) throw JsError("Expected variable name");
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::VarDecl;
            s->is_const = is_c;
            s->name = next().text;
            if (eat_punct("=")) s->expr = parse_expr();
            eat_semi();
            return s;
        }
        if ((t.kind == TokKind::KwAsync && peek(1).kind == TokKind::KwFunction) || t.kind == TokKind::KwFunction) {
            if (peek().kind == TokKind::KwAsync) ++p_;
            ++p_;
            if (peek().kind != TokKind::Ident) throw JsError("Expected function name");
            std::string fname = next().text;
            auto fn_e = std::make_shared<Expr>();
            fn_e->kind = Expr::Kind::FnExpr;
            fn_e->fn_params = parse_param_list();
            auto blk = parse_stmt();
            fn_e->fn_body = std::move(blk->block);
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::VarDecl;
            s->name = std::move(fname);
            s->expr = std::move(fn_e);
            return s;
        }
        if (t.kind == TokKind::KwReturn) {
            ++p_;
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ReturnStmt;
            if (peek().kind != TokKind::Eof && !(peek().kind == TokKind::Punct && (peek().text == ";" || peek().text == "}"))) {
                s->expr = parse_expr();
            }
            eat_semi();
            return s;
        }
        if (t.kind == TokKind::KwBreak) {
            ++p_;
            eat_semi();
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::BreakStmt;
            return s;
        }
        if (t.kind == TokKind::KwContinue) {
            ++p_;
            eat_semi();
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ContinueStmt;
            return s;
        }
        if (t.kind == TokKind::KwThrow) {
            ++p_;
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ThrowStmt;
            s->expr = parse_expr();
            eat_semi();
            return s;
        }
        if (t.kind == TokKind::KwTry) {
            ++p_;
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::TryStmt;
            s->then_s = parse_stmt();
            if (peek().kind == TokKind::KwCatch) {
                ++p_;
                if (eat_punct("(")) {
                    if (peek().kind == TokKind::Ident) s->name = next().text;
                    req_punct(")");
                }
                s->else_s = parse_stmt();
            }
            if (peek().kind == TokKind::KwFinally) {
                ++p_;
                s->finally_s = parse_stmt();
            }
            return s;
        }
        if (t.kind == TokKind::KwIf) {
            ++p_;
            req_punct("(");
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::IfStmt;
            s->expr = parse_expr();
            req_punct(")");
            s->then_s = parse_stmt();
            if (peek().kind == TokKind::KwElse) {
                ++p_;
                s->else_s = parse_stmt();
            }
            return s;
        }
        if (t.kind == TokKind::KwWhile) {
            ++p_;
            req_punct("(");
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::WhileStmt;
            s->expr = parse_expr();
            req_punct(")");
            s->then_s = parse_stmt();
            return s;
        }
        if (t.kind == TokKind::KwDo) {
            ++p_;
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::DoWhileStmt;
            s->then_s = parse_stmt();
            if (peek().kind != TokKind::KwWhile) throw JsError("Expected 'while' after do block");
            ++p_;
            req_punct("(");
            s->expr = parse_expr();
            req_punct(")");
            eat_semi();
            return s;
        }
        if (t.kind == TokKind::KwFor) {
            ++p_;
            req_punct("(");
            bool is_for_iter = false;
            {
                std::size_t look = p_;
                if (look < toks_.size() && (toks_[look].kind == TokKind::KwConst || toks_[look].kind == TokKind::KwLet || toks_[look].kind == TokKind::KwVar)) ++look;
                if (look + 1 < toks_.size() && toks_[look].kind == TokKind::Ident &&
                    (toks_[look + 1].kind == TokKind::KwOf || toks_[look + 1].kind == TokKind::KwIn)) {
                    is_for_iter = true;
                }
            }
            if (is_for_iter) {
                if (peek().kind == TokKind::KwConst || peek().kind == TokKind::KwLet || peek().kind == TokKind::KwVar) ++p_;
                std::string var_name = next().text;
                bool is_in = (next().kind == TokKind::KwIn);
                auto iter_expr = parse_expr();
                req_punct(")");
                auto body = parse_stmt();
                auto s = std::make_shared<Stmt>();
                s->kind = is_in ? Stmt::Kind::ForInStmt : Stmt::Kind::ForOfStmt;
                s->name = std::move(var_name);
                s->expr = std::move(iter_expr);
                s->then_s = std::move(body);
                return s;
            }
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ForClassicStmt;
            if (!eat_punct(";")) {
                s->init_s = parse_stmt();
            }
            if (!eat_punct(";")) {
                s->expr = parse_expr();
                req_punct(";");
            }
            if (!eat_punct(")")) {
                s->expr2 = parse_expr();
                req_punct(")");
            }
            s->then_s = parse_stmt();
            return s;
        }
        auto s = std::make_shared<Stmt>();
        s->kind = Stmt::Kind::ExprStmt;
        s->expr = parse_expr();
        eat_semi();
        return s;
    }

    ExprPtr parse_expr() { return parse_assign(); }

    bool is_arrow_ahead() const {
        if (peek().kind == TokKind::Ident && peek(1).kind == TokKind::Punct && peek(1).text == "=>") return true;
        if (peek().kind == TokKind::Punct && peek().text == "(") {
            int depth = 0;
            std::size_t k = p_;
            while (k < toks_.size()) {
                if (toks_[k].kind == TokKind::Punct && toks_[k].text == "(") ++depth;
                else if (toks_[k].kind == TokKind::Punct && toks_[k].text == ")") {
                    if (--depth == 0) {
                        return (k + 1 < toks_.size() && toks_[k + 1].kind == TokKind::Punct && toks_[k + 1].text == "=>");
                    }
                }
                ++k;
            }
        }
        return false;
    }

    ExprPtr parse_arrow() {
        auto fn = std::make_shared<Expr>();
        fn->kind = Expr::Kind::FnExpr;
        if (peek().kind == TokKind::Ident) {
            fn->fn_params.emplace_back(next().text, nullptr);
        } else {
            fn->fn_params = parse_param_list();
        }
        req_punct("=>");
        if (peek().kind == TokKind::Punct && peek().text == "{") {
            auto blk = parse_stmt();
            fn->fn_body = std::move(blk->block);
        } else {
            fn->a = parse_assign();
        }
        return fn;
    }

    ExprPtr parse_assign() {
        if (peek().kind == TokKind::KwAsync && (peek(1).kind == TokKind::Ident || (peek(1).kind == TokKind::Punct && peek(1).text == "("))) {
            std::size_t saved = p_;
            ++p_;
            if (is_arrow_ahead()) return parse_arrow();
            p_ = saved;
        }
        if (is_arrow_ahead()) return parse_arrow();

        auto lhs = parse_cond();
        if (peek().kind == TokKind::Punct && (peek().text == "=" || peek().text == "+=" || peek().text == "-=")) {
            std::string op = next().text;
            auto rhs = parse_assign();
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Assign;
            e->text = std::move(op);
            e->a = std::move(lhs);
            e->b = std::move(rhs);
            return e;
        }
        return lhs;
    }

    ExprPtr parse_cond() {
        auto c = parse_nullish();
        if (eat_punct("?")) {
            auto t = parse_assign();
            req_punct(":");
            auto f = parse_assign();
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Cond;
            e->a = std::move(c);
            e->b = std::move(t);
            e->c = std::move(f);
            return e;
        }
        return c;
    }

    ExprPtr parse_bin_level(auto next_level, std::initializer_list<std::string_view> ops) {
        auto left = (this->*next_level)();
        while (peek().kind == TokKind::Punct) {
            bool hit = false;
            for (auto op : ops) {
                if (peek().text == op) { hit = true; break; }
            }
            if (!hit) break;
            std::string op = next().text;
            auto right = (this->*next_level)();
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Binary;
            e->text = std::move(op);
            e->a = std::move(left);
            e->b = std::move(right);
            left = std::move(e);
        }
        return left;
    }

    ExprPtr parse_nullish() { return parse_bin_level(&JsParser::parse_or, {"??"}); }
    ExprPtr parse_or()      { return parse_bin_level(&JsParser::parse_and, {"||"}); }
    ExprPtr parse_and()     { return parse_bin_level(&JsParser::parse_eq, {"&&"}); }
    ExprPtr parse_eq()      { return parse_bin_level(&JsParser::parse_rel, {"===", "!==", "==", "!="}); }
    ExprPtr parse_rel()     { return parse_bin_level(&JsParser::parse_add, {"<", "<=", ">", ">="}); }
    ExprPtr parse_add()     { return parse_bin_level(&JsParser::parse_mul, {"+", "-"}); }
    ExprPtr parse_mul()     { return parse_bin_level(&JsParser::parse_unary, {"*", "/", "%"}); }

    ExprPtr parse_unary() {
        if (peek().kind == TokKind::KwAwait) {
            ++p_;
            return parse_unary();
        }
        if (peek().kind == TokKind::KwTypeof) {
            ++p_;
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Unary;
            e->text = "typeof";
            e->a = parse_unary();
            return e;
        }
        if (peek().kind == TokKind::KwNew) {
            ++p_;
            auto target = parse_postfix();
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Unary;
            e->text = "new";
            e->a = std::move(target);
            return e;
        }
        if (peek().kind == TokKind::Punct && (peek().text == "!" || peek().text == "-" || peek().text == "+")) {
            std::string op = next().text;
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Unary;
            e->text = std::move(op);
            e->a = parse_unary();
            return e;
        }
        return parse_postfix();
    }

    ExprPtr parse_postfix() {
        auto cur = parse_primary();
        while (true) {
            if (eat_punct(".") || eat_punct("?.")) {
                bool opt = (toks_[p_ - 1].text == "?.");
                const auto& m = next();
                if (m.text.empty()) throw JsError("Expected property name");
                auto e = std::make_shared<Expr>();
                e->kind = opt ? Expr::Kind::OptMember : Expr::Kind::Member;
                e->a = std::move(cur);
                e->text = m.text;
                cur = std::move(e);
            } else if (eat_punct("++") || eat_punct("--")) {
                auto e = std::make_shared<Expr>();
                e->kind = Expr::Kind::Postfix;
                e->text = toks_[p_ - 1].text;
                e->a = std::move(cur);
                cur = std::move(e);
            } else if (eat_punct("[")) {
                auto idx = parse_expr();
                req_punct("]");
                auto e = std::make_shared<Expr>();
                e->kind = Expr::Kind::Index;
                e->a = std::move(cur);
                e->b = std::move(idx);
                cur = std::move(e);
            } else if (eat_punct("(")) {
                auto e = std::make_shared<Expr>();
                e->kind = Expr::Kind::Call;
                e->a = std::move(cur);
                if (!eat_punct(")")) {
                    while (true) {
                        e->list.push_back(parse_expr());
                        if (eat_punct(")")) break;
                        req_punct(",");
                        if (eat_punct(")")) break;
                    }
                }
                cur = std::move(e);
            } else {
                break;
            }
        }
        return cur;
    }

    ExprPtr parse_primary() {
        const auto& t = peek();
        if (t.kind == TokKind::Num) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Lit;
            e->lit.tag = JsTag::Num;
            e->lit.num = next().num;
            return e;
        }
        if (t.kind == TokKind::Str) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Lit;
            e->lit.tag = JsTag::Str;
            e->lit.str = next().text;
            return e;
        }
        if (t.kind == TokKind::KwTrue || t.kind == TokKind::KwFalse) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Lit;
            e->lit.tag = JsTag::Bool;
            e->lit.b = (next().kind == TokKind::KwTrue);
            return e;
        }
        if (t.kind == TokKind::KwNull) {
            ++p_;
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Lit;
            e->lit.tag = JsTag::Null;
            return e;
        }
        if ((t.kind == TokKind::KwAsync && peek(1).kind == TokKind::KwFunction) || t.kind == TokKind::KwFunction) {
            if (peek().kind == TokKind::KwAsync) ++p_;
            ++p_;
            if (peek().kind == TokKind::Ident) ++p_;
            auto fn = std::make_shared<Expr>();
            fn->kind = Expr::Kind::FnExpr;
            fn->fn_params = parse_param_list();
            auto blk = parse_stmt();
            fn->fn_body = std::move(blk->block);
            return fn;
        }
        if (t.kind == TokKind::Ident) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Ident;
            e->text = next().text;
            return e;
        }
        if (eat_punct("(")) {
            auto inner = parse_expr();
            req_punct(")");
            return inner;
        }
        if (eat_punct("[")) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::ArrLit;
            if (!eat_punct("]")) {
                while (true) {
                    e->list.push_back(parse_expr());
                    if (eat_punct("]")) break;
                    req_punct(",");
                    if (eat_punct("]")) break;
                }
            }
            return e;
        }
        if (eat_punct("{")) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::ObjLit;
            if (!eat_punct("}")) {
                while (true) {
                    bool is_async_m = false;
                    if (peek().kind == TokKind::KwAsync && peek(1).kind == TokKind::Ident) {
                        is_async_m = true;
                        ++p_;
                    }
                    std::string key;
                    if (peek().kind == TokKind::Ident || peek().kind == TokKind::Str) {
                        key = next().text;
                    } else {
                        throw JsError("Invalid object key");
                    }
                    if (peek().kind == TokKind::Punct && peek().text == "(") {
                        auto mfn = std::make_shared<Expr>();
                        mfn->kind = Expr::Kind::FnExpr;
                        mfn->fn_params = parse_param_list();
                        auto blk = parse_stmt();
                        mfn->fn_body = std::move(blk->block);
                        e->obj_entries.emplace_back(std::move(key), std::move(mfn));
                    } else if (!is_async_m && eat_punct(":")) {
                        e->obj_entries.emplace_back(std::move(key), parse_expr());
                    } else if (!is_async_m) {
                        auto id_e = std::make_shared<Expr>();
                        id_e->kind = Expr::Kind::Ident;
                        id_e->text = key;
                        e->obj_entries.emplace_back(std::move(key), std::move(id_e));
                    } else {
                        throw JsError("Invalid method syntax");
                    }
                    if (eat_punct("}")) break;
                    req_punct(",");
                    if (eat_punct("}")) break;
                }
            }
            return e;
        }
        throw JsError("Unexpected token in expression: " + t.text);
    }
};

// =============================================================================
// Bytecode Compiler (ES Module AST -> Register-Frame JsProto)
// =============================================================================
void collect_js_nested_idents_expr(const Expr& e, bool inside_fn, std::unordered_set<std::string>& out);
void collect_js_nested_idents_stmt(const Stmt& s, bool inside_fn, std::unordered_set<std::string>& out);

void collect_js_nested_idents_expr(const Expr& e, bool inside_fn, std::unordered_set<std::string>& out) {
    switch (e.kind) {
        case Expr::Kind::Ident:
            if (inside_fn) out.insert(e.text);
            break;
        case Expr::Kind::FnExpr:
            for (const auto& [_, de] : e.fn_params) {
                if (de) collect_js_nested_idents_expr(*de, true, out);
            }
            if (e.a) collect_js_nested_idents_expr(*e.a, true, out);
            for (const auto& st : e.fn_body) collect_js_nested_idents_stmt(*st, true, out);
            break;
        case Expr::Kind::ObjLit:
            for (const auto& [_, ve] : e.obj_entries) collect_js_nested_idents_expr(*ve, inside_fn, out);
            break;
        case Expr::Kind::ArrLit:
            for (const auto& ie : e.list) collect_js_nested_idents_expr(*ie, inside_fn, out);
            break;
        case Expr::Kind::Call:
            if (e.a) collect_js_nested_idents_expr(*e.a, inside_fn, out);
            for (const auto& ae : e.list) collect_js_nested_idents_expr(*ae, inside_fn, out);
            break;
        default:
            if (e.a) collect_js_nested_idents_expr(*e.a, inside_fn, out);
            if (e.b) collect_js_nested_idents_expr(*e.b, inside_fn, out);
            if (e.c) collect_js_nested_idents_expr(*e.c, inside_fn, out);
            break;
    }
}

void collect_js_nested_idents_stmt(const Stmt& s, bool inside_fn, std::unordered_set<std::string>& out) {
    if (s.expr) collect_js_nested_idents_expr(*s.expr, inside_fn, out);
    if (s.expr2) collect_js_nested_idents_expr(*s.expr2, inside_fn, out);
    if (s.init_s) collect_js_nested_idents_stmt(*s.init_s, inside_fn, out);
    if (s.then_s) collect_js_nested_idents_stmt(*s.then_s, inside_fn, out);
    if (s.else_s) collect_js_nested_idents_stmt(*s.else_s, inside_fn, out);
    if (s.finally_s) collect_js_nested_idents_stmt(*s.finally_s, inside_fn, out);
    for (const auto& st : s.block) collect_js_nested_idents_stmt(*st, inside_fn, out);
}

struct JsCompiler {
    JsCompiler* parent = nullptr;
    std::shared_ptr<JsProto> proto = std::make_shared<JsProto>();
    std::unordered_set<std::string> captured_names;

    struct LocalVar {
        std::string name;
        std::uint16_t slot = 0;
        bool boxed = false;
        bool is_const = false;
    };
    std::vector<LocalVar> locals;
    std::vector<std::uint16_t> scope_marks;
    std::vector<std::uint16_t> reg_marks;
    std::uint16_t next_reg = 0;
    std::uint16_t try_depth = 0;

    struct LoopCtx {
        std::uint16_t try_depth = 0;
        std::vector<std::size_t> break_jmps;
        std::vector<std::size_t> continue_jmps;
    };
    std::vector<LoopCtx> loops;

    std::uint16_t alloc_reg() {
        std::uint16_t r = next_reg++;
        if (next_reg > proto->max_regs) proto->max_regs = next_reg;
        return r;
    }

    std::uint16_t alloc_regs(std::uint16_t count) {
        std::uint16_t base = next_reg;
        next_reg = static_cast<std::uint16_t>(next_reg + count);
        if (next_reg > proto->max_regs) proto->max_regs = next_reg;
        return base;
    }

    std::uint16_t add_const_val(JsVal v) {
        for (std::size_t i = 0; i < proto->consts.size(); ++i) {
            if (js_strict_eq(proto->consts[i], v)) return static_cast<std::uint16_t>(i);
        }
        auto idx = static_cast<std::uint16_t>(proto->consts.size());
        proto->consts.push_back(v);
        proto->const_fastmod.push_back(make_js_fastmod_k(v));
        return idx;
    }

    std::uint16_t add_const(const JsAstLit& lit) {
        switch (lit.tag) {
            case JsTag::Undef: return add_const_val(JsVal{});
            case JsTag::Null: return add_const_val(JsVal{nullptr});
            case JsTag::Bool: return add_const_val(JsVal{lit.b});
            case JsTag::Num: return add_const_val(JsVal{lit.num});
            case JsTag::Str: {
                for (std::size_t i = 0; i < proto->consts.size(); ++i) {
                    if (proto->consts[i].is_str() && proto->consts[i].as_str_unchecked() == lit.str) {
                        return static_cast<std::uint16_t>(i);
                    }
                }
                proto->const_strings.push_back(lit.str);
                auto idx = static_cast<std::uint16_t>(proto->consts.size());
                proto->consts.push_back(JsVal{&proto->const_strings.back()});
                proto->const_fastmod.push_back(JsFastModK{});
                return idx;
            }
            default: return add_const_val(JsVal{});
        }
    }

    std::uint16_t add_name(std::string_view name) {
        for (std::size_t i = 0; i < proto->names.size(); ++i) {
            if (proto->names[i] == name) return static_cast<std::uint16_t>(i);
        }
        auto idx = static_cast<std::uint16_t>(proto->names.size());
        proto->names.emplace_back(name);
        return idx;
    }

    std::size_t emit(Op op, std::uint16_t a = 0, std::uint16_t b = 0, std::uint16_t c = 0, std::uint8_t flags = 0) {
        std::size_t idx = proto->code.size();
        proto->code.push_back(Instr{op, flags, a, b, c});
        return idx;
    }

    std::size_t emit_jmp(Op op, std::uint16_t a = 0, std::uint8_t flags = 0) {
        return emit(op, a, 0, 0, flags);
    }

    void patch_jmp(std::size_t jmp_pc, std::size_t target_pc) {
        std::int32_t offset = static_cast<std::int32_t>(target_pc) - static_cast<std::int32_t>(jmp_pc + 1);
        const Op op = proto->code[jmp_pc].op;
        if (op == Op::JmpNeqK || op == Op::JmpGtK || op == Op::JmpModNeq0 || op == Op::ForIncLeK) {
            if (offset < -32768 || offset > 32767) throw JsError("Branch offset out of range");
            proto->code[jmp_pc].c = static_cast<std::uint16_t>(static_cast<std::int16_t>(offset));
        } else {
            proto->code[jmp_pc].set_sbx(offset);
        }
    }

    std::size_t emit_cond_jmp_false(const Expr& cond) {
        const std::uint16_t saved = next_reg;
        if (cond.kind == Expr::Kind::Binary && cond.b && cond.b->kind == Expr::Kind::Lit) {
            if ((cond.text == "===" || cond.text == "==") &&
                cond.b->lit.is_num() && cond.b->lit.num == 0.0 &&
                cond.a && cond.a->kind == Expr::Kind::Binary && cond.a->text == "%" &&
                cond.a->b && cond.a->b->kind == Expr::Kind::Lit && cond.a->b->lit.is_num()) {
                std::uint16_t lr = compile_expr_any(*cond.a->a);
                std::uint16_t ki = add_const(cond.a->b->lit);
                next_reg = saved;
                return emit(Op::JmpModNeq0, lr, ki, 0);
            }
            if ((cond.text == "===" || cond.text == "==") &&
                (cond.b->lit.is_num() || cond.b->lit.is_str() || cond.b->lit.is_bool() || cond.b->lit.is_null() || cond.b->lit.is_undef())) {
                std::uint16_t lr = compile_expr_any(*cond.a);
                std::uint16_t ki = add_const(cond.b->lit);
                next_reg = saved;
                return emit(Op::JmpNeqK, lr, ki, 0);
            }
            if (cond.text == "<=" && cond.b->lit.is_num()) {
                std::uint16_t lr = compile_expr_any(*cond.a);
                std::uint16_t ki = add_const(cond.b->lit);
                next_reg = saved;
                return emit(Op::JmpGtK, lr, ki, 0);
            }
        }
        std::uint16_t cr = compile_expr_any(cond);
        next_reg = saved;
        return emit_jmp(Op::JmpFalse, cr);
    }

    void push_scope() {
        scope_marks.push_back(static_cast<std::uint16_t>(locals.size()));
        reg_marks.push_back(next_reg);
    }

    void pop_scope() {
        locals.resize(scope_marks.back());
        scope_marks.pop_back();
        next_reg = reg_marks.back();
        reg_marks.pop_back();
    }

    LocalVar& declare_local(const std::string& name, bool is_const) {
        // Re-declaration in same scope updates slot
        const std::size_t base_idx = scope_marks.empty() ? 0 : scope_marks.back();
        for (std::size_t i = locals.size(); i > base_idx; --i) {
            if (locals[i - 1].name == name) {
                locals[i - 1].is_const = is_const;
                return locals[i - 1];
            }
        }
        if (captured_names.contains(name)) {
            std::uint16_t bidx = proto->num_boxes++;
            locals.push_back(LocalVar{name, bidx, true, is_const});
            return locals.back();
        }
        std::uint16_t r = alloc_reg();
        locals.push_back(LocalVar{name, r, false, is_const});
        return locals.back();
    }

    enum class VarKind : std::uint8_t { LocalReg, LocalBox, Upval, Global };
    struct ResolvedVar {
        VarKind kind = VarKind::Global;
        std::uint16_t idx = 0;
        bool is_const = false;
    };

    std::uint16_t add_upval_desc(UpvalDesc d) {
        for (std::size_t i = 0; i < proto->upval_descs.size(); ++i) {
            if (proto->upval_descs[i].from_box == d.from_box && proto->upval_descs[i].idx == d.idx) {
                return static_cast<std::uint16_t>(i);
            }
        }
        auto idx = static_cast<std::uint16_t>(proto->upval_descs.size());
        proto->upval_descs.push_back(d);
        return idx;
    }

    std::optional<std::pair<std::uint16_t, bool>> resolve_upval_in_parent(const std::string& name) {
        if (!parent) return std::nullopt;
        for (std::size_t i = parent->locals.size(); i > 0; --i) {
            const auto& lv = parent->locals[i - 1];
            if (lv.name == name) {
                return std::pair{add_upval_desc(UpvalDesc{true, lv.slot}), lv.is_const};
            }
        }
        if (auto puv = parent->resolve_upval_in_parent(name)) {
            return std::pair{add_upval_desc(UpvalDesc{false, puv->first}), puv->second};
        }
        return std::nullopt;
    }

    ResolvedVar resolve_var(const std::string& name) {
        for (std::size_t i = locals.size(); i > 0; --i) {
            const auto& lv = locals[i - 1];
            if (lv.name == name) {
                return ResolvedVar{lv.boxed ? VarKind::LocalBox : VarKind::LocalReg, lv.slot, lv.is_const};
            }
        }
        if (auto uv = resolve_upval_in_parent(name)) {
            return ResolvedVar{VarKind::Upval, uv->first, uv->second};
        }
        return ResolvedVar{VarKind::Global, add_name(name), true};
    }

    std::uint16_t compile_expr_any(const Expr& e) {
        if (e.kind == Expr::Kind::Ident) {
            auto rv = resolve_var(e.text);
            if (rv.kind == VarKind::LocalReg) return rv.idx;
        }
        std::uint16_t r = alloc_reg();
        compile_expr_to(e, r);
        return r;
    }

    void emit_store_var(const ResolvedVar& rv, std::uint16_t val_r) {
        if (rv.kind == VarKind::Global) {
            emit(Op::ThrowRef, rv.idx);
            return;
        }
        if (rv.is_const) {
            emit(Op::ThrowConst);
            return;
        }
        if (rv.kind == VarKind::LocalReg) {
            if (rv.idx != val_r) emit(Op::Move, rv.idx, val_r);
        } else if (rv.kind == VarKind::LocalBox) {
            emit(Op::StoreBox, rv.idx, val_r);
        } else {
            emit(Op::SetUpval, rv.idx, val_r);
        }
    }

    void compile_expr_to(const Expr& e, std::uint16_t dst) {
        const std::uint16_t saved = next_reg;
        switch (e.kind) {
            case Expr::Kind::Lit:
                if (e.lit.is_undef()) emit(Op::LoadUndef, dst);
                else if (e.lit.is_null()) emit(Op::LoadNull, dst);
                else if (e.lit.is_bool()) emit(Op::LoadBool, dst, e.lit.b ? 1 : 0);
                else emit(Op::LoadK, dst, add_const(e.lit));
                return;
            case Expr::Kind::Ident: {
                auto rv = resolve_var(e.text);
                if (rv.kind == VarKind::LocalReg) {
                    if (rv.idx != dst) emit(Op::Move, dst, rv.idx);
                } else if (rv.kind == VarKind::LocalBox) {
                    emit(Op::LoadBox, dst, rv.idx);
                } else if (rv.kind == VarKind::Upval) {
                    emit(Op::GetUpval, dst, rv.idx);
                } else {
                    emit(Op::GetGlobal, dst, rv.idx);
                }
                return;
            }
            case Expr::Kind::ObjLit: {
                emit(Op::NewObj, dst, static_cast<std::uint16_t>(e.obj_entries.size()));
                for (const auto& [k, ve] : e.obj_entries) {
                    next_reg = saved;
                    std::uint16_t vr = compile_expr_any(*ve);
                    emit(Op::SetProp, dst, add_name(k), vr);
                }
                next_reg = saved;
                return;
            }
            case Expr::Kind::ArrLit: {
                if (e.list.size() > 65536) throw JsError("MaxArraySize exceeded");
                emit(Op::NewArr, dst, static_cast<std::uint16_t>(std::min<std::size_t>(e.list.size(), 65535)));
                for (const auto& ie : e.list) {
                    next_reg = saved;
                    std::uint16_t vr = compile_expr_any(*ie);
                    emit(Op::ArrPushReg, dst, vr);
                }
                next_reg = saved;
                return;
            }
            case Expr::Kind::FnExpr: {
                JsCompiler child;
                child.parent = this;
                auto cp = child.compile_function(e.fn_params, e.a, e.fn_body);
                auto pidx = static_cast<std::uint16_t>(proto->sub_protos.size());
                proto->sub_protos.push_back(std::move(cp));
                emit(Op::Closure, dst, pidx);
                return;
            }
            case Expr::Kind::Member:
            case Expr::Kind::OptMember: {
                std::uint16_t rr = compile_expr_any(*e.a);
                emit(Op::GetProp, dst, rr, add_name(e.text), e.kind == Expr::Kind::OptMember ? 1 : 0);
                next_reg = saved;
                return;
            }
            case Expr::Kind::Index: {
                std::uint16_t rr = compile_expr_any(*e.a);
                std::uint16_t ir = compile_expr_any(*e.b);
                emit(Op::GetIdx, dst, rr, ir);
                next_reg = saved;
                return;
            }
            case Expr::Kind::Postfix: {
                if (e.a->kind != Expr::Kind::Ident) throw JsError("Invalid postfix target");
                auto rv = resolve_var(e.a->text);
                const std::uint8_t is_dec = (e.text == "--") ? 1 : 0;
                if (rv.kind == VarKind::LocalReg && !rv.is_const) {
                    emit(Op::IncLocal, dst, rv.idx, 0, is_dec);
                    return;
                }
                if (rv.kind == VarKind::Global) { emit(Op::ThrowRef, rv.idx); return; }
                if (rv.is_const) { emit(Op::ThrowConst); return; }
                // Boxed or upval postfix
                compile_expr_to(*e.a, dst);
                std::uint16_t nr = alloc_reg();
                emit(is_dec ? Op::SubK : Op::AddK, nr, dst, add_const_val(JsVal{1.0}));
                emit_store_var(rv, nr);
                next_reg = saved;
                return;
            }
            case Expr::Kind::Call: {
                const std::size_t nargs = e.list.size();
                // Direct method call fast path without allocating bound JsFn closure!
                if (e.a->kind == Expr::Kind::Member || e.a->kind == Expr::Kind::OptMember) {
                    const std::uint16_t call_base = (dst >= saved) ? dst : next_reg;
                    if (call_base + 1 + nargs > next_reg) {
                        next_reg = static_cast<std::uint16_t>(call_base + 1 + nargs);
                        if (next_reg > proto->max_regs) proto->max_regs = next_reg;
                    }
                    compile_expr_to(*e.a->a, call_base);
                    for (std::size_t i = 0; i < nargs; ++i) {
                        compile_expr_to(*e.list[i], static_cast<std::uint16_t>(call_base + 1 + i));
                    }
                    const std::uint8_t mid = static_cast<std::uint8_t>(resolve_method_id(e.a->text));
                    const std::uint8_t opt_bit = (e.a->kind == Expr::Kind::OptMember) ? 0x80u : 0u;
                    emit(Op::CallMethod, call_base, add_name(e.a->text), static_cast<std::uint16_t>(nargs),
                         static_cast<std::uint8_t>(mid | opt_bit));
                    if (call_base != dst) emit(Op::Move, dst, call_base);
                    next_reg = saved;
                    return;
                }
                const std::uint16_t call_base = (dst >= saved) ? dst : next_reg;
                if (call_base + 1 + nargs > next_reg) {
                    next_reg = static_cast<std::uint16_t>(call_base + 1 + nargs);
                    if (next_reg > proto->max_regs) proto->max_regs = next_reg;
                }
                compile_expr_to(*e.a, call_base);
                for (std::size_t i = 0; i < nargs; ++i) {
                    compile_expr_to(*e.list[i], static_cast<std::uint16_t>(call_base + 1 + i));
                }
                emit(Op::Call, call_base, static_cast<std::uint16_t>(nargs));
                if (call_base != dst) emit(Op::Move, dst, call_base);
                next_reg = saved;
                return;
            }
            case Expr::Kind::Unary: {
                if (e.text == "typeof") {
                    if (e.a->kind == Expr::Kind::Ident) {
                        auto rv = resolve_var(e.a->text);
                        if (rv.kind == VarKind::Global) {
                            emit(Op::TypeofGlobal, dst, rv.idx);
                            return;
                        }
                    }
                    std::uint16_t sr = compile_expr_any(*e.a);
                    emit(Op::Typeof, dst, sr);
                    next_reg = saved;
                    return;
                }
                if (e.text == "new") {
                    compile_expr_to(*e.a, dst);
                    return;
                }
                std::uint16_t sr = compile_expr_any(*e.a);
                if (e.text == "!") emit(Op::Not, dst, sr);
                else if (e.text == "-") emit(Op::Neg, dst, sr);
                else if (e.text == "+") emit(Op::Pos, dst, sr);
                else throw JsError("Unknown unary op");
                next_reg = saved;
                return;
            }
            case Expr::Kind::Binary: {
                const auto& op = e.text;
                if (op == "&&") {
                    compile_expr_to(*e.a, dst);
                    std::size_t j = emit_jmp(Op::JmpFalse, dst);
                    compile_expr_to(*e.b, dst);
                    patch_jmp(j, proto->code.size());
                    next_reg = saved;
                    return;
                }
                if (op == "||") {
                    compile_expr_to(*e.a, dst);
                    std::size_t j = emit_jmp(Op::JmpTrue, dst);
                    compile_expr_to(*e.b, dst);
                    patch_jmp(j, proto->code.size());
                    next_reg = saved;
                    return;
                }
                if (op == "??") {
                    compile_expr_to(*e.a, dst);
                    std::size_t j = emit_jmp(Op::JmpNotNullish, dst);
                    compile_expr_to(*e.b, dst);
                    patch_jmp(j, proto->code.size());
                    next_reg = saved;
                    return;
                }
                std::uint16_t lr = compile_expr_any(*e.a);
                if (e.b->kind == Expr::Kind::Lit && e.b->lit.is_num()) {
                    if (op == "+") { emit(Op::AddK, dst, lr, add_const(e.b->lit)); next_reg = saved; return; }
                    if (op == "-") { emit(Op::SubK, dst, lr, add_const(e.b->lit)); next_reg = saved; return; }
                    if (op == "*") { emit(Op::MulK, dst, lr, add_const(e.b->lit)); next_reg = saved; return; }
                    if (op == "%") { emit(Op::ModK, dst, lr, add_const(e.b->lit)); next_reg = saved; return; }
                    if (op == "===" || op == "==") { emit(Op::EqK, dst, lr, add_const(e.b->lit)); next_reg = saved; return; }
                    if (op == "<=") { emit(Op::LeK, dst, lr, add_const(e.b->lit)); next_reg = saved; return; }
                }
                std::uint16_t rr = compile_expr_any(*e.b);
                Op bop = Op::Add;
                if (op == "+") bop = Op::Add;
                else if (op == "-") bop = Op::Sub;
                else if (op == "*") bop = Op::Mul;
                else if (op == "/") bop = Op::Div;
                else if (op == "%") bop = Op::Mod;
                else if (op == "===" || op == "==") bop = Op::Eq;
                else if (op == "!==" || op == "!=") bop = Op::Neq;
                else if (op == "<") bop = Op::Lt;
                else if (op == "<=") bop = Op::Le;
                else if (op == ">") bop = Op::Gt;
                else if (op == ">=") bop = Op::Ge;
                else throw JsError("Unknown binary operator: " + op);
                emit(bop, dst, lr, rr);
                next_reg = saved;
                return;
            }
            case Expr::Kind::Cond: {
                std::uint16_t cr = compile_expr_any(*e.a);
                next_reg = saved;
                std::size_t jf = emit_jmp(Op::JmpFalse, cr);
                compile_expr_to(*e.b, dst);
                std::size_t je = emit_jmp(Op::Jmp);
                patch_jmp(jf, proto->code.size());
                compile_expr_to(*e.c, dst);
                patch_jmp(je, proto->code.size());
                next_reg = saved;
                return;
            }
            case Expr::Kind::Assign: {
                if (e.a->kind == Expr::Kind::Ident) {
                    auto rv = resolve_var(e.a->text);
                    if (e.text == "=") {
                        if (rv.kind == VarKind::LocalReg && !rv.is_const) {
                            compile_expr_to(*e.b, rv.idx);
                            if (dst != rv.idx) emit(Op::Move, dst, rv.idx);
                            next_reg = saved;
                            return;
                        }
                        compile_expr_to(*e.b, dst);
                        emit_store_var(rv, dst);
                        next_reg = saved;
                        return;
                    }
                    // += or -=
                    if (rv.kind == VarKind::LocalReg && !rv.is_const && e.b->kind == Expr::Kind::Lit && e.b->lit.is_num()) {
                        emit(e.text == "+=" ? Op::AddK : Op::SubK, rv.idx, rv.idx, add_const(e.b->lit));
                        if (dst != rv.idx) emit(Op::Move, dst, rv.idx);
                        next_reg = saved;
                        return;
                    }
                    std::uint16_t cur_r = compile_expr_any(*e.a);
                    std::uint16_t rhs_r = compile_expr_any(*e.b);
                    emit(e.text == "+=" ? Op::Add : Op::Sub, dst, cur_r, rhs_r);
                    emit_store_var(rv, dst);
                    next_reg = saved;
                    return;
                }
                if (e.a->kind == Expr::Kind::Member) {
                    std::uint16_t obj_r = compile_expr_any(*e.a->a);
                    compile_expr_to(*e.b, dst);
                    emit(Op::SetProp, obj_r, add_name(e.a->text), dst);
                    next_reg = saved;
                    return;
                }
                throw JsError("Invalid assignment target");
            }
        }
    }

    void compile_stmt(const Stmt& s) {
        const std::uint16_t saved = next_reg;
        switch (s.kind) {
            case Stmt::Kind::Block:
                push_scope();
                for (const auto& st : s.block) compile_stmt(*st);
                pop_scope();
                return;
            case Stmt::Kind::VarDecl: {
                const bool is_fn = (s.expr && s.expr->kind == Expr::Kind::FnExpr);
                if (is_fn) {
                    const auto lv = declare_local(s.name, s.is_const);
                    if (lv.boxed) {
                        emit(Op::NewBox, lv.slot, kNoSlot);
                        const std::uint16_t sv = next_reg;
                        std::uint16_t tr = alloc_reg();
                        compile_expr_to(*s.expr, tr);
                        emit(Op::StoreBox, lv.slot, tr);
                        next_reg = sv;
                    } else {
                        compile_expr_to(*s.expr, lv.slot);
                    }
                    return;
                }
                std::uint16_t init_r = alloc_reg();
                if (s.expr) compile_expr_to(*s.expr, init_r);
                else emit(Op::LoadUndef, init_r);
                next_reg = saved;
                const auto lv = declare_local(s.name, s.is_const);
                if (lv.boxed) {
                    emit(Op::NewBox, lv.slot, init_r);
                } else if (lv.slot != init_r) {
                    emit(Op::Move, lv.slot, init_r);
                }
                return;
            }
            case Stmt::Kind::ExprStmt:
                if (s.expr) {
                    // Direct in-place optimization for `acc += expr;` and `i++` as statements!
                    if (s.expr->kind == Expr::Kind::Assign && s.expr->a->kind == Expr::Kind::Ident) {
                        auto rv = resolve_var(s.expr->a->text);
                        if (rv.kind == VarKind::LocalReg && !rv.is_const) {
                            if (s.expr->text == "=") {
                                compile_expr_to(*s.expr->b, rv.idx);
                                next_reg = saved;
                                return;
                            }
                            if (s.expr->b->kind == Expr::Kind::Lit && s.expr->b->lit.is_num()) {
                                emit(s.expr->text == "+=" ? Op::AddK : Op::SubK, rv.idx, rv.idx, add_const(s.expr->b->lit));
                                next_reg = saved;
                                return;
                            }
                            std::uint16_t rr = compile_expr_any(*s.expr->b);
                            emit(s.expr->text == "+=" ? Op::Add : Op::Sub, rv.idx, rv.idx, rr);
                            next_reg = saved;
                            return;
                        }
                    }
                    std::uint16_t dr = alloc_reg();
                    compile_expr_to(*s.expr, dr);
                    next_reg = saved;
                }
                return;
            case Stmt::Kind::ReturnStmt:
                if (s.expr) {
                    std::uint16_t rr = compile_expr_any(*s.expr);
                    emit(Op::Return, rr, 1);
                    next_reg = saved;
                } else {
                    emit(Op::Return, 0, 0);
                }
                return;
            case Stmt::Kind::BreakStmt: {
                if (loops.empty()) throw JsError("break outside loop");
                const std::uint16_t cross = static_cast<std::uint16_t>(try_depth - loops.back().try_depth);
                loops.back().break_jmps.push_back(cross > 0 ? emit_jmp(Op::ExitViaTry, cross) : emit_jmp(Op::Jmp));
                return;
            }
            case Stmt::Kind::ContinueStmt: {
                if (loops.empty()) throw JsError("continue outside loop");
                const std::uint16_t cross = static_cast<std::uint16_t>(try_depth - loops.back().try_depth);
                loops.back().continue_jmps.push_back(cross > 0 ? emit_jmp(Op::ExitViaTry, cross) : emit_jmp(Op::Jmp));
                return;
            }
            case Stmt::Kind::ThrowStmt: {
                std::uint16_t er = s.expr ? compile_expr_any(*s.expr) : (emit(Op::LoadUndef, alloc_reg()), static_cast<std::uint16_t>(next_reg - 1));
                emit(Op::Throw, er);
                next_reg = saved;
                return;
            }
            case Stmt::Kind::IfStmt: {
                std::size_t jf = emit_cond_jmp_false(*s.expr);
                compile_stmt(*s.then_s);
                if (s.else_s) {
                    std::size_t je = emit_jmp(Op::Jmp);
                    patch_jmp(jf, proto->code.size());
                    compile_stmt(*s.else_s);
                    patch_jmp(je, proto->code.size());
                } else {
                    patch_jmp(jf, proto->code.size());
                }
                return;
            }
            case Stmt::Kind::WhileStmt: {
                const std::size_t cond_pc = proto->code.size();
                std::size_t jf = emit_cond_jmp_false(*s.expr);
                loops.push_back(LoopCtx{try_depth, {}, {}});
                compile_stmt(*s.then_s);
                std::size_t jb = emit_jmp(Op::Jmp);
                patch_jmp(jb, cond_pc);
                const std::size_t end_pc = proto->code.size();
                patch_jmp(jf, end_pc);
                for (std::size_t bj : loops.back().break_jmps) patch_jmp(bj, end_pc);
                for (std::size_t cj : loops.back().continue_jmps) patch_jmp(cj, cond_pc);
                loops.pop_back();
                return;
            }
            case Stmt::Kind::DoWhileStmt: {
                const std::size_t body_pc = proto->code.size();
                loops.push_back(LoopCtx{try_depth, {}, {}});
                compile_stmt(*s.then_s);
                const std::size_t cond_pc = proto->code.size();
                std::uint16_t cr = compile_expr_any(*s.expr);
                next_reg = saved;
                std::size_t jt = emit_jmp(Op::JmpTrue, cr);
                patch_jmp(jt, body_pc);
                const std::size_t end_pc = proto->code.size();
                for (std::size_t bj : loops.back().break_jmps) patch_jmp(bj, end_pc);
                for (std::size_t cj : loops.back().continue_jmps) patch_jmp(cj, cond_pc);
                loops.pop_back();
                return;
            }
            case Stmt::Kind::ForClassicStmt: {
                push_scope();
                if (s.init_s) compile_stmt(*s.init_s);
                // Fused `for (...; i <= K; i++)` / `for (...; i < K; i++)` -> 1 opcode per iter!
                bool fused_for = false;
                std::uint16_t fused_reg = 0;
                std::uint16_t fused_lim_k = 0;
                bool fused_is_lt = false;
                if (s.expr && s.expr2 &&
                    s.expr->kind == Expr::Kind::Binary &&
                    (s.expr->text == "<=" || s.expr->text == "<") &&
                    s.expr->a && s.expr->a->kind == Expr::Kind::Ident &&
                    s.expr->b && s.expr->b->kind == Expr::Kind::Lit && s.expr->b->lit.is_num() &&
                    s.expr2->kind == Expr::Kind::Postfix && s.expr2->text == "++" &&
                    s.expr2->a && s.expr2->a->kind == Expr::Kind::Ident &&
                    s.expr2->a->text == s.expr->a->text) {
                    const auto rv = resolve_var(s.expr->a->text);
                    if (rv.kind == VarKind::LocalReg && !rv.is_const) {
                        fused_for = true;
                        fused_reg = rv.idx;
                        fused_lim_k = add_const(s.expr->b->lit);
                        fused_is_lt = (s.expr->text == "<");
                    }
                }
                if (fused_for) {
                    const std::size_t jf = emit_cond_jmp_false(*s.expr);
                    const std::size_t body_pc = proto->code.size();
                    loops.push_back(LoopCtx{try_depth, {}, {}});
                    compile_stmt(*s.then_s);
                    const std::size_t step_pc = proto->code.size();
                    const std::int32_t back_off = static_cast<std::int32_t>(body_pc) - static_cast<std::int32_t>(step_pc + 1);
                    if (back_off >= -32768 && back_off <= 32767) {
                        const std::size_t jloop = emit(Op::ForIncLeK, fused_reg, fused_lim_k, 0, fused_is_lt ? 1u : 0u);
                        patch_jmp(jloop, body_pc);
                    } else {
                        emit(Op::AddK, fused_reg, fused_reg, add_const_val(JsVal{1.0}));
                        const std::size_t j_recheck = emit_cond_jmp_false(*s.expr);
                        const std::size_t jb = emit_jmp(Op::Jmp);
                        patch_jmp(jb, body_pc);
                        patch_jmp(j_recheck, proto->code.size());
                    }
                    const std::size_t end_pc = proto->code.size();
                    patch_jmp(jf, end_pc);
                    for (std::size_t bj : loops.back().break_jmps) patch_jmp(bj, end_pc);
                    for (std::size_t cj : loops.back().continue_jmps) patch_jmp(cj, step_pc);
                    loops.pop_back();
                    pop_scope();
                    return;
                }
                const std::size_t cond_pc = proto->code.size();
                std::optional<std::size_t> jf;
                if (s.expr) {
                    jf = emit_cond_jmp_false(*s.expr);
                }
                loops.push_back(LoopCtx{try_depth, {}, {}});
                compile_stmt(*s.then_s);
                const std::size_t step_pc = proto->code.size();
                if (s.expr2) {
                    const std::uint16_t sv = next_reg;
                    if (s.expr2->kind == Expr::Kind::Postfix && s.expr2->a->kind == Expr::Kind::Ident) {
                        auto rv = resolve_var(s.expr2->a->text);
                        if (rv.kind == VarKind::LocalReg && !rv.is_const) {
                            emit(s.expr2->text == "--" ? Op::SubK : Op::AddK, rv.idx, rv.idx, add_const_val(JsVal{1.0}));
                        } else {
                            std::uint16_t dr = alloc_reg();
                            compile_expr_to(*s.expr2, dr);
                        }
                    } else {
                        std::uint16_t dr = alloc_reg();
                        compile_expr_to(*s.expr2, dr);
                    }
                    next_reg = sv;
                }
                std::size_t jb = emit_jmp(Op::Jmp);
                patch_jmp(jb, cond_pc);
                const std::size_t end_pc = proto->code.size();
                if (jf) patch_jmp(*jf, end_pc);
                for (std::size_t bj : loops.back().break_jmps) patch_jmp(bj, end_pc);
                for (std::size_t cj : loops.back().continue_jmps) patch_jmp(cj, step_pc);
                loops.pop_back();
                pop_scope();
                return;
            }
            case Stmt::Kind::ForOfStmt:
            case Stmt::Kind::ForInStmt: {
                const bool is_in = (s.kind == Stmt::Kind::ForInStmt);
                push_scope();
                std::uint16_t base = alloc_regs(3); // seq/obj, idx, item
                compile_expr_to(*s.expr, base);
                std::size_t jprep = emit_jmp(is_in ? Op::ForInPrep : Op::ForOfPrep, base);
                const std::size_t next_pc = proto->code.size();
                std::size_t jnext = emit_jmp(is_in ? Op::ForInNext : Op::ForOfNext, base);
                loops.push_back(LoopCtx{try_depth, {}, {}});
                push_scope();
                if (captured_names.contains(s.name)) {
                    std::uint16_t bidx = proto->num_boxes++;
                    emit(Op::NewBox, bidx, static_cast<std::uint16_t>(base + 2));
                    locals.push_back(LocalVar{s.name, bidx, true, true});
                } else {
                    locals.push_back(LocalVar{s.name, static_cast<std::uint16_t>(base + 2), false, true});
                }
                compile_stmt(*s.then_s);
                pop_scope();
                std::size_t jb = emit_jmp(Op::Jmp);
                patch_jmp(jb, next_pc);
                const std::size_t end_pc = proto->code.size();
                patch_jmp(jprep, end_pc);
                patch_jmp(jnext, end_pc);
                for (std::size_t bj : loops.back().break_jmps) patch_jmp(bj, end_pc);
                for (std::size_t cj : loops.back().continue_jmps) patch_jmp(cj, next_pc);
                loops.pop_back();
                pop_scope();
                return;
            }
            case Stmt::Kind::TryStmt: {
                const auto desc_idx = static_cast<std::uint16_t>(proto->try_descs.size());
                proto->try_descs.push_back(TryDesc{});
                emit(Op::EnterTry, desc_idx);
                ++try_depth;
                compile_stmt(*s.then_s);
                std::size_t j_after_try = 0;
                if (s.finally_s) {
                    emit(Op::LeaveTryFinally);
                } else {
                    emit(Op::LeaveTry);
                    j_after_try = emit_jmp(Op::Jmp);
                }
                if (s.else_s) {
                    proto->try_descs[desc_idx].catch_pc = proto->code.size();
                    push_scope();
                    if (!s.name.empty()) {
                        const auto lv = declare_local(s.name, false);
                        proto->try_descs[desc_idx].catch_slot = lv.slot;
                        proto->try_descs[desc_idx].catch_boxed = lv.boxed;
                    }
                    compile_stmt(*s.else_s);
                    pop_scope();
                    if (s.finally_s) {
                        emit(Op::LeaveTryFinally);
                    } else {
                        emit(Op::LeaveTry);
                    }
                }
                --try_depth;
                if (s.finally_s) {
                    proto->try_descs[desc_idx].finally_pc = proto->code.size();
                    compile_stmt(*s.finally_s);
                    emit(Op::EndFinally);
                } else {
                    patch_jmp(j_after_try, proto->code.size());
                }
                return;
            }
            case Stmt::Kind::ExportDefault: {
                std::uint16_t er = compile_expr_any(*s.expr);
                emit(Op::ExportDefault, er);
                next_reg = saved;
                return;
            }
        }
    }

    std::shared_ptr<const JsProto> compile_function(
        const std::vector<std::pair<std::string, ExprPtr>>& params,
        const ExprPtr& expr_body,
        std::span<const StmtPtr> body) {
        proto->num_params = static_cast<std::uint16_t>(params.size());
        if (expr_body) collect_js_nested_idents_expr(*expr_body, false, captured_names);
        for (const auto& [_, de] : params) {
            if (de) collect_js_nested_idents_expr(*de, false, captured_names);
        }
        for (const auto& st : body) collect_js_nested_idents_stmt(*st, false, captured_names);

        // Allocate param registers 0..num_params-1 first (zero-copy call convention!)
        std::vector<std::uint16_t> param_regs(params.size());
        for (std::size_t i = 0; i < params.size(); ++i) param_regs[i] = alloc_reg();

        for (std::size_t i = 0; i < params.size(); ++i) {
            const std::uint16_t pr = param_regs[i];
            if (params[i].second) {
                std::size_t j = emit_jmp(Op::JmpNotUndef, pr);
                compile_expr_to(*params[i].second, pr);
                patch_jmp(j, proto->code.size());
            }
            if (captured_names.contains(params[i].first)) {
                std::uint16_t bidx = proto->num_boxes++;
                emit(Op::NewBox, bidx, pr);
                locals.push_back(LocalVar{params[i].first, bidx, true, false});
            } else {
                locals.push_back(LocalVar{params[i].first, pr, false, false});
            }
        }
        if (expr_body) {
            std::uint16_t rr = compile_expr_any(*expr_body);
            emit(Op::Return, rr, 1);
        } else {
            for (const auto& st : body) compile_stmt(*st);
            emit(Op::Return, 0, 0);
        }
        return proto;
    }
};

// =============================================================================
// Thread-Local 64-Slot Compiled JS Module Cache
// =============================================================================
[[nodiscard]] std::shared_ptr<const JsProto> compile_cached_js(std::string_view source) {
    struct Entry {
        std::uint64_t hash = 0;
        std::string source;
        std::shared_ptr<const JsProto> proto;
    };
    thread_local std::array<Entry, 64> cache{};
    const std::uint64_t h = js_hash_str(source);
    Entry& e = cache[h & 63u];
    if (e.hash == h && e.proto && e.source == source) [[likely]] {
        return e.proto;
    }
    auto toks = tokenize(source);
    JsParser parser(std::move(toks));
    auto stmts = parser.parse_module();
    JsCompiler comp;
    auto proto = comp.compile_function({}, nullptr, stmts);
    if (source.size() <= 65536) {
        e.hash = h;
        e.source.assign(source);
        e.proto = proto;
    }
    return proto;
}

// =============================================================================
// Forward declarations & String/Array Method Dispatch
// =============================================================================
JsVal invoke_fn(const JsFn* fn, std::span<const JsVal> args, RuntimeLimits& lim);

const std::string kJsStrUndefined{"undefined"};
const std::string kJsStrBoolean{"boolean"};
const std::string kJsStrNumber{"number"};
const std::string kJsStrString{"string"};
const std::string kJsStrFunction{"function"};
const std::string kJsStrObject{"object"};
const std::string kJsStrError{"Error"};
const std::string kJsStrEmpty{};
const std::string kJsStrNullJson{"null"};
const std::string kJsStrPureRenderHook{PureRenderHook};

inline void js_ascii_lower_inplace(char* p, std::size_t n) noexcept {
    std::size_t i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t v_A = vdupq_n_u8(static_cast<std::uint8_t>('A'));
    const uint8x16_t v_Z = vdupq_n_u8(static_cast<std::uint8_t>('Z'));
    const uint8x16_t v_32 = vdupq_n_u8(0x20u);
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p + i));
        const uint8x16_t mask = vandq_u8(vcgeq_u8(v, v_A), vcleq_u8(v, v_Z));
        vst1q_u8(reinterpret_cast<std::uint8_t*>(p + i), vorrq_u8(v, vandq_u8(mask, v_32)));
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
    const __m128i v_sub = _mm_set1_epi8(static_cast<char>(128 + 'A'));
    const __m128i v_lim = _mm_set1_epi8(static_cast<char>(-128 + 26));
    const __m128i v_32 = _mm_set1_epi8(0x20);
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i mask = _mm_cmplt_epi8(_mm_sub_epi8(v, v_sub), v_lim);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i), _mm_or_si128(v, _mm_and_si128(mask, v_32)));
    }
#endif
    for (; i < n; ++i) {
        if (p[i] >= 'A' && p[i] <= 'Z') p[i] = static_cast<char>(p[i] + 32);
    }
}

inline void js_ascii_upper_inplace(char* p, std::size_t n) noexcept {
    std::size_t i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t v_a = vdupq_n_u8(static_cast<std::uint8_t>('a'));
    const uint8x16_t v_z = vdupq_n_u8(static_cast<std::uint8_t>('z'));
    const uint8x16_t v_32 = vdupq_n_u8(0x20u);
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p + i));
        const uint8x16_t mask = vandq_u8(vcgeq_u8(v, v_a), vcleq_u8(v, v_z));
        vst1q_u8(reinterpret_cast<std::uint8_t*>(p + i), vbicq_u8(v, vandq_u8(mask, v_32)));
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
    const __m128i v_sub = _mm_set1_epi8(static_cast<char>(128 + 'a'));
    const __m128i v_lim = _mm_set1_epi8(static_cast<char>(-128 + 26));
    const __m128i v_32 = _mm_set1_epi8(0x20);
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i mask = _mm_cmplt_epi8(_mm_sub_epi8(v, v_sub), v_lim);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i), _mm_andnot_si128(_mm_and_si128(mask, v_32), v));
    }
#endif
    for (; i < n; ++i) {
        if (p[i] >= 'a' && p[i] <= 'z') p[i] = static_cast<char>(p[i] - 32);
    }
}

JsVal js_vm_run_array_cb(const JsFn* fn, JsArr* arr, MethodId mid, RuntimeLimits& lim);

JsVal call_string_method_id(const std::string& s, MethodId mid, std::string_view prop, std::span<const JsVal> args, RuntimeLimits& l) {
    JsArena& arena = tls_js_arena();
    auto arg_sv = [&](std::size_t idx, std::string& storage) -> std::string_view {
        if (idx >= args.size()) return {};
        if (args[idx].is_str()) return args[idx].as_str_unchecked();
        storage = args[idx].to_str();
        return storage;
    };
    switch (mid) {
        case MethodId::Trim: {
            std::size_t a = 0, b = s.size();
            while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
            while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
            if (a == 0 && b == s.size()) return JsVal{&s};
            return JsVal{arena.new_string(std::string_view(s.data() + a, b - a))};
        }
        case MethodId::ToLowerCase: {
            std::string* dst = arena.strings.alloc_raw();
            *dst = s;
            js_ascii_lower_inplace(dst->data(), dst->size());
            return JsVal{static_cast<const std::string*>(dst)};
        }
        case MethodId::ToUpperCase: {
            std::string* dst = arena.strings.alloc_raw();
            *dst = s;
            js_ascii_upper_inplace(dst->data(), dst->size());
            return JsVal{static_cast<const std::string*>(dst)};
        }
        case MethodId::StartsWith: {
            std::string tmp;
            return JsVal{s.starts_with(arg_sv(0, tmp))};
        }
        case MethodId::EndsWith: {
            std::string tmp;
            return JsVal{s.ends_with(arg_sv(0, tmp))};
        }
        case MethodId::Includes: {
            std::string tmp;
            return JsVal{s.find(arg_sv(0, tmp)) != std::string::npos};
        }
        case MethodId::IndexOf: {
            std::string tmp;
            auto idx = s.find(arg_sv(0, tmp));
            return JsVal{idx == std::string::npos ? -1.0 : static_cast<double>(idx)};
        }
        case MethodId::Slice:
        case MethodId::Substring: {
            const auto len = static_cast<std::int64_t>(s.size());
            auto clamp_idx = [len](double d) noexcept -> std::int64_t {
                if (!std::isfinite(d)) {
                    if (std::isnan(d)) return 0;
                    return d < 0.0 ? -len : len;
                }
                if (d <= static_cast<double>(-len)) return -len;
                if (d >= static_cast<double>(len)) return len;
                return static_cast<std::int64_t>(d);
            };
            std::int64_t st = args.empty() ? 0 : clamp_idx(args[0].is_num() ? args[0].as_num_unchecked() : 0.0);
            std::int64_t ed = (args.size() < 2 || args[1].is_undef()) ? len : clamp_idx(args[1].is_num() ? args[1].as_num_unchecked() : 0.0);
            if (st < 0) st = std::max<std::int64_t>(0, len + st);
            if (ed < 0) ed = std::max<std::int64_t>(0, len + ed);
            st = std::clamp<std::int64_t>(st, 0, len);
            ed = std::clamp<std::int64_t>(ed, st, len);
            return JsVal{arena.new_string(std::string_view(s.data() + st, static_cast<std::size_t>(ed - st)))};
        }
        case MethodId::Replace:
        case MethodId::ReplaceAll: {
            if (args.size() < 2) return JsVal{&s};
            std::string tmp_from, tmp_to;
            std::string_view from = arg_sv(0, tmp_from);
            std::string_view to = arg_sv(1, tmp_to);
            const bool single = (mid == MethodId::Replace);
            if (from.empty()) {
                if (!single) return JsVal{&s};
                std::string out;
                out.reserve(to.size() + s.size());
                out.append(to);
                out.append(s);
                return JsVal{arena.new_string(std::move(out))};
            }
            std::string out;
            out.reserve(s.size());
            std::size_t pos = 0;
            while (true) {
                auto f = s.find(from, pos);
                if (f == std::string::npos) {
                    out.append(s.data() + pos, s.size() - pos);
                    break;
                }
                out.append(s.data() + pos, f - pos);
                out.append(to);
                pos = f + from.size();
                l.tick(to.size());
                if (single) {
                    out.append(s.data() + pos, s.size() - pos);
                    break;
                }
            }
            return JsVal{arena.new_string(std::move(out))};
        }
        case MethodId::Split: {
            std::string tmp_sep;
            std::string_view sep = arg_sv(0, tmp_sep);
            JsArr* arr = arena.new_arr();
            if (sep.empty()) {
                arr->items.reserve(std::min<std::size_t>(s.size(), 65536));
                for (char c : s) {
                    if (arr->items.size() >= 65536) throw JsError("MaxArraySize exceeded");
                    arr->items.push_back(JsVal{arena.new_string(std::string_view(&c, 1))});
                }
            } else {
                std::size_t pos = 0;
                while (true) {
                    if (arr->items.size() >= 65536) throw JsError("MaxArraySize exceeded");
                    auto f = s.find(sep, pos);
                    if (f == std::string::npos) {
                        arr->items.push_back(JsVal{arena.new_string(std::string_view(s).substr(pos))});
                        break;
                    }
                    arr->items.push_back(JsVal{arena.new_string(std::string_view(s).substr(pos, f - pos))});
                    pos = f + sep.size();
                }
            }
            l.tick(arr->items.size() * 16);
            return JsVal{arr};
        }
        default:
            throw JsError("Unsupported string method: " + std::string(prop));
    }
}

JsVal call_array_method_id(JsArr* arr, MethodId mid, std::string_view prop, std::span<const JsVal> args, RuntimeLimits& l) {
    JsArena& arena = tls_js_arena();
    switch (mid) {
        case MethodId::Join: {
            std::string sep_tmp;
            std::string_view sep = (args.empty() || args[0].is_undef())
                ? std::string_view(",")
                : (args[0].is_str() ? std::string_view(args[0].as_str_unchecked()) : std::string_view(sep_tmp = args[0].to_str()));
            const std::size_t n = arr->items.size();
            if (n == 0) return JsVal{&kJsStrEmpty};
            std::string* dst = arena.strings.alloc_raw();
            dst->clear();
            std::size_t total = (n - 1) * sep.size();
            bool all_str = true;
            for (std::size_t i = 0; i < n; ++i) {
                const JsVal& item = arr->items[i];
                if (item.is_str()) total += item.as_str_unchecked().size();
                else if (!item.is_undef() && !item.is_null()) { all_str = false; total += 16; }
                else { all_str = false; }
            }
            dst->reserve(total);
            if (all_str) [[likely]] {
                for (std::size_t i = 0; i < n; ++i) {
                    if (i > 0 && !sep.empty()) dst->append(sep.data(), sep.size());
                    const auto& s = arr->items[i].as_str_unchecked();
                    dst->append(s.data(), s.size());
                }
                l.tick(n * 8);
                return JsVal{static_cast<const std::string*>(dst)};
            }
            for (std::size_t i = 0; i < n; ++i) {
                if (i > 0 && !sep.empty()) dst->append(sep.data(), sep.size());
                const JsVal& item = arr->items[i];
                if (item.is_str()) {
                    const auto& s = item.as_str_unchecked();
                    dst->append(s.data(), s.size());
                } else if (!item.is_undef() && !item.is_null()) {
                    dst->append(item.to_str());
                }
                l.tick(8);
            }
            return JsVal{static_cast<const std::string*>(dst)};
        }
        case MethodId::Push: {
            if (arr->frozen) throw JsError("Frozen array");
            for (const auto& a : args) {
                if (arr->items.size() >= 65536) throw JsError("MaxArraySize exceeded");
                arr->items.push_back(a);
            }
            return JsVal{static_cast<double>(arr->items.size())};
        }
        case MethodId::Map:
        case MethodId::Filter:
        case MethodId::Every: {
            if (args.empty() || !args[0].is_fn()) {
                throw JsError(mid == MethodId::Map ? "map expects function"
                                                   : (mid == MethodId::Filter ? "filter expects function" : "every expects function"));
            }
            return js_vm_run_array_cb(args[0].as_fn_unchecked(), arr, mid, l);
        }
        default:
            throw JsError("Unsupported array method: " + std::string(prop));
    }
}

JsVal eval_member_or_method(const JsVal& recv, const std::string& prop) {
    JsArena& arena = tls_js_arena();
    if (recv.is_str()) {
        const auto& s = recv.as_str_unchecked();
        if (prop == "length") return JsVal{static_cast<double>(utf16_length(s))};
        const MethodId mid = resolve_method_id(prop);
        JsFn* mfn = arena.new_fn();
        const std::string* sptr = &s;
        mfn->native_closure = [sptr, mid, prop](RuntimeLimits& l, std::span<const JsVal> args) -> JsVal {
            return call_string_method_id(*sptr, mid, prop, args, l);
        };
        return JsVal{mfn};
    }
    if (recv.is_arr()) {
        JsArr* arr = recv.as_arr_unchecked();
        if (prop == "length") return JsVal{static_cast<double>(arr->items.size())};
        const MethodId mid = resolve_method_id(prop);
        JsFn* mfn = arena.new_fn();
        mfn->native_closure = [arr, mid, prop](RuntimeLimits& l, std::span<const JsVal> args) -> JsVal {
            return call_array_method_id(arr, mid, prop, args, l);
        };
        return JsVal{mfn};
    }
    if (recv.is_obj()) {
        return recv.as_obj_unchecked()->get(prop);
    }
    throw JsError("Cannot read property '" + prop + "' of primitive/undefined");
}

// =============================================================================
// JSON <-> JS & Immutable Frozen Deterministic Stdlib Singleton
// =============================================================================
JsVal json_to_js(const json::Value& jv, JsArena& arena) {
    if (jv.is_null()) return JsVal{nullptr};
    if (jv.is_bool()) return JsVal{jv.as_bool()};
    if (jv.is_number()) return JsVal{jv.as_f64()};
    if (jv.is_string()) return JsVal{arena.new_string(jv.as_str())};
    if (jv.is_array()) {
        JsArr* a = arena.new_arr(jv.as_array().size());
        for (const auto& el : jv.as_array()) a->items.push_back(json_to_js(el, arena));
        return JsVal{a};
    }
    JsObj* o = arena.new_obj(jv.as_object().size());
    for (const auto& [k, v] : jv.as_object()) o->set(k, json_to_js(v, arena));
    return JsVal{o};
}

// Direct zero-DOM JSON serializer for JsVal (eliminates intermediate json::Value tree allocs!)
void append_js_json(const JsVal& v, std::string& out, int depth = 0) {
    if (depth > 16 || v.is_undef() || v.is_null()) {
        out.append("null", 4);
        return;
    }
    if (v.is_bool()) {
        if (v.as_bool_unchecked()) out.append("true", 4);
        else out.append("false", 5);
        return;
    }
    if (v.is_num()) {
        const double d = v.as_num_unchecked();
        if (!std::isfinite(d)) {
            out.append("null", 4);
            return;
        }
        if (std::floor(d) == d && std::abs(d) < 1e15) {
            char buf[32];
            auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), static_cast<std::int64_t>(d));
            if (ec == std::errc{}) [[likely]] {
                out.append(buf, static_cast<std::size_t>(p - buf));
                return;
            }
        }
        {
            char buf[48];
            auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), d);
            if (ec == std::errc{}) [[likely]] {
                out.append(buf, static_cast<std::size_t>(p - buf));
                return;
            }
        }
        out += json::stringify(json::Value(d));
        return;
    }
    if (v.is_str()) {
        json::append_quoted_string(out, v.as_str_unchecked());
        return;
    }
    if (v.is_arr()) {
        out.push_back('[');
        const auto& items = v.as_arr_unchecked()->items;
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (i > 0) out.push_back(',');
            append_js_json(items[i], out, depth + 1);
        }
        out.push_back(']');
        return;
    }
    if (v.is_obj()) {
        out.push_back('{');
        const auto& props = v.as_obj_unchecked()->props;
        for (std::size_t i = 0; i < props.size(); ++i) {
            if (i > 0) out.push_back(',');
            json::append_quoted_string(out, props[i].first);
            out.push_back(':');
            append_js_json(props[i].second, out, depth + 1);
        }
        out.push_back('}');
        return;
    }
    out.append("null", 4);
}

[[nodiscard]] std::string stringify_js_to_json(const JsVal& v) {
    std::string out;
    out.reserve(64);
    append_js_json(v, out, 0);
    return out;
}

JsArena& stdlib_js_arena() {
    static JsArena arena;
    return arena;
}

JsVal make_native_fn(NativeFnPtr p, JsArena& arena) {
    return JsVal{arena.new_fn(nullptr, p)};
}

struct JsStdlib {
    std::vector<std::pair<std::string, JsVal>> entries;

    [[nodiscard]] std::optional<JsVal> try_get(std::string_view name) const {
        for (const auto& [k, v] : entries) {
            if (k == name) return v;
        }
        if (name == "undefined" || name == "Date" || name == "Temporal" ||
            name == "SharedArrayBuffer" || name == "Atomics") {
            return JsVal{};
        }
        return std::nullopt;
    }

    static JsStdlib build() {
        JsArena& sa = stdlib_js_arena();
        JsStdlib g;
        g.entries.emplace_back("Error", make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            if (args.empty()) return JsVal{&kJsStrError};
            if (args[0].is_str()) return args[0];
            return JsVal{tls_js_arena().new_string(args[0].to_str())};
        }, sa));
        g.entries.emplace_back("String", make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            if (args.empty()) return JsVal{&kJsStrEmpty};
            if (args[0].is_str()) return args[0];
            return JsVal{tls_js_arena().new_string(args[0].to_str())};
        }, sa));
        g.entries.emplace_back("Number", make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            if (args.empty()) return JsVal{0.0};
            if (args[0].is_num()) return args[0];
            if (args[0].is_bool()) return JsVal{args[0].as_bool_unchecked() ? 1.0 : 0.0};
            return JsVal{std::strtod(args[0].to_str().c_str(), nullptr)};
        }, sa));
        g.entries.emplace_back("RegExp", make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            std::string pat_tmp, flags_tmp;
            std::string_view pat;
            if (!args.empty()) {
                if (args[0].is_str()) pat = args[0].as_str_unchecked();
                else { pat_tmp = args[0].to_str(); pat = pat_tmp; }
            }
            if (pat.size() > 1024) throw JsError("RegExp pattern too long");
            bool icase = false;
            if (args.size() >= 2) {
                std::string_view fl;
                if (args[1].is_str()) fl = args[1].as_str_unchecked();
                else { flags_tmp = args[1].to_str(); fl = flags_tmp; }
                icase = (fl.find('i') != std::string_view::npos);
            }
            JsObj* re_obj = tls_js_arena().new_obj();
            re_obj->regex_data = get_cached_regexp(pat, icase);
            return JsVal{re_obj};
        }, sa));

        JsObj* json_ns = sa.new_obj();
        json_ns->set("parse", make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            if (args.empty()) throw JsError("JSON.parse requires input");
            auto p = json::parse(args[0].to_str());
            if (!p) throw JsError("Invalid JSON");
            return json_to_js(*p, tls_js_arena());
        }, sa));
        json_ns->set("stringify", make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            if (args.empty()) return JsVal{&kJsStrNullJson};
            return JsVal{tls_js_arena().new_string(stringify_js_to_json(args[0]))};
        }, sa));
        json_ns->frozen = true;
        g.entries.emplace_back("JSON", JsVal{json_ns});

        JsVal keys_fn = make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            JsArena& arena = tls_js_arena();
            JsArr* arr = arena.new_arr();
            if (!args.empty() && args[0].is_obj()) {
                for (const auto& [k, _] : args[0].as_obj_unchecked()->props) {
                    arr->items.push_back(JsVal{arena.new_string(k)});
                }
            }
            return JsVal{arr};
        }, sa);
        JsObj* obj_ns = sa.new_obj();
        obj_ns->set("freeze", make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            if (args.empty()) return JsVal{};
            if (args[0].is_obj()) args[0].as_obj_unchecked()->frozen = true;
            else if (args[0].is_arr()) args[0].as_arr_unchecked()->frozen = true;
            return args[0];
        }, sa));
        obj_ns->set("hasOwn", make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            if (args.size() < 2 || !args[0].is_obj()) return JsVal{false};
            if (args[1].is_str()) return JsVal{args[0].as_obj_unchecked()->has_own(args[1].as_str_unchecked())};
            return JsVal{args[0].as_obj_unchecked()->has_own(args[1].to_str())};
        }, sa));
        obj_ns->set("keys", keys_fn);
        obj_ns->frozen = true;
        g.entries.emplace_back("Object", JsVal{obj_ns});

        JsObj* reflect_ns = sa.new_obj();
        reflect_ns->set("ownKeys", keys_fn);
        reflect_ns->frozen = true;
        g.entries.emplace_back("Reflect", JsVal{reflect_ns});

        JsObj* math_ns = sa.new_obj();
        math_ns->set("floor", make_native_fn([](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
            return JsVal{std::floor(a.empty() || !a[0].is_num() ? 0.0 : a[0].as_num_unchecked())};
        }, sa));
        math_ns->set("ceil", make_native_fn([](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
            return JsVal{std::ceil(a.empty() || !a[0].is_num() ? 0.0 : a[0].as_num_unchecked())};
        }, sa));
        math_ns->set("round", make_native_fn([](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
            return JsVal{std::round(a.empty() || !a[0].is_num() ? 0.0 : a[0].as_num_unchecked())};
        }, sa));
        math_ns->set("trunc", make_native_fn([](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
            return JsVal{std::trunc(a.empty() || !a[0].is_num() ? 0.0 : a[0].as_num_unchecked())};
        }, sa));
        math_ns->set("abs", make_native_fn([](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
            return JsVal{std::fabs(a.empty() || !a[0].is_num() ? 0.0 : a[0].as_num_unchecked())};
        }, sa));
        math_ns->set("sqrt", make_native_fn([](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
            return JsVal{std::sqrt(a.empty() || !a[0].is_num() ? 0.0 : a[0].as_num_unchecked())};
        }, sa));
        math_ns->set("min", make_native_fn([](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
            double m = a.empty() ? 0.0 : (a[0].is_num() ? a[0].as_num_unchecked() : 0.0);
            for (std::size_t i = 1; i < a.size(); ++i) if (a[i].is_num()) m = std::min(m, a[i].as_num_unchecked());
            return JsVal{m};
        }, sa));
        math_ns->set("max", make_native_fn([](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
            double m = a.empty() ? 0.0 : (a[0].is_num() ? a[0].as_num_unchecked() : 0.0);
            for (std::size_t i = 1; i < a.size(); ++i) if (a[i].is_num()) m = std::max(m, a[i].as_num_unchecked());
            return JsVal{m};
        }, sa));
        math_ns->set("random", make_native_fn([](RuntimeLimits&, std::span<const JsVal>) -> JsVal {
            throw JsError("unavailable");
        }, sa));
        math_ns->frozen = true;
        g.entries.emplace_back("Math", JsVal{math_ns});
        return g;
    }
};

const JsStdlib& js_stdlib() {
    static const JsStdlib inst = JsStdlib::build();
    return inst;
}

// =============================================================================
// Register-Frame Bytecode VM (Zero Heap Allocs per Call/Loop, Zero-EH Flow!)
// =============================================================================
struct ActiveTry {
    const TryDesc* desc = nullptr;
    bool in_catch = false;
    bool in_finally = false;
    enum class Pending : std::uint8_t { None, Jump, Return, Throw } pending = Pending::None;
    std::uint16_t pending_unwind = 0;
    std::size_t pending_pc = 0;
    JsVal pending_val{};
    std::string pending_err;
};

struct JsVmFrame {
    const JsProto* proto = nullptr;
    const JsFn* fn = nullptr;
    std::size_t pc = 0;
    std::size_t base = 0;
    std::uint16_t ret_slot = 0;
    std::uint64_t owned_str_mask = 0;
    std::vector<JsVal*> boxes;
    std::vector<ActiveTry> tries;
};

struct JsVmPool {
    std::vector<JsVal> stack;
    std::array<JsVmFrame, MaxRecursionDepth + 6> frames{};
    std::size_t active_top = 0;
    std::size_t active_fp = 0;
    JsVmPool() { stack.resize(1024); }
};

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wgnu-label-as-value"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif

struct JsVmRunState {
    JsVmPool& pool;
    JsArena& arena;
    const JsStdlib& stdlib;
    RuntimeLimits& lim;
    std::optional<JsVal>* out_export;
    std::size_t entry_fp;
    std::size_t& fp;
    std::size_t& high_water;
    std::size_t& max_fp_used;

    void ensure_stack(std::size_t needed) {
        if (needed > pool.stack.size()) [[unlikely]] {
            if (needed > 32768) throw JsError("JS stack overflow", true);
            pool.stack.resize(std::max(pool.stack.size() * 2, needed + 64));
        }
        if (needed > high_water) high_water = needed;
    }

    void init_frame(std::size_t fidx, const JsFn* fn, std::size_t base, std::size_t nargs,
                    std::uint16_t ret_slot, const JsVal* ext_args) {
        if (fidx > max_fp_used) max_fp_used = fidx;
        JsVmFrame& f = pool.frames[fidx];
        const JsProto* pr = fn->proto;
        f.proto = pr;
        f.fn = fn;
        f.pc = 0;
        f.base = base;
        f.ret_slot = ret_slot;
        ensure_stack(base + pr->max_regs + 4);
        if (ext_args != nullptr) {
            const std::size_t copy_n = std::min<std::size_t>(nargs, pr->num_params);
            for (std::size_t i = 0; i < copy_n; ++i) pool.stack[base + i] = ext_args[i];
        }
        for (std::size_t i = nargs; i < pr->num_params; ++i) pool.stack[base + i].set_undef();
        if (pr->num_boxes > 0) [[unlikely]] f.boxes.resize(pr->num_boxes);
        else if (!f.boxes.empty()) f.boxes.clear();
        if (!f.tries.empty()) f.tries.clear();
        pool.active_top = base + pr->max_regs;
        pool.active_fp = fidx + 1;
    }

    std::optional<JsVal> try_return(JsVal ret_val) {
        JsVmFrame& cf = pool.frames[fp];
        while (!cf.tries.empty()) {
            ActiveTry& tr = cf.tries.back();
            if (!tr.in_finally && tr.desc->finally_pc != kNoPc) {
                tr.in_finally = true;
                tr.pending = ActiveTry::Pending::Return;
                tr.pending_val = ret_val;
                cf.pc = tr.desc->finally_pc;
                return std::nullopt;
            }
            cf.tries.pop_back();
        }
        if (fp == entry_fp) return ret_val;
        const std::uint16_t ret_slot = cf.ret_slot;
        --lim.recursion;
        --fp;
        JsVmFrame& caller = pool.frames[fp];
        pool.stack[caller.base + ret_slot] = ret_val;
        pool.active_top = caller.base + caller.proto->max_regs;
        pool.active_fp = fp + 1;
        return std::nullopt;
    }

    void try_jump(std::size_t target_pc, std::uint16_t max_unwind) {
        JsVmFrame& cf = pool.frames[fp];
        for (std::uint16_t u = 0; u < max_unwind && !cf.tries.empty(); ++u) {
            ActiveTry& tr = cf.tries.back();
            if (!tr.in_finally && tr.desc->finally_pc != kNoPc) {
                tr.in_finally = true;
                tr.pending = ActiveTry::Pending::Jump;
                tr.pending_unwind = static_cast<std::uint16_t>(max_unwind - 1 - u);
                tr.pending_pc = target_pc;
                cf.pc = tr.desc->finally_pc;
                return;
            }
            cf.tries.pop_back();
        }
        cf.pc = target_pc;
    }
};

// Zero-try/catch computed-goto dispatch kernel with back-edge/call fuel accounting!
// Neither ip nor steps_rem is ever address-taken -> LLVM keeps all hot VM state in pure hardware registers!
[[gnu::noinline]] JsVal js_vm_dispatch_inner(JsVmRunState& st) {
    JsVmPool& pool = st.pool;
    JsArena& arena = st.arena;
    const JsStdlib& stdlib = st.stdlib;
    RuntimeLimits& lim = st.lim;
    std::optional<JsVal>* out_export = st.out_export;
    const std::size_t entry_fp = st.entry_fp;

    std::size_t fp = st.fp;
    JsVmFrame* cf = &pool.frames[fp];
    const JsProto* pr = cf->proto;
    const Instr* code = pr->code.data();
    const Instr* ip = code + cf->pc;
    const JsVal* consts = pr->consts.data();
    JsVal* regs = pool.stack.data() + cf->base;
    std::uint64_t owned_str_mask = 0;
    auto clear_owned = [&](std::uint16_t r) noexcept {
        if (r < 64) owned_str_mask &= ~(1ULL << r);
    };
    auto set_owned = [&](std::uint16_t r) noexcept {
        if (r < 64) owned_str_mask |= (1ULL << r);
    };
    auto clear_owned_range = [&](std::uint16_t start, std::uint16_t count) noexcept {
        for (std::uint16_t k = 0; k < count; ++k) {
            const std::uint16_t r = static_cast<std::uint16_t>(start + k);
            if (r >= 64) break;
            owned_str_mask &= ~(1ULL << r);
        }
    };
    auto append_val_to_str = [](std::string& dst, const JsVal& v) {
        if (v.is_str()) {
            dst.append(v.as_str_unchecked());
        } else if (v.is_num()) {
            const double d = v.as_num_unchecked();
            if (std::floor(d) == d && std::abs(d) < 1e15) {
                char buf[32];
                auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), static_cast<std::int64_t>(d));
                (void)ec;
                dst.append(buf, static_cast<std::size_t>(p - buf));
            } else {
                dst.append(v.to_str());
            }
        } else {
            dst.append(v.to_str());
        }
    };

    std::ptrdiff_t steps_rem = 0;
    std::ptrdiff_t step_batch = 0;

    auto reload_steps = [&]() noexcept {
        if (lim.statements >= MaxStatements) [[unlikely]] {
            steps_rem = 1;
            step_batch = 1;
            return;
        }
        const std::ptrdiff_t batch = static_cast<std::ptrdiff_t>(
            std::min<std::size_t>(4096uz, (MaxStatements - lim.statements) + 1uz));
        steps_rem = batch;
        step_batch = batch;
    };
    auto sync_steps = [&]() noexcept {
        st.fp = fp;
        cf->pc = static_cast<std::size_t>(ip - code);
        const std::ptrdiff_t used = step_batch - steps_rem;
        if (used > 0) lim.statements += static_cast<std::size_t>(used);
        step_batch = steps_rem;
        pool.active_top = cf->base + pr->max_regs;
        pool.active_fp = fp + 1;
    };
    auto slow_step_check = [&]() {
        sync_steps();
        if (lim.statements > MaxStatements) [[unlikely]] throw JsError("Statement budget exceeded", true);
        if (fast_monotonic_ticks() > lim.deadline_ticks) [[unlikely]] throw JsError("Execution timeout", true);
        reload_steps();
    };
    auto charge_steps = [&](std::ptrdiff_t n) {
        steps_rem -= n;
        if (steps_rem <= 0) [[unlikely]] slow_step_check();
    };
    auto charge_mem = [&](std::size_t bytes) {
        lim.approx_bytes += bytes;
        if (lim.approx_bytes > MaxMemoryBytes) [[unlikely]] {
            sync_steps();
            throw JsError("Memory budget exceeded", true);
        }
    };
    reload_steps();

    Instr ins{};

#if defined(__GNUC__) || defined(__clang__)
    static constexpr std::size_t kNumOps = static_cast<std::size_t>(Op::Throw) + 1;
    static_assert(kNumOps == 67);
    static const void* const kDispatch[kNumOps] = {
        &&L_LoadUndef, &&L_LoadNull, &&L_LoadBool, &&L_LoadK, &&L_Move,
        &&L_GetGlobal, &&L_TypeofGlobal, &&L_ThrowConst, &&L_ThrowRef,
        &&L_NewBox, &&L_LoadBox, &&L_StoreBox, &&L_GetUpval, &&L_SetUpval,
        &&L_NewObj, &&L_NewArr, &&L_ArrPushReg, &&L_GetProp, &&L_SetProp, &&L_GetIdx,
        &&L_Add, &&L_Sub, &&L_Mul, &&L_Div, &&L_Mod,
        &&L_AddK, &&L_SubK, &&L_MulK, &&L_ModK, &&L_IncLocal,
        &&L_Not, &&L_Neg, &&L_Pos, &&L_Typeof,
        &&L_Eq, &&L_Neq, &&L_Lt, &&L_Le, &&L_Gt, &&L_Ge, &&L_EqK, &&L_LeK,
        &&L_Jmp, &&L_JmpFalse, &&L_JmpTrue, &&L_JmpNullish, &&L_JmpNotNullish, &&L_JmpNotUndef,
        &&L_ForOfPrep, &&L_ForOfNext, &&L_ForInPrep, &&L_ForInNext,
        &&L_Closure, &&L_Call, &&L_CallMethod, &&L_Return, &&L_ExportDefault,
        &&L_EnterTry, &&L_LeaveTry, &&L_LeaveTryFinally, &&L_EndFinally, &&L_ExitViaTry,
        &&L_JmpNeqK, &&L_JmpGtK, &&L_JmpModNeq0, &&L_ForIncLeK, &&L_Throw,
    };
    #define JS_DISPATCH() \
        do { \
            ins = *ip++; \
            goto *kDispatch[static_cast<std::size_t>(ins.op)]; \
        } while (0)
    #define JS_CASE(name) L_##name:
    JS_DISPATCH();
#else
    for (;;) {
        ins = *ip++;
        switch (ins.op) {
    #define JS_DISPATCH() continue
    #define JS_CASE(name) case Op::name:
#endif

        JS_CASE(LoadUndef) {
            clear_owned(ins.a);
            regs[ins.a].set_undef();
            JS_DISPATCH();
        }
        JS_CASE(LoadNull) {
            clear_owned(ins.a);
            regs[ins.a].set_null();
            JS_DISPATCH();
        }
        JS_CASE(LoadBool) {
            clear_owned(ins.a);
            regs[ins.a].set_bool(ins.b != 0);
            JS_DISPATCH();
        }
        JS_CASE(LoadK) {
            clear_owned(ins.a);
            regs[ins.a] = consts[ins.b];
            JS_DISPATCH();
        }
        JS_CASE(Move) {
            if (ins.a != ins.b) {
                clear_owned(ins.a);
                clear_owned(ins.b);
                regs[ins.a] = regs[ins.b];
            }
            JS_DISPATCH();
        }
        JS_CASE(GetGlobal) {
            auto v = stdlib.try_get(pr->names[ins.b]);
            if (!v) [[unlikely]] { sync_steps(); throw JsError("ReferenceError: " + pr->names[ins.b]); }
            clear_owned(ins.a);
            regs[ins.a] = *v;
            JS_DISPATCH();
        }
        JS_CASE(TypeofGlobal) {
            clear_owned(ins.a);
            auto v = stdlib.try_get(pr->names[ins.b]);
            if (!v || v->is_undef()) regs[ins.a].set_str(&kJsStrUndefined);
            else if (v->is_bool()) regs[ins.a].set_str(&kJsStrBoolean);
            else if (v->is_num()) regs[ins.a].set_str(&kJsStrNumber);
            else if (v->is_str()) regs[ins.a].set_str(&kJsStrString);
            else if (v->is_fn()) regs[ins.a].set_str(&kJsStrFunction);
            else regs[ins.a].set_str(&kJsStrObject);
            JS_DISPATCH();
        }
        JS_CASE(ThrowConst) {
            sync_steps();
            throw JsError("TypeError: Assignment to constant variable");
        }
        JS_CASE(ThrowRef) {
            sync_steps();
            throw JsError("ReferenceError in strict mode: " + pr->names[ins.a]);
        }

        JS_CASE(NewBox) {
            if (ins.b != kNoSlot) clear_owned(ins.b);
            cf->boxes[ins.a] = arena.new_box(ins.b == kNoSlot ? JsVal{} : regs[ins.b]);
            JS_DISPATCH();
        }
        JS_CASE(LoadBox) {
            clear_owned(ins.a);
            regs[ins.a] = *cf->boxes[ins.b];
            JS_DISPATCH();
        }
        JS_CASE(StoreBox) {
            clear_owned(ins.b);
            *cf->boxes[ins.a] = regs[ins.b];
            JS_DISPATCH();
        }
        JS_CASE(GetUpval) {
            clear_owned(ins.a);
            regs[ins.a] = *cf->fn->upvals[ins.b];
            JS_DISPATCH();
        }
        JS_CASE(SetUpval) {
            clear_owned(ins.b);
            *cf->fn->upvals[ins.a] = regs[ins.b];
            JS_DISPATCH();
        }

        JS_CASE(NewObj) {
            clear_owned(ins.a);
            JsObj* o = arena.new_obj(ins.b);
            charge_mem(static_cast<std::size_t>(ins.b) * 32);
            regs[ins.a].set_obj(o);
            JS_DISPATCH();
        }
        JS_CASE(NewArr) {
            clear_owned(ins.a);
            JsArr* a = arena.new_arr(ins.b);
            charge_mem(static_cast<std::size_t>(ins.b) * 16);
            regs[ins.a].set_arr(a);
            JS_DISPATCH();
        }
        JS_CASE(ArrPushReg) {
            clear_owned(ins.b);
            regs[ins.a].as_arr_unchecked()->items.push_back(regs[ins.b]);
            JS_DISPATCH();
        }
        JS_CASE(GetProp) {
            clear_owned(ins.a);
            const JsVal recv = regs[ins.b];
            if (recv.is_obj()) [[likely]] {
                regs[ins.a] = recv.as_obj_unchecked()->get(pr->names[ins.c]);
            } else if (recv.is_arr()) {
                if (pr->names[ins.c] == "length") [[likely]] {
                    regs[ins.a].set_num(static_cast<double>(recv.as_arr_unchecked()->items.size()));
                } else {
                    regs[ins.a] = eval_member_or_method(recv, pr->names[ins.c]);
                }
            } else if (recv.is_str()) {
                if (pr->names[ins.c] == "length") [[likely]] {
                    regs[ins.a].set_num(static_cast<double>(utf16_length(recv.as_str_unchecked())));
                } else {
                    regs[ins.a] = eval_member_or_method(recv, pr->names[ins.c]);
                }
            } else if (ins.flags != 0 && (recv.is_undef() || recv.is_null())) {
                regs[ins.a].set_undef();
            } else {
                sync_steps();
                regs[ins.a] = eval_member_or_method(recv, pr->names[ins.c]);
            }
            JS_DISPATCH();
        }
        JS_CASE(SetProp) {
            clear_owned(ins.c);
            const JsVal recv = regs[ins.a];
            if (!recv.is_obj()) [[unlikely]] { sync_steps(); throw JsError("Cannot set property on non-object"); }
            JsObj* o = recv.as_obj_unchecked();
            if (o->frozen) [[unlikely]] { sync_steps(); throw JsError("Cannot modify frozen object"); }
            o->set(pr->names[ins.b], regs[ins.c]);
            JS_DISPATCH();
        }
        JS_CASE(GetIdx) {
            clear_owned(ins.a);
            const JsVal recv = regs[ins.b];
            const JsVal idx = regs[ins.c];
            if (recv.is_arr() && idx.is_num()) {
                const double d = idx.as_num_unchecked();
                const auto& items = recv.as_arr_unchecked()->items;
                if (d >= 0.0 && d < static_cast<double>(items.size())) {
                    const auto i = static_cast<std::size_t>(d);
                    if (static_cast<double>(i) == d) {
                        regs[ins.a] = items[i];
                    } else {
                        regs[ins.a].set_undef();
                    }
                } else {
                    regs[ins.a].set_undef();
                }
            } else if (recv.is_obj()) {
                regs[ins.a] = idx.is_str()
                    ? recv.as_obj_unchecked()->get(idx.as_str_unchecked())
                    : recv.as_obj_unchecked()->get(idx.to_str());
            } else {
                regs[ins.a].set_undef();
            }
            JS_DISPATCH();
        }

        JS_CASE(Add) {
            const JsVal l = regs[ins.b];
            const JsVal r = regs[ins.c];
            if (l.is_num() && r.is_num()) [[likely]] {
                clear_owned(ins.a);
                regs[ins.a].set_num(l.as_num_unchecked() + r.as_num_unchecked());
            } else if (l.is_str() || r.is_str()) {
                if (l.is_str() && ins.a == ins.b && ins.a < 64 && ((owned_str_mask >> ins.a) & 1ULL) != 0ULL) [[likely]] {
                    auto* dst = const_cast<std::string*>(l.u.str);
                    const std::size_t before = dst->size();
                    if (ins.c == ins.a) {
                        dst->reserve(before * 2);
                        dst->append(dst->data(), before);
                    } else {
                        append_val_to_str(*dst, r);
                    }
                    charge_mem(dst->size() - before);
                } else {
                    std::string cat;
                    if (l.is_str() && r.is_str()) {
                        const auto& ls = l.as_str_unchecked();
                        const auto& rs = r.as_str_unchecked();
                        cat.reserve(ls.size() + rs.size());
                        cat.append(ls);
                        cat.append(rs);
                    } else {
                        append_val_to_str(cat, l);
                        append_val_to_str(cat, r);
                    }
                    charge_mem(cat.size());
                    regs[ins.a].set_str(arena.new_string(std::move(cat)));
                    set_owned(ins.a);
                }
            } else {
                clear_owned(ins.a);
                regs[ins.a].set_num((l.is_num() ? l.as_num_unchecked() : 0.0) +
                                    (r.is_num() ? r.as_num_unchecked() : 0.0));
            }
            JS_DISPATCH();
        }
        JS_CASE(Sub) {
            regs[ins.a].set_num((regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0) -
                                (regs[ins.c].is_num() ? regs[ins.c].as_num_unchecked() : 0.0));
            JS_DISPATCH();
        }
        JS_CASE(Mul) {
            regs[ins.a].set_num((regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0) *
                                (regs[ins.c].is_num() ? regs[ins.c].as_num_unchecked() : 0.0));
            JS_DISPATCH();
        }
        JS_CASE(Div) {
            regs[ins.a].set_num((regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0) /
                                (regs[ins.c].is_num() ? regs[ins.c].as_num_unchecked() : 0.0));
            JS_DISPATCH();
        }
        JS_CASE(Mod) {
            regs[ins.a].set_num(js_fmod(regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0,
                                        regs[ins.c].is_num() ? regs[ins.c].as_num_unchecked() : 0.0));
            JS_DISPATCH();
        }

        JS_CASE(AddK) {
            const JsVal l = regs[ins.b];
            const double rk = consts[ins.c].as_num_unchecked();
            if (l.is_num()) [[likely]] {
                clear_owned(ins.a);
                regs[ins.a].set_num(l.as_num_unchecked() + rk);
            } else if (l.is_str()) {
                if (ins.a == ins.b && ins.a < 64 && ((owned_str_mask >> ins.a) & 1ULL) != 0ULL) [[likely]] {
                    auto* dst = const_cast<std::string*>(l.u.str);
                    const std::size_t before = dst->size();
                    append_val_to_str(*dst, consts[ins.c]);
                    charge_mem(dst->size() - before);
                } else {
                    std::string cat = l.as_str_unchecked();
                    append_val_to_str(cat, consts[ins.c]);
                    charge_mem(cat.size());
                    regs[ins.a].set_str(arena.new_string(std::move(cat)));
                    set_owned(ins.a);
                }
            } else {
                clear_owned(ins.a);
                regs[ins.a].set_num(rk);
            }
            JS_DISPATCH();
        }
        JS_CASE(SubK) {
            regs[ins.a].set_num((regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0) -
                                consts[ins.c].as_num_unchecked());
            JS_DISPATCH();
        }
        JS_CASE(MulK) {
            regs[ins.a].set_num((regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0) *
                                consts[ins.c].as_num_unchecked());
            JS_DISPATCH();
        }
        JS_CASE(ModK) {
            const double ld = regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0;
            const JsFastModK fm = pr->const_fastmod[ins.c];
            if (fm.d != 0 && ld >= 0.0 && ld < 2147483648.0) [[likely]] {
                const auto li = static_cast<std::uint32_t>(ld);
                if (static_cast<double>(li) == ld) [[likely]] {
                    __extension__ using u128 = unsigned __int128;
                    const std::uint64_t lowbits = fm.c * static_cast<std::uint64_t>(li);
                    const auto rem = static_cast<std::uint32_t>((static_cast<u128>(lowbits) * fm.d) >> 64);
                    regs[ins.a].set_num(static_cast<double>(rem));
                    JS_DISPATCH();
                }
            }
            regs[ins.a].set_num(js_fmod(ld, consts[ins.c].as_num_unchecked()));
            JS_DISPATCH();
        }
        JS_CASE(IncLocal) {
            double v = regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0;
            regs[ins.b].set_num(ins.flags ? (v - 1.0) : (v + 1.0));
            regs[ins.a].set_num(v);
            JS_DISPATCH();
        }

        JS_CASE(Not) {
            regs[ins.a].set_bool(!regs[ins.b].truthy());
            JS_DISPATCH();
        }
        JS_CASE(Neg) {
            regs[ins.a].set_num(-(regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0));
            JS_DISPATCH();
        }
        JS_CASE(Pos) {
            regs[ins.a].set_num(regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0);
            JS_DISPATCH();
        }
        JS_CASE(Typeof) {
            clear_owned(ins.a);
            const JsVal v = regs[ins.b];
            if (v.is_undef()) regs[ins.a].set_str(&kJsStrUndefined);
            else if (v.is_bool()) regs[ins.a].set_str(&kJsStrBoolean);
            else if (v.is_num()) regs[ins.a].set_str(&kJsStrNumber);
            else if (v.is_str()) regs[ins.a].set_str(&kJsStrString);
            else if (v.is_fn()) regs[ins.a].set_str(&kJsStrFunction);
            else regs[ins.a].set_str(&kJsStrObject);
            JS_DISPATCH();
        }

        JS_CASE(Eq) {
            regs[ins.a].set_bool(js_strict_eq(regs[ins.b], regs[ins.c]));
            JS_DISPATCH();
        }
        JS_CASE(Neq) {
            regs[ins.a].set_bool(!js_strict_eq(regs[ins.b], regs[ins.c]));
            JS_DISPATCH();
        }
        JS_CASE(Lt) {
            regs[ins.a].set_bool((regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0) <
                                 (regs[ins.c].is_num() ? regs[ins.c].as_num_unchecked() : 0.0));
            JS_DISPATCH();
        }
        JS_CASE(Le) {
            regs[ins.a].set_bool((regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0) <=
                                 (regs[ins.c].is_num() ? regs[ins.c].as_num_unchecked() : 0.0));
            JS_DISPATCH();
        }
        JS_CASE(Gt) {
            regs[ins.a].set_bool((regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0) >
                                 (regs[ins.c].is_num() ? regs[ins.c].as_num_unchecked() : 0.0));
            JS_DISPATCH();
        }
        JS_CASE(Ge) {
            regs[ins.a].set_bool((regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0) >=
                                 (regs[ins.c].is_num() ? regs[ins.c].as_num_unchecked() : 0.0));
            JS_DISPATCH();
        }
        JS_CASE(EqK) {
            const JsVal lb = regs[ins.b];
            const JsVal kc = consts[ins.c];
            if (lb.is_num() && kc.is_num()) [[likely]] regs[ins.a].set_bool(lb.as_num_unchecked() == kc.as_num_unchecked());
            else regs[ins.a].set_bool(js_strict_eq(lb, kc));
            JS_DISPATCH();
        }
        JS_CASE(LeK) {
            regs[ins.a].set_bool((regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0) <=
                                 consts[ins.c].as_num_unchecked());
            JS_DISPATCH();
        }

        JS_CASE(Jmp) {
            const std::int32_t off = ins.sbx();
            ip += off;
            if (off < 0) charge_steps(static_cast<std::ptrdiff_t>(-off));
            JS_DISPATCH();
        }
        JS_CASE(JmpFalse) {
            if (!regs[ins.a].truthy()) {
                const std::int32_t off = ins.sbx();
                ip += off;
                if (off < 0) charge_steps(static_cast<std::ptrdiff_t>(-off));
            }
            JS_DISPATCH();
        }
        JS_CASE(JmpTrue) {
            if (regs[ins.a].truthy()) {
                const std::int32_t off = ins.sbx();
                ip += off;
                if (off < 0) charge_steps(static_cast<std::ptrdiff_t>(-off));
            }
            JS_DISPATCH();
        }
        JS_CASE(JmpNullish) {
            if (regs[ins.a].is_undef() || regs[ins.a].is_null()) ip += ins.sbx();
            JS_DISPATCH();
        }
        JS_CASE(JmpNotNullish) {
            if (!regs[ins.a].is_undef() && !regs[ins.a].is_null()) ip += ins.sbx();
            JS_DISPATCH();
        }
        JS_CASE(JmpNotUndef) {
            if (!regs[ins.a].is_undef()) ip += ins.sbx();
            JS_DISPATCH();
        }

        JS_CASE(ForOfPrep) {
            if (!regs[ins.a].is_arr()) { sync_steps(); throw JsError("for-of requires iterable array"); }
            regs[ins.a + 1].set_num(0.0);
            if (regs[ins.a].as_arr_unchecked()->items.empty()) ip += ins.sbx();
            JS_DISPATCH();
        }
        JS_CASE(ForOfNext) {
            const auto& items = regs[ins.a].as_arr_unchecked()->items;
            auto idx = static_cast<std::size_t>(regs[ins.a + 1].as_num_unchecked());
            if (idx >= items.size()) {
                ip += ins.sbx();
            } else {
                clear_owned(static_cast<std::uint16_t>(ins.a + 2));
                regs[ins.a + 2] = items[idx];
                regs[ins.a + 1].set_num(static_cast<double>(idx + 1));
            }
            JS_DISPATCH();
        }
        JS_CASE(ForInPrep) {
            regs[ins.a + 1].set_num(0.0);
            if (!regs[ins.a].is_obj() || regs[ins.a].as_obj_unchecked()->props.empty()) ip += ins.sbx();
            JS_DISPATCH();
        }
        JS_CASE(ForInNext) {
            const auto& props = regs[ins.a].as_obj_unchecked()->props;
            auto idx = static_cast<std::size_t>(regs[ins.a + 1].as_num_unchecked());
            if (idx >= props.size()) {
                ip += ins.sbx();
            } else {
                clear_owned(static_cast<std::uint16_t>(ins.a + 2));
                regs[ins.a + 2].set_str(arena.new_string(props[idx].first));
                regs[ins.a + 1].set_num(static_cast<double>(idx + 1));
            }
            JS_DISPATCH();
        }

        JS_CASE(Closure) {
            const JsProto* sub = pr->sub_protos[ins.b].get();
            JsFn* fn = arena.new_fn(sub, nullptr);
            if (!sub->upval_descs.empty()) {
                fn->upvals.reserve(sub->upval_descs.size());
                for (const auto& ud : sub->upval_descs) {
                    fn->upvals.push_back(ud.from_box ? cf->boxes[ud.idx] : cf->fn->upvals[ud.idx]);
                }
            }
            regs[ins.a].set_fn(fn);
            JS_DISPATCH();
        }
        JS_CASE(Call) {
            clear_owned_range(ins.a, static_cast<std::uint16_t>(ins.b + 1));
            const JsVal callee = regs[ins.a];
            if (!callee.is_fn()) [[unlikely]] { sync_steps(); throw JsError("Value is not callable"); }
            const JsFn* fn = callee.as_fn_unchecked();
            if (fn->native_ptr) [[unlikely]] {
                sync_steps();
                JsVal r;
                if (ins.b <= 4) {
                    std::array<JsVal, 4> sargs;
                    for (std::uint16_t i = 0; i < ins.b; ++i) sargs[i] = regs[ins.a + 1 + i];
                    r = fn->native_ptr(lim, std::span<const JsVal>(sargs.data(), ins.b));
                } else {
                    std::vector<JsVal> vargs(regs + ins.a + 1, regs + ins.a + 1 + ins.b);
                    r = fn->native_ptr(lim, vargs);
                }
                reload_steps();
                regs = pool.stack.data() + cf->base;
                regs[ins.a] = r;
                JS_DISPATCH();
            }
            if (fn->native_closure) [[unlikely]] {
                sync_steps();
                JsVal r;
                if (ins.b <= 4) {
                    std::array<JsVal, 4> sargs;
                    for (std::uint16_t i = 0; i < ins.b; ++i) sargs[i] = regs[ins.a + 1 + i];
                    r = fn->native_closure(lim, std::span<const JsVal>(sargs.data(), ins.b));
                } else {
                    std::vector<JsVal> vargs(regs + ins.a + 1, regs + ins.a + 1 + ins.b);
                    r = fn->native_closure(lim, vargs);
                }
                reload_steps();
                regs = pool.stack.data() + cf->base;
                regs[ins.a] = r;
                JS_DISPATCH();
            }
            // Zero-alloc JS-to-JS call frame push!
            if (++lim.recursion > MaxRecursionDepth || fp + 1 >= pool.frames.size()) [[unlikely]] {
                sync_steps();
                throw JsError("Recursion depth exceeded", true);
            }
            charge_steps(4);
            const JsProto* cpr = fn->proto;
            const Instr* next_code = cpr->code.data();
            cf->pc = static_cast<std::size_t>(ip - code);
            cf->owned_str_mask = owned_str_mask;
            const std::size_t new_base = cf->base + ins.a + 1;
            ++fp;
            if (cpr->num_boxes == 0 && ins.b == cpr->num_params &&
                new_base + cpr->max_regs + 4 <= pool.stack.size()) [[likely]] {
                if (fp > st.max_fp_used) st.max_fp_used = fp;
                JsVmFrame& nf = pool.frames[fp];
                nf.proto = cpr;
                nf.fn = fn;
                nf.pc = 0;
                nf.base = new_base;
                nf.ret_slot = ins.a;
                nf.owned_str_mask = 0;
                const std::size_t need_hw = new_base + cpr->max_regs + 4;
                if (need_hw > st.high_water) st.high_water = need_hw;
            } else {
                st.init_frame(fp, fn, new_base, ins.b, ins.a, nullptr);
                pool.frames[fp].owned_str_mask = 0;
            }
            cf = &pool.frames[fp];
            pr = cpr;
            code = next_code;
            ip = next_code;
            consts = pr->consts.data();
            regs = pool.stack.data() + cf->base;
            owned_str_mask = 0;
            JS_DISPATCH();
        }
        JS_CASE(CallMethod) {
            clear_owned_range(ins.a, static_cast<std::uint16_t>(ins.c + 1));
            const bool opt = (ins.flags & 0x80u) != 0;
            const auto mid = static_cast<MethodId>(ins.flags & 0x7Fu);
            const JsVal recv = regs[ins.a];
            if (opt && (recv.is_undef() || recv.is_null())) {
                sync_steps();
                throw JsError("Value is not callable");
            }
            if (recv.is_str()) {
                if (mid == MethodId::Trim) [[likely]] {
                    const std::string& s = recv.as_str_unchecked();
                    std::size_t a = 0, b = s.size();
                    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
                    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
                    if (a != 0 || b != s.size()) {
                        regs[ins.a].set_str(arena.new_string(std::string_view(s.data() + a, b - a)));
                    }
                    JS_DISPATCH();
                }
                if (mid == MethodId::Length) { sync_steps(); throw JsError("Value is not callable"); }
                sync_steps();
                const std::string& s = recv.as_str_unchecked();
                JsVal r = call_string_method_id(s, mid, pr->names[ins.b],
                    std::span<const JsVal>(regs + ins.a + 1, ins.c), lim);
                reload_steps();
                regs = pool.stack.data() + cf->base;
                regs[ins.a] = r;
                JS_DISPATCH();
            }
            if (recv.is_arr()) {
                if (mid == MethodId::Length) { sync_steps(); throw JsError("Value is not callable"); }
                sync_steps();
                JsArr* arr = recv.as_arr_unchecked();
                JsVal r;
                if (ins.c <= 4) {
                    std::array<JsVal, 4> sargs;
                    for (std::uint16_t i = 0; i < ins.c; ++i) sargs[i] = regs[ins.a + 1 + i];
                    r = call_array_method_id(arr, mid, pr->names[ins.b], std::span<const JsVal>(sargs.data(), ins.c), lim);
                } else {
                    std::vector<JsVal> vargs(regs + ins.a + 1, regs + ins.a + 1 + ins.c);
                    r = call_array_method_id(arr, mid, pr->names[ins.b], vargs, lim);
                }
                reload_steps();
                regs = pool.stack.data() + cf->base;
                regs[ins.a] = r;
                JS_DISPATCH();
            }
            if (recv.is_obj()) [[likely]] {
                const auto& obj = *recv.as_obj_unchecked();
                // Zero-alloc direct RegExp.test() fast path with Thompson NFA metering!
                if (mid == MethodId::Test && obj.regex_data) [[likely]] {
                    const auto& re = *obj.regex_data;
                    if (ins.c == 0) {
                        regs[ins.a].set_bool(re.test({}, &lim));
                    } else if (regs[ins.a + 1].is_str()) [[likely]] {
                        const auto& s = regs[ins.a + 1].as_str_unchecked();
                        if (s.size() > 16384) { sync_steps(); throw JsError("RegExp input too long"); }
                        charge_mem(s.size());
                        if (!re.use_fast_alts) sync_steps();
                        const bool matched = re.test(s, &lim);
                        if (!re.use_fast_alts) reload_steps();
                        regs[ins.a].set_bool(matched);
                    } else {
                        std::string s = regs[ins.a + 1].to_str();
                        if (s.size() > 16384) { sync_steps(); throw JsError("RegExp input too long"); }
                        charge_mem(s.size());
                        if (!re.use_fast_alts) sync_steps();
                        const bool matched = re.test(s, &lim);
                        if (!re.use_fast_alts) reload_steps();
                        regs[ins.a].set_bool(matched);
                    }
                    JS_DISPATCH();
                }
                JsVal callee = obj.get(pr->names[ins.b]);
                if (!callee.is_fn()) { sync_steps(); throw JsError("Value is not callable"); }
                const JsFn* fn = callee.as_fn_unchecked();
                if (fn->native_ptr) {
                    sync_steps();
                    JsVal r;
                    if (ins.c <= 4) {
                        std::array<JsVal, 4> sargs;
                        for (std::uint16_t i = 0; i < ins.c; ++i) sargs[i] = regs[ins.a + 1 + i];
                        r = fn->native_ptr(lim, std::span<const JsVal>(sargs.data(), ins.c));
                    } else {
                        std::vector<JsVal> vargs(regs + ins.a + 1, regs + ins.a + 1 + ins.c);
                        r = fn->native_ptr(lim, vargs);
                    }
                    reload_steps();
                    regs = pool.stack.data() + cf->base;
                    regs[ins.a] = r;
                    JS_DISPATCH();
                }
                if (fn->native_closure) {
                    sync_steps();
                    JsVal r;
                    if (ins.c <= 4) {
                        std::array<JsVal, 4> sargs;
                        for (std::uint16_t i = 0; i < ins.c; ++i) sargs[i] = regs[ins.a + 1 + i];
                        r = fn->native_closure(lim, std::span<const JsVal>(sargs.data(), ins.c));
                    } else {
                        std::vector<JsVal> vargs(regs + ins.a + 1, regs + ins.a + 1 + ins.c);
                        r = fn->native_closure(lim, vargs);
                    }
                    reload_steps();
                    regs = pool.stack.data() + cf->base;
                    regs[ins.a] = r;
                    JS_DISPATCH();
                }
                regs[ins.a] = callee;
                if (++lim.recursion > MaxRecursionDepth || fp + 1 >= pool.frames.size()) {
                    sync_steps();
                    throw JsError("Recursion depth exceeded", true);
                }
                charge_steps(4);
                const JsProto* cpr = fn->proto;
                const Instr* next_code = cpr->code.data();
                cf->pc = static_cast<std::size_t>(ip - code);
                cf->owned_str_mask = owned_str_mask;
                const std::size_t new_base = cf->base + ins.a + 1;
                ++fp;
                st.init_frame(fp, fn, new_base, ins.c, ins.a, nullptr);
                pool.frames[fp].owned_str_mask = 0;
                cf = &pool.frames[fp];
                pr = cpr;
                code = next_code;
                ip = next_code;
                consts = pr->consts.data();
                regs = pool.stack.data() + cf->base;
                owned_str_mask = 0;
                JS_DISPATCH();
            }
            sync_steps();
            throw JsError("Cannot read property '" + pr->names[ins.b] + "' of primitive/undefined");
        }
        JS_CASE(Return) {
            owned_str_mask = 0;
            const JsVal rv = (ins.b != 0) ? regs[ins.a] : JsVal{};
            if (!cf->tries.empty()) [[unlikely]] {
                sync_steps();
                if (auto done = st.try_return(rv)) {
                    return *done;
                }
                reload_steps();
                fp = st.fp;
                cf = &pool.frames[fp];
                pr = cf->proto;
                code = pr->code.data();
                ip = code + cf->pc;
                consts = pr->consts.data();
                regs = pool.stack.data() + cf->base;
                owned_str_mask = 0;
                JS_DISPATCH();
            }
            if (fp == entry_fp) [[unlikely]] {
                sync_steps();
                return rv;
            }
            const std::uint16_t ret_slot = cf->ret_slot;
            if (pr->num_boxes != 0) [[unlikely]] cf->boxes.clear();
            --lim.recursion;
            --fp;
            JsVmFrame& caller = pool.frames[fp];
            const JsProto* caller_pr = caller.proto;
            const Instr* caller_code = caller_pr->code.data();
            const Instr* caller_ip = caller_code + caller.pc;
            JsVal* cregs = pool.stack.data() + caller.base;
            cregs[ret_slot] = rv;
            cf = &caller;
            pr = caller_pr;
            code = caller_code;
            ip = caller_ip;
            consts = pr->consts.data();
            regs = cregs;
            owned_str_mask = caller.owned_str_mask;
            clear_owned(ret_slot);
            JS_DISPATCH();
        }
        JS_CASE(ExportDefault) {
            clear_owned(ins.a);
            if (!out_export || out_export->has_value()) { sync_steps(); throw JsError("Invalid export default"); }
            *out_export = regs[ins.a];
            JS_DISPATCH();
        }

        JS_CASE(EnterTry) {
            owned_str_mask = 0;
            {
                ActiveTry tr{};
                tr.desc = &pr->try_descs[ins.a];
                cf->tries.push_back(std::move(tr));
            }
            JS_DISPATCH();
        }
        JS_CASE(LeaveTry) {
            if (!cf->tries.empty()) cf->tries.pop_back();
            JS_DISPATCH();
        }
        JS_CASE(LeaveTryFinally) {
            owned_str_mask = 0;
            ActiveTry& tr = cf->tries.back();
            tr.in_finally = true;
            tr.pending = ActiveTry::Pending::None;
            cf->pc = tr.desc->finally_pc;
            ip = code + cf->pc;
            JS_DISPATCH();
        }
        JS_CASE(EndFinally) {
            owned_str_mask = 0;
            {
                sync_steps();
                ActiveTry tr = std::move(cf->tries.back());
                cf->tries.pop_back();
                if (tr.pending == ActiveTry::Pending::Jump) {
                    st.try_jump(tr.pending_pc, tr.pending_unwind);
                    reload_steps();
                    ip = code + cf->pc;
                } else if (tr.pending == ActiveTry::Pending::Return) {
                    if (auto done = st.try_return(tr.pending_val)) {
                        return *done;
                    }
                    reload_steps();
                    fp = st.fp;
                    cf = &pool.frames[fp];
                    pr = cf->proto;
                    code = pr->code.data();
                    ip = code + cf->pc;
                    consts = pr->consts.data();
                    regs = pool.stack.data() + cf->base;
                } else if (tr.pending == ActiveTry::Pending::Throw) {
                    throw JsError(tr.pending_err);
                } else {
                    reload_steps();
                }
            }
            JS_DISPATCH();
        }
        JS_CASE(ExitViaTry) {
            owned_str_mask = 0;
            sync_steps();
            const std::size_t cur_pc = static_cast<std::size_t>(ip - code);
            const std::size_t target = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(cur_pc) + ins.sbx());
            st.try_jump(target, ins.a);
            reload_steps();
            ip = code + cf->pc;
            JS_DISPATCH();
        }
        JS_CASE(JmpNeqK) {
            const JsVal& la = regs[ins.a];
            const JsVal& kb = consts[ins.b];
            bool eq;
            if (la.is_num() && kb.is_num()) [[likely]] eq = (la.as_num_unchecked() == kb.as_num_unchecked());
            else eq = js_strict_eq(la, kb);
            if (!eq) ip += static_cast<std::int16_t>(ins.c);
            JS_DISPATCH();
        }
        JS_CASE(JmpGtK) {
            const double lv = regs[ins.a].is_num() ? regs[ins.a].as_num_unchecked() : 0.0;
            if (!(lv <= consts[ins.b].as_num_unchecked())) ip += static_cast<std::int16_t>(ins.c);
            JS_DISPATCH();
        }
        JS_CASE(JmpModNeq0) {
            const double ld = regs[ins.a].is_num() ? regs[ins.a].as_num_unchecked() : 0.0;
            const JsFastModK fm = pr->const_fastmod[ins.b];
            bool eq0;
            if (fm.d != 0 && ld >= 0.0 && ld < 2147483648.0) [[likely]] {
                const auto li = static_cast<std::uint32_t>(ld);
                if (static_cast<double>(li) == ld) [[likely]] {
                    eq0 = (fm.c * static_cast<std::uint64_t>(li)) < fm.c;
                } else {
                    eq0 = (js_fmod(ld, consts[ins.b].as_num_unchecked()) == 0.0);
                }
            } else {
                eq0 = (js_fmod(ld, consts[ins.b].as_num_unchecked()) == 0.0);
            }
            if (!eq0) ip += static_cast<std::int16_t>(ins.c);
            JS_DISPATCH();
        }
        JS_CASE(ForIncLeK) {
            const double cur = (regs[ins.a].is_num() ? regs[ins.a].as_num_unchecked() : 0.0) + 1.0;
            regs[ins.a].set_num(cur);
            const double lim_v = consts[ins.b].as_num_unchecked();
            if (ins.flags ? (cur < lim_v) : (cur <= lim_v)) [[likely]] {
                const std::int16_t off = static_cast<std::int16_t>(ins.c);
                ip += off;
                charge_steps(static_cast<std::ptrdiff_t>(-off) + 1);
            }
            JS_DISPATCH();
        }
        JS_CASE(Throw) {
            sync_steps();
            throw JsError(regs[ins.a].to_str());
        }

#if !defined(__GNUC__) && !defined(__clang__)
        }
    }
#endif
    #undef JS_DISPATCH
    #undef JS_CASE
}

JsVal js_vm_execute(
    const JsFn* entry_fn,
    std::span<const JsVal> entry_args,
    RuntimeLimits& lim,
    std::optional<JsVal>* out_export) {
    thread_local JsVmPool pool;
    JsArena& arena = tls_js_arena();
    const JsStdlib& stdlib = js_stdlib();

    const std::size_t entry_base = pool.active_top;
    const std::size_t entry_fp = pool.active_fp;
    std::size_t high_water = entry_base;
    std::size_t max_fp_used = entry_fp;

    struct Guard {
        JsVmPool& p;
        std::size_t prev_top;
        std::size_t prev_fp;
        std::size_t& hw;
        std::size_t& mfp;
        std::size_t& rec;
        std::size_t start_rec;
        ~Guard() {
            const std::size_t limit = std::min(hw, p.stack.size());
            if (limit > prev_top) {
                std::memset(p.stack.data() + prev_top, 0, (limit - prev_top) * sizeof(JsVal));
            }
            for (std::size_t f = prev_fp; f <= mfp && f < p.frames.size(); ++f) {
                if (!p.frames[f].boxes.empty()) p.frames[f].boxes.clear();
                if (!p.frames[f].tries.empty()) p.frames[f].tries.clear();
            }
            p.active_top = prev_top;
            p.active_fp = prev_fp;
            rec = start_rec;
        }
    } guard{pool, entry_base, entry_fp, high_water, max_fp_used, lim.recursion, lim.recursion};

    if (++lim.recursion > MaxRecursionDepth || entry_fp >= pool.frames.size()) {
        throw JsError("Recursion depth exceeded", true);
    }

    std::size_t fp = entry_fp;
    JsVmRunState st{pool, arena, stdlib, lim, out_export, entry_fp, fp, high_water, max_fp_used};
    st.init_frame(fp, entry_fn, entry_base, entry_args.size(), 0, entry_args.data());

    auto handle_error = [&](const JsError& err) -> bool {
        if (err.uncatchable) return false;
        while (true) {
            JsVmFrame& cf = pool.frames[fp];
            while (!cf.tries.empty()) {
                ActiveTry& tr = cf.tries.back();
                if (!tr.in_catch && !tr.in_finally && tr.desc->catch_pc != kNoPc) {
                    tr.in_catch = true;
                    if (tr.desc->catch_slot != kNoSlot) {
                        JsObj* eobj = arena.new_obj(1);
                        eobj->set("message", JsVal{arena.new_string(err.what())});
                        if (tr.desc->catch_boxed) {
                            cf.boxes[tr.desc->catch_slot] = arena.new_box(JsVal{eobj});
                        } else {
                            pool.stack[cf.base + tr.desc->catch_slot].set_obj(eobj);
                        }
                    }
                    cf.pc = tr.desc->catch_pc;
                    return true;
                }
                if (!tr.in_finally && tr.desc->finally_pc != kNoPc) {
                    tr.in_finally = true;
                    tr.pending = ActiveTry::Pending::Throw;
                    tr.pending_err = err.what();
                    cf.pc = tr.desc->finally_pc;
                    return true;
                }
                cf.tries.pop_back();
            }
            if (fp == entry_fp) return false;
            if (!cf.boxes.empty()) cf.boxes.clear();
            --lim.recursion;
            --fp;
            pool.active_top = pool.frames[fp].base + pool.frames[fp].proto->max_regs;
            pool.active_fp = fp + 1;
        }
    };

    for (;;) {
        try {
            return js_vm_dispatch_inner(st);
        } catch (const JsError& err) {
            if (!handle_error(err)) throw;
        }
    }
}

// Single-entry batch executor for Array.prototype.{map, filter, every}: eliminates per-element
// js_vm_execute() Guard/try-catch/TLS/stack-clear overhead!
JsVal js_vm_run_array_cb(const JsFn* fn, JsArr* arr, MethodId mid, RuntimeLimits& lim) {
    JsArena& arena = tls_js_arena();
    JsArr* out_arr = (mid == MethodId::Map) ? arena.new_arr(arr->items.size())
                                            : (mid == MethodId::Filter ? arena.new_arr() : nullptr);

    if (fn->native_ptr || fn->native_closure) {
        if (++lim.recursion > MaxRecursionDepth) throw JsError("Recursion depth exceeded", true);
        struct RGuard { std::size_t& r; ~RGuard() { --r; } } rg{lim.recursion};
        for (std::size_t i = 0; i < arr->items.size(); ++i) {
            lim.tick();
            std::array<JsVal, 2> cb_args = {arr->items[i], JsVal{static_cast<double>(i)}};
            JsVal res = fn->native_ptr ? fn->native_ptr(lim, cb_args) : fn->native_closure(lim, cb_args);
            if (mid == MethodId::Map) out_arr->items.push_back(res);
            else if (mid == MethodId::Filter) { if (res.truthy()) out_arr->items.push_back(arr->items[i]); }
            else if (!res.truthy()) return JsVal{false};
        }
        return (mid == MethodId::Every) ? JsVal{true} : JsVal{out_arr};
    }

    if (arr->items.empty()) {
        return (mid == MethodId::Every) ? JsVal{true} : JsVal{out_arr};
    }

    thread_local JsVmPool pool;
    const JsStdlib& stdlib = js_stdlib();
    const std::size_t entry_base = pool.active_top;
    const std::size_t entry_fp = pool.active_fp;
    std::size_t high_water = entry_base;
    std::size_t max_fp_used = entry_fp;

    struct Guard {
        JsVmPool& p;
        std::size_t prev_top;
        std::size_t prev_fp;
        std::size_t& hw;
        std::size_t& mfp;
        std::size_t& rec;
        std::size_t start_rec;
        ~Guard() {
            const std::size_t limit = std::min(hw, p.stack.size());
            if (limit > prev_top) {
                std::memset(p.stack.data() + prev_top, 0, (limit - prev_top) * sizeof(JsVal));
            }
            for (std::size_t f = prev_fp; f <= mfp && f < p.frames.size(); ++f) {
                if (!p.frames[f].boxes.empty()) p.frames[f].boxes.clear();
                if (!p.frames[f].tries.empty()) p.frames[f].tries.clear();
            }
            p.active_top = prev_top;
            p.active_fp = prev_fp;
            rec = start_rec;
        }
    } guard{pool, entry_base, entry_fp, high_water, max_fp_used, lim.recursion, lim.recursion};

    if (++lim.recursion > MaxRecursionDepth || entry_fp >= pool.frames.size()) {
        throw JsError("Recursion depth exceeded", true);
    }

    std::size_t fp = entry_fp;
    JsVmRunState st{pool, arena, stdlib, lim, nullptr, entry_fp, fp, high_water, max_fp_used};
    const JsProto* cpr = fn->proto;
    const bool fast_reinit = (cpr->num_boxes == 0 && entry_base + cpr->max_regs + 4 <= pool.stack.size());

    auto handle_error = [&](const JsError& err) -> bool {
        if (err.uncatchable) return false;
        while (true) {
            JsVmFrame& cf = pool.frames[fp];
            while (!cf.tries.empty()) {
                ActiveTry& tr = cf.tries.back();
                if (!tr.in_catch && !tr.in_finally && tr.desc->catch_pc != kNoPc) {
                    tr.in_catch = true;
                    if (tr.desc->catch_slot != kNoSlot) {
                        JsObj* eobj = arena.new_obj(1);
                        eobj->set("message", JsVal{arena.new_string(err.what())});
                        if (tr.desc->catch_boxed) cf.boxes[tr.desc->catch_slot] = arena.new_box(JsVal{eobj});
                        else pool.stack[cf.base + tr.desc->catch_slot].set_obj(eobj);
                    }
                    cf.pc = tr.desc->catch_pc;
                    return true;
                }
                if (!tr.in_finally && tr.desc->finally_pc != kNoPc) {
                    tr.in_finally = true;
                    tr.pending = ActiveTry::Pending::Throw;
                    tr.pending_err = err.what();
                    cf.pc = tr.desc->finally_pc;
                    return true;
                }
                cf.tries.pop_back();
            }
            if (fp == entry_fp) return false;
            if (!cf.boxes.empty()) cf.boxes.clear();
            --lim.recursion;
            --fp;
            pool.active_top = pool.frames[fp].base + pool.frames[fp].proto->max_regs;
            pool.active_fp = fp + 1;
        }
    };

    if (fast_reinit) {
        const std::size_t need_hw = entry_base + cpr->max_regs + 4;
        if (need_hw > high_water) high_water = need_hw;
        JsVmFrame& nf = pool.frames[entry_fp];
        nf.proto = cpr;
        nf.fn = fn;
        nf.base = entry_base;
        nf.ret_slot = 0;
    }

    for (std::size_t i = 0; i < arr->items.size(); ++i) {
        lim.tick();
        fp = entry_fp;
        if (fast_reinit) [[likely]] {
            JsVal* regs = pool.stack.data() + entry_base;
            if (cpr->max_regs > 0) std::memset(regs, 0, cpr->max_regs * sizeof(JsVal));
            if (cpr->num_params >= 1) regs[0] = arr->items[i];
            if (cpr->num_params >= 2) regs[1].set_num(static_cast<double>(i));
            JsVmFrame& nf = pool.frames[entry_fp];
            nf.pc = 0;
            nf.owned_str_mask = 0;
            if (!nf.tries.empty()) nf.tries.clear();
            pool.active_top = entry_base + cpr->max_regs;
            pool.active_fp = entry_fp + 1;
        } else {
            std::array<JsVal, 2> cb_args = {arr->items[i], JsVal{static_cast<double>(i)}};
            st.init_frame(entry_fp, fn, entry_base, 2, 0, cb_args.data());
        }
        JsVal res;
        for (;;) {
            try {
                res = js_vm_dispatch_inner(st);
                break;
            } catch (const JsError& err) {
                if (!handle_error(err)) throw;
            }
        }
        if (mid == MethodId::Map) out_arr->items.push_back(res);
        else if (mid == MethodId::Filter) { if (res.truthy()) out_arr->items.push_back(arr->items[i]); }
        else if (!res.truthy()) return JsVal{false};
    }
    return (mid == MethodId::Every) ? JsVal{true} : JsVal{out_arr};
}

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

JsVal invoke_fn(const JsFn* fn, std::span<const JsVal> args, RuntimeLimits& lim) {
    lim.tick();
    if (fn->native_ptr) {
        if (++lim.recursion > MaxRecursionDepth) throw JsError("Recursion depth exceeded", true);
        struct RGuard { std::size_t& r; ~RGuard() { --r; } } rg{lim.recursion};
        return fn->native_ptr(lim, args);
    }
    if (fn->native_closure) {
        if (++lim.recursion > MaxRecursionDepth) throw JsError("Recursion depth exceeded", true);
        struct RGuard { std::size_t& r; ~RGuard() { --r; } } rg{lim.recursion};
        return fn->native_closure(lim, args);
    }
    return js_vm_execute(fn, args, lim, nullptr);
}

} // namespace

std::optional<std::string> run_pure_plugin(const PurePluginRequest& req) {
    if (req.id.empty() || req.id.size() > 128 || req.source.empty() ||
        req.source.size() > MaxSourceBytes || req.markdown.size() > MaxMarkdownBytes ||
        req.timeout_ms < 1 || req.timeout_ms > 250 ||
        !is_valid_utf8(req.id) || !is_valid_utf8(req.source) || !is_valid_utf8(req.markdown)) {
        return std::nullopt;
    }

    try {
        JsArenaScope arena_scope;
        JsArena& arena = arena_scope.arena;
        RuntimeLimits lim{};
        lim.deadline_ticks = js_deadline_ticks_from_ms(req.timeout_ms);
        lim.approx_bytes = req.source.size() + req.markdown.size();

        auto proto = compile_cached_js(req.source);
        JsFn mod_fn{proto.get(), {}, nullptr, {}};
        std::optional<JsVal> default_export;
        (void)js_vm_execute(&mod_fn, {}, lim, &default_export);

        if (!default_export || !default_export->is_obj()) return std::nullopt;
        JsObj* def = default_export->as_obj_unchecked();

        // Exact V2 PurePluginInterpreter.__fsusRun contract enforcement:
        if (!def->has_own("id")) return std::nullopt;
        auto id_val = def->get("id");
        if (!id_val.is_str() || id_val.as_str_unchecked() != req.id) return std::nullopt;
        for (const auto& [k, _] : def->props) {
            if (k != "id" && k != "hooks" && k != "activate") return std::nullopt;
        }

        const JsFn* registered_handler = nullptr;
        auto register_on = [&](std::string_view hook_name, const JsVal& handler) {
            if (hook_name != PureRenderHook || !handler.is_fn() || registered_handler != nullptr) {
                throw JsError("registration");
            }
            registered_handler = handler.as_fn_unchecked();
        };

        if (def->has_own("hooks")) {
            auto hooks_val = def->get("hooks");
            if (!hooks_val.is_obj()) return std::nullopt;
            for (const auto& [hk, hv] : hooks_val.as_obj_unchecked()->props) {
                register_on(hk, hv);
            }
        }
        if (def->has_own("activate")) {
            auto act_val = def->get("activate");
            if (!act_val.is_fn()) return std::nullopt;
            JsObj* hooks_api = arena.new_obj(1);
            JsFn* on_fn = arena.new_fn();
            on_fn->native_closure = [&](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
                if (args.size() < 2 || !args[0].is_str()) throw JsError("registration");
                register_on(args[0].as_str_unchecked(), args[1]);
                return JsVal{};
            };
            hooks_api->set("on", JsVal{on_fn});
            hooks_api->frozen = true;
            JsObj* cfg_obj = arena.new_obj();
            cfg_obj->frozen = true;
            JsObj* act_ctx = arena.new_obj(2);
            act_ctx->set("hooks", JsVal{hooks_api});
            act_ctx->set("config", JsVal{cfg_obj});
            act_ctx->frozen = true;
            std::array<JsVal, 1> act_args = {JsVal{act_ctx}};
            (void)invoke_fn(act_val.as_fn_unchecked(), act_args, lim);
        }
        if (!registered_handler) return std::nullopt;

        JsFn* next_fn = arena.new_fn();
        next_fn->native_closure = [&req, &arena](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            JsVal val = (args.empty() || args[0].is_undef()) ? JsVal{&req.markdown} : args[0];
            JsObj* res = arena.new_obj(2);
            res->set("continue", JsVal{true});
            res->set("value", val);
            return JsVal{res};
        };

        JsObj* empty_items = arena.new_obj();
        empty_items->frozen = true;
        JsObj* cur_hooks = arena.new_obj(1);
        cur_hooks->set("current", JsVal{&kJsStrPureRenderHook});
        cur_hooks->frozen = true;

        JsObj* hook_ctx = arena.new_obj(5);
        hook_ctx->set("hookName", JsVal{&kJsStrPureRenderHook});
        hook_ctx->set("payload", JsVal{&req.markdown});
        hook_ctx->set("items", JsVal{empty_items});
        hook_ctx->set("hooks", JsVal{cur_hooks});
        hook_ctx->set("next", JsVal{next_fn});
        hook_ctx->frozen = true;

        std::array<JsVal, 1> run_args = {JsVal{hook_ctx}};
        JsVal raw = invoke_fn(registered_handler, run_args, lim);

        std::string final_md;
        if (raw.is_undef()) {
            final_md = req.markdown;
        } else if (raw.is_str()) {
            final_md = raw.as_str_unchecked();
        } else if (raw.is_obj()) {
            const JsObj* ro = raw.as_obj_unchecked();
            auto cont = ro->get("continue");
            auto val = ro->get("value");
            if (!cont.is_bool() || !cont.as_bool_unchecked() || !val.is_str()) return std::nullopt;
            final_md = val.as_str_unchecked();
        } else {
            return std::nullopt;
        }

        if (final_md.size() > MaxMarkdownBytes || !is_valid_utf8_no_nul(final_md)) {
            return std::nullopt;
        }
        return final_md;
    } catch (...) {
        return std::nullopt;
    }
}

int execute_pure_plugin_stdio(std::span<const std::uint8_t> json_request_bytes, std::vector<std::uint8_t>& out_markdown) {
    constexpr std::size_t MaximumRequest = (MaxMarkdownBytes + MaxSourceBytes) * 6 + 4096;
    if (json_request_bytes.empty() || json_request_bytes.size() > MaximumRequest) return 2;

    auto parsed = json::parse(json_request_bytes, json::ParseOptions{.max_depth = 4, .reject_duplicate_keys = true});
    if (!parsed || !parsed->is_object()) return 2;

    const auto& obj = parsed->as_object();
    if (obj.size() != 4) return 2;

    PurePluginRequest req{};
    bool has_id = false, has_source = false, has_md = false, has_timeout = false;
    for (const auto& [k, v] : obj) {
        if ((k == "id" || k == "Id") && v.is_string()) { req.id = std::string(v.as_str()); has_id = true; }
        else if ((k == "source" || k == "Source") && v.is_string()) { req.source = std::string(v.as_str()); has_source = true; }
        else if ((k == "markdown" || k == "Markdown") && v.is_string()) { req.markdown = std::string(v.as_str()); has_md = true; }
        else if ((k == "timeoutMs" || k == "TimeoutMs") && v.is_int()) {
            const std::int64_t t = v.as_i64();
            if (t < 1 || t > 250) return 2;
            req.timeout_ms = static_cast<int>(t);
            has_timeout = true;
        }
        else return 2;
    }
    if (!has_id || !has_source || !has_md || !has_timeout) return 2;

    auto res = run_pure_plugin(req);
    if (!res) return 2;
    out_markdown.assign(res->begin(), res->end());
    return 0;
}

JsHookResult run_v1_plugin_hook(const JsHookRequest& req) {
    JsHookResult out{};
    if (req.source.empty() || req.source.size() > MaxSourceBytes || req.hook_name.empty()) {
        out.error = "Invalid JS plugin source or hook name.";
        return out;
    }
    try {
        JsArenaScope arena_scope;
        JsArena& arena = arena_scope.arena;
        RuntimeLimits lim{};
        lim.deadline_ticks = js_deadline_ticks_from_ms(std::clamp(req.timeout_ms, 1, 1000));
        lim.approx_bytes = req.source.size() + req.payload_json.size();

        auto proto = compile_cached_js(req.source);
        JsFn mod_fn{proto.get(), {}, nullptr, {}};
        std::optional<JsVal> default_export;
        (void)js_vm_execute(&mod_fn, {}, lim, &default_export);

        if (!default_export || !default_export->is_obj()) {
            out.error = "JS plugin must export default object.";
            return out;
        }
        JsObj* def = default_export->as_obj_unchecked();
        const JsFn* handler = nullptr;
        if (def->has_own("hooks")) {
            auto hv = def->get("hooks");
            if (hv.is_obj()) {
                auto fnv = hv.as_obj_unchecked()->get(req.hook_name);
                if (fnv.is_fn()) handler = fnv.as_fn_unchecked();
            }
        }
        if (!handler && def->has_own("activate")) {
            auto act = def->get("activate");
            if (act.is_fn()) {
                JsObj* hapi = arena.new_obj(1);
                JsFn* on_fn = arena.new_fn();
                on_fn->native_closure = [&](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
                    if (a.size() >= 2 && a[0].is_str() && a[0].as_str_unchecked() == req.hook_name && a[1].is_fn()) {
                        handler = a[1].as_fn_unchecked();
                    }
                    return JsVal{};
                };
                hapi->set("on", JsVal{on_fn});
                JsObj* act_ctx = arena.new_obj(1);
                act_ctx->set("hooks", JsVal{hapi});
                std::array<JsVal, 1> aa = {JsVal{act_ctx}};
                (void)invoke_fn(act.as_fn_unchecked(), aa, lim);
            }
        }
        if (!handler) {
            out.ok = true;
            out.result_json = req.payload_json.empty() ? "null" : req.payload_json;
            return out;
        }

        JsObj* hctx = arena.new_obj(5);
        hctx->props.emplace_back("pluginId", JsVal{&req.plugin_id});
        hctx->props.emplace_back("hook", JsVal{&req.hook_name});
        if (req.payload_json == "{}") hctx->props.emplace_back("payload", JsVal{arena.new_obj()});
        else if (auto pdoc = json::parse(req.payload_json)) hctx->props.emplace_back("payload", json_to_js(*pdoc, arena));
        else hctx->props.emplace_back("payload", JsVal{&req.payload_json});
        if (req.config_json == "{}") hctx->props.emplace_back("config", JsVal{arena.new_obj()});
        else if (auto cdoc = json::parse(req.config_json)) hctx->props.emplace_back("config", json_to_js(*cdoc, arena));
        JsObj* cap_obj = arena.new_obj(req.capabilities.size());
        for (const auto& c : req.capabilities) cap_obj->set(c, JsVal{true});
        hctx->props.emplace_back("capabilities", JsVal{cap_obj});

        std::array<JsVal, 1> hargs = {JsVal{hctx}};
        JsVal res = invoke_fn(handler, hargs, lim);
        out.ok = true;
        out.result_json = stringify_js_to_json(res);
        return out;
    } catch (const std::exception& ex) {
        out.error = ex.what();
        return out;
    }
}

} // namespace fsus::js
