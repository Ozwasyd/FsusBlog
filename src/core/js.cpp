module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif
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

// 8-byte IEEE-754 NaN-boxed JsVal with Int32 fast subtype (halves register & array footprint!):
//   bits < 0xFFF8_0000_0000_0000 : IEEE-754 double (canonical NaN = 0x7FF8_0000_0000_0000)
//   0xFFF9_0000_0000_0000        : Undefined
//   0xFFF9_0000_0000_0001        : Null  (is_nullish() == ((bits & ~1ULL) == kValUndef))
//   0xFFF9_0000_0000_0002        : Bool false
//   0xFFF9_0000_0000_0003        : Bool true (is_bool() == ((bits & ~1ULL) == kValFalse))
//   0xFFFA_XXXX_XXXX_XXXX        : const std::string* (48-bit pointer)
//   0xFFFB_XXXX_XXXX_XXXX        : JsObj*             (48-bit pointer)
//   0xFFFC_XXXX_XXXX_XXXX        : JsArr*             (48-bit pointer)
//   0xFFFD_XXXX_XXXX_XXXX        : JsFn*              (48-bit pointer)
//   0xFFFF_0000_XXXX_XXXX        : Int32 (top 16 bits all-1s -> both_int(a,b) == ((a & b) >= kTagInt)!)
struct JsVal {
    static constexpr std::uint64_t kCanonNaN = 0x7FF8000000000000ULL;
    static constexpr std::uint64_t kTagMask  = 0xFFFF000000000000ULL;
    static constexpr std::uint64_t kPtrMask  = 0x0000FFFFFFFFFFFFULL;
    static constexpr std::uint64_t kTagMin   = 0xFFF8000000000000ULL;
    static constexpr std::uint64_t kValUndef = 0xFFF9000000000000ULL;
    static constexpr std::uint64_t kValNull  = 0xFFF9000000000001ULL;
    static constexpr std::uint64_t kValFalse = 0xFFF9000000000002ULL;
    static constexpr std::uint64_t kValTrue  = 0xFFF9000000000003ULL;
    static constexpr std::uint64_t kTagStr   = 0xFFFA000000000000ULL;
    static constexpr std::uint64_t kTagObj   = 0xFFFB000000000000ULL;
    static constexpr std::uint64_t kTagArr   = 0xFFFC000000000000ULL;
    static constexpr std::uint64_t kTagFn    = 0xFFFD000000000000ULL;
    static constexpr std::uint64_t kTagInt   = 0xFFFF000000000000ULL;

    std::uint64_t bits_ = kValUndef;

    constexpr JsVal() noexcept = default;
    constexpr explicit JsVal(std::nullptr_t) noexcept : bits_(kValNull) {}
    constexpr explicit JsVal(bool b) noexcept : bits_(b ? kValTrue : kValFalse) {}
    explicit JsVal(double d) noexcept { set_num(d); }
    explicit JsVal(const std::string* s) noexcept { set_str(s); }
    explicit JsVal(JsObj* o) noexcept { set_obj(o); }
    explicit JsVal(JsArr* a) noexcept { set_arr(a); }
    explicit JsVal(JsFn* f) noexcept { set_fn(f); }
    JsVal(const char*) = delete;

    [[nodiscard]] static constexpr JsVal from_int(std::int32_t i) noexcept {
        JsVal v;
        v.bits_ = kTagInt | static_cast<std::uint32_t>(i);
        return v;
    }

    [[nodiscard]] static inline bool both_int(JsVal a, JsVal b) noexcept {
        return (a.bits_ & b.bits_) >= kTagInt;
    }

    [[nodiscard]] inline std::uint64_t raw_bits() const noexcept { return bits_; }

    [[nodiscard]] inline bool is_undef() const noexcept { return bits_ == kValUndef; }
    [[nodiscard]] inline bool is_null() const noexcept { return bits_ == kValNull; }
    [[nodiscard]] inline bool is_nullish() const noexcept { return (bits_ & ~1ULL) == kValUndef; }
    [[nodiscard]] inline bool is_bool() const noexcept { return (bits_ & ~1ULL) == kValFalse; }
    [[nodiscard]] inline bool is_int() const noexcept { return bits_ >= kTagInt; }
    [[nodiscard]] inline bool is_double() const noexcept { return bits_ < kTagMin; }
    [[nodiscard]] inline bool is_num() const noexcept {
        return (bits_ + 0x0001000000000000ULL) < kValUndef;
    }
    [[nodiscard]] inline bool is_str() const noexcept { return (bits_ & kTagMask) == kTagStr; }
    [[nodiscard]] inline bool is_obj() const noexcept { return (bits_ & kTagMask) == kTagObj; }
    [[nodiscard]] inline bool is_arr() const noexcept { return (bits_ & kTagMask) == kTagArr; }
    [[nodiscard]] inline bool is_fn() const noexcept { return (bits_ & kTagMask) == kTagFn; }

    inline void set_undef() noexcept { bits_ = kValUndef; }
    inline void set_null() noexcept { bits_ = kValNull; }
    inline void set_bool(bool b) noexcept { bits_ = b ? kValTrue : kValFalse; }
    inline void set_int(std::int32_t i) noexcept { bits_ = kTagInt | static_cast<std::uint32_t>(i); }
    inline void set_num(double d) noexcept {
        const std::uint64_t b = std::bit_cast<std::uint64_t>(d);
        bits_ = (std::isnan(d) || b >= kTagMin) ? kCanonNaN : b;
    }
    inline void set_num_fast(double d) noexcept {
        const std::uint64_t b = std::bit_cast<std::uint64_t>(d);
        bits_ = (b >= kTagMin) ? kCanonNaN : b;
    }
    inline void set_str(const std::string* s) noexcept {
        bits_ = kTagStr | (reinterpret_cast<std::uintptr_t>(s) & kPtrMask);
    }
    inline void set_obj(JsObj* o) noexcept {
        bits_ = kTagObj | (reinterpret_cast<std::uintptr_t>(o) & kPtrMask);
    }
    inline void set_arr(JsArr* a) noexcept {
        bits_ = kTagArr | (reinterpret_cast<std::uintptr_t>(a) & kPtrMask);
    }
    inline void set_fn(JsFn* f) noexcept {
        bits_ = kTagFn | (reinterpret_cast<std::uintptr_t>(f) & kPtrMask);
    }

    [[nodiscard]] inline bool as_bool_unchecked() const noexcept { return (bits_ & 1ULL) != 0ULL; }
    [[nodiscard]] inline std::int32_t as_int_unchecked() const noexcept {
        return static_cast<std::int32_t>(static_cast<std::uint32_t>(bits_));
    }
    [[nodiscard]] inline double as_double_unchecked() const noexcept { return std::bit_cast<double>(bits_); }
    [[nodiscard]] inline double as_num_unchecked() const noexcept {
        return is_int() ? static_cast<double>(as_int_unchecked()) : as_double_unchecked();
    }
    [[nodiscard]] inline const std::string* as_str_ptr_unchecked() const noexcept {
        return reinterpret_cast<const std::string*>(static_cast<std::uintptr_t>(bits_ & kPtrMask));
    }
    [[nodiscard]] inline const std::string& as_str_unchecked() const noexcept { return *as_str_ptr_unchecked(); }
    [[nodiscard]] inline JsObj* as_obj_unchecked() const noexcept {
        return reinterpret_cast<JsObj*>(static_cast<std::uintptr_t>(bits_ & kPtrMask));
    }
    [[nodiscard]] inline JsArr* as_arr_unchecked() const noexcept {
        return reinterpret_cast<JsArr*>(static_cast<std::uintptr_t>(bits_ & kPtrMask));
    }
    [[nodiscard]] inline JsFn* as_fn_unchecked() const noexcept {
        return reinterpret_cast<JsFn*>(static_cast<std::uintptr_t>(bits_ & kPtrMask));
    }

    [[nodiscard]] inline bool truthy() const noexcept {
        if (bits_ == kValTrue) return true;
        if (bits_ >= kValUndef && bits_ <= kValFalse) return false;
        if (bits_ >= kTagInt) return static_cast<std::uint32_t>(bits_) != 0u;
        if (is_double()) {
            const double d = as_double_unchecked();
            return d != 0.0 && !std::isnan(d);
        }
        if (is_str()) return !as_str_unchecked().empty();
        return true;
    }

    [[nodiscard]] std::string to_str() const {
        if (is_int()) return std::to_string(as_int_unchecked());
        if (is_double()) {
            const double d = as_double_unchecked();
            if (std::floor(d) == d && std::abs(d) < 1e15) {
                return std::to_string(static_cast<std::int64_t>(d));
            }
            return std::format("{}", d);
        }
        if (is_str()) return as_str_unchecked();
        if (is_undef()) return "undefined";
        if (is_null()) return "null";
        if (is_bool()) return as_bool_unchecked() ? "true" : "false";
        return "[object Object]";
    }
};
static_assert(sizeof(JsVal) == 8 && std::is_trivially_copyable_v<JsVal>);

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
    if (a.raw_bits() == b.raw_bits()) {
        return !a.is_double() || a.as_double_unchecked() == b.as_double_unchecked();
    }
    if (a.is_num() && b.is_num()) {
        return a.as_num_unchecked() == b.as_num_unchecked();
    }
    if (a.is_str() && b.is_str()) {
        return a.as_str_unchecked() == b.as_str_unchecked();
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

[[nodiscard]] [[gnu::always_inline]] inline bool ascii_ci_equals(std::string_view a, std::string_view lower_b) noexcept {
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

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__AVX2__)
    __attribute__((target("avx2")))
    static std::size_t js_find_ascii_ci_avx2(
        const std::uint8_t* data, std::size_t pos, std::size_t n, std::uint8_t low) noexcept {
        const __m256i v_low = _mm256_set1_epi8(static_cast<char>(low));
        const __m256i v_20 = _mm256_set1_epi8(0x20);
        while (pos + 32 <= n) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + pos));
            const unsigned mask = static_cast<unsigned>(
                _mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_or_si256(v, v_20), v_low)));
            if (mask != 0) {
                _mm256_zeroupper();
                return pos + static_cast<std::size_t>(std::countr_zero(mask));
            }
            pos += 32;
        }
        _mm256_zeroupper();
        return pos;
    }
#endif

    [[nodiscard]] std::size_t find_next_start(const std::uint8_t* data, std::size_t pos, std::size_t n) const noexcept {
        if (single_start_mode == 1) {
            const void* hit = std::memchr(data + pos, single_start_byte, n - pos);
            return hit ? static_cast<std::size_t>(static_cast<const std::uint8_t*>(hit) - data) : n;
        }
        if (single_start_mode == 2) {
            const std::uint8_t low = single_start_byte;
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__AVX2__)
            if (n - pos >= 32 && fsus::detail::has_avx2()) {
                pos = js_find_ascii_ci_avx2(data, pos, n, low);
            }
#endif
#if defined(__aarch64__) || defined(__ARM_NEON)
            const uint8x16_t v_low = vdupq_n_u8(low);
            const uint8x16_t v_20 = vdupq_n_u8(0x20u);
            while (pos + 16 <= n) {
                const uint8x16_t v = vld1q_u8(data + pos);
                const uint8x16_t eq = vceqq_u8(vorrq_u8(v, v_20), v_low);
                const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
                if (mask != 0ULL) {
                    return pos + (static_cast<std::size_t>(std::countr_zero(mask)) >> 2);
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
    static constexpr std::uint8_t kFlagFastAlts = 1u << 0;
    static constexpr std::uint8_t kFlagIcase    = 1u << 1;
    static constexpr std::uint8_t kFlagUnanch   = 1u << 2;
    static constexpr std::uint8_t kFlagInlineCi = 1u << 3; // 1..2 unanchored icase branches with 1 <= len <= 8

    struct InlineBranch {
        std::uint64_t mask8 = 0;
        std::uint64_t n0_8 = 0;
        std::uint64_t needle_word = 0;
        std::uint64_t needle_case_mask = 0;
        std::uint64_t needle_len_mask = 0;
        std::uint8_t len = 0;
        std::uint8_t n0 = 0;
        std::uint8_t first_mask = 0;
    };

    struct Branch {
        std::string needle;
        bool anchor_start = false;
        bool anchor_end = false;
        std::uint8_t first_mask = 0;
        std::uint64_t mask8 = 0;
        std::uint64_t n0_8 = 0;
        std::uint64_t needle_word = 0;
        std::uint64_t needle_case_mask = 0;
        std::uint64_t needle_len_mask = 0;
    };

    // Hot inline metadata packed at offset 0 (first 2 L1d cache lines: zero vector/string chase!)
    std::uint8_t fast_flags = 0;
    std::uint8_t inline_count = 0;
    bool icase = false;
    bool use_fast_alts = false;
    bool all_unanchored = false;
    InlineBranch inline_branches[2]{};
    std::string source;
    std::vector<Branch> branches;
    NfaProgram nfa;

    [[nodiscard]] [[gnu::always_inline]] static inline bool ascii_ci_contains_inline(
        const std::uint8_t* hp, std::size_t n, const InlineBranch& b) noexcept {
        const std::size_t m = b.len;
        if (m > n) return false;
        const std::uint8_t n0 = b.n0;
        const std::size_t limit = n - m;
        auto match_at = [&](std::size_t pos) noexcept -> bool {
            if constexpr (std::endian::native == std::endian::little) {
                if (m == 1) return true;
                if (m == 2) {
                    std::uint16_t w2;
                    std::memcpy(&w2, hp + pos, 2);
                    return static_cast<std::uint16_t>(w2 | static_cast<std::uint16_t>(b.needle_case_mask)) ==
                           static_cast<std::uint16_t>(b.needle_word);
                }
                if (m == 4) {
                    std::uint32_t w4;
                    std::memcpy(&w4, hp + pos, 4);
                    return (w4 | static_cast<std::uint32_t>(b.needle_case_mask)) ==
                           static_cast<std::uint32_t>(b.needle_word);
                }
                if (pos + 8 <= n) {
                    std::uint64_t w8;
                    std::memcpy(&w8, hp + pos, 8);
                    return ((w8 | b.needle_case_mask) & b.needle_len_mask) == b.needle_word;
                }
            }
            for (std::size_t j = 1; j < m; ++j) {
                const std::uint8_t exp_c = static_cast<std::uint8_t>(b.needle_word >> (j * 8));
                if (kAsciiLowerLut[hp[pos + j]] != exp_c) return false;
            }
            return true;
        };
        std::size_t i = 0;
        if constexpr (std::endian::native == std::endian::little) {
            if (limit >= 7) {
                const std::uint64_t mask8 = b.mask8;
                const std::uint64_t n0_8 = b.n0_8;
                for (; i + 7 <= limit; i += 8) {
                    std::uint64_t w;
                    std::memcpy(&w, hp + i, 8);
                    const std::uint64_t x = (w | mask8) ^ n0_8;
                    std::uint64_t hits = (x - 0x0101010101010101ULL) & ~x & 0x8080808080808080ULL;
                    while (hits != 0) {
                        const std::size_t pos = i + (static_cast<std::size_t>(std::countr_zero(hits)) >> 3);
                        if (match_at(pos)) return true;
                        hits &= hits - 1ULL;
                    }
                }
            }
        }
        for (; i <= limit; ++i) {
            if ((hp[i] | b.first_mask) != n0) continue;
            if (match_at(i)) return true;
        }
        return false;
    }

    [[nodiscard]] [[gnu::always_inline]] static inline bool ascii_ci_contains_branch(std::string_view hay, const Branch& b) noexcept {
        const std::size_t m = b.needle.size();
        if (m == 0) return true;
        const std::size_t n = hay.size();
        if (m > n) return false;
        const auto* hp = reinterpret_cast<const std::uint8_t*>(hay.data());
        const auto* np = reinterpret_cast<const std::uint8_t*>(b.needle.data());
        const std::uint8_t n0 = np[0];
        const std::size_t limit = n - m;
        auto match_at = [&](std::size_t pos) noexcept -> bool {
            if constexpr (std::endian::native == std::endian::little) {
                if (m == 1) return true;
                if (m == 2) {
                    std::uint16_t w2;
                    std::memcpy(&w2, hp + pos, 2);
                    return static_cast<std::uint16_t>(w2 | static_cast<std::uint16_t>(b.needle_case_mask)) ==
                           static_cast<std::uint16_t>(b.needle_word);
                }
                if (m == 4) {
                    std::uint32_t w4;
                    std::memcpy(&w4, hp + pos, 4);
                    return (w4 | static_cast<std::uint32_t>(b.needle_case_mask)) ==
                           static_cast<std::uint32_t>(b.needle_word);
                }
                if (m <= 8 && pos + 8 <= n) {
                    std::uint64_t w8;
                    std::memcpy(&w8, hp + pos, 8);
                    return ((w8 | b.needle_case_mask) & b.needle_len_mask) == b.needle_word;
                }
            }
            std::size_t j = 1;
            while (j < m && kAsciiLowerLut[hp[pos + j]] == np[j]) ++j;
            return j == m;
        };
        std::size_t i = 0;
        if constexpr (std::endian::native == std::endian::little) {
            if (limit >= 7) {
                const std::uint64_t mask8 = b.mask8;
                const std::uint64_t n0_8 = b.n0_8;
                for (; i + 7 <= limit; i += 8) {
                    std::uint64_t w;
                    std::memcpy(&w, hp + i, 8);
                    const std::uint64_t x = (w | mask8) ^ n0_8;
                    std::uint64_t hits = (x - 0x0101010101010101ULL) & ~x & 0x8080808080808080ULL;
                    while (hits != 0) {
                        const std::size_t pos = i + (static_cast<std::size_t>(std::countr_zero(hits)) >> 3);
                        if (match_at(pos)) return true;
                        hits &= hits - 1ULL;
                    }
                }
            }
        }
        for (; i <= limit; ++i) {
            if ((hp[i] | b.first_mask) != n0) continue;
            if (match_at(i)) return true;
        }
        return false;
    }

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
                    if (ascii_ci_contains_branch(input, b)) return true;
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
                b.mask8 = static_cast<std::uint64_t>(b.first_mask) * 0x0101010101010101ULL;
                b.n0_8 = static_cast<std::uint64_t>(c0) * 0x0101010101010101ULL;
                const std::size_t m = b.needle.size();
                if (m <= 8) {
                    std::uint64_t nw = 0;
                    std::uint64_t cm = 0;
                    for (std::size_t k = 0; k < m; ++k) {
                        const auto ck = static_cast<unsigned char>(b.needle[k]);
                        nw |= (static_cast<std::uint64_t>(ck) << (k * 8));
                        if (ck >= 'a' && ck <= 'z') {
                            cm |= (0x20ULL << (k * 8));
                        }
                    }
                    b.needle_word = nw;
                    b.needle_case_mask = cm;
                    b.needle_len_mask = (m == 8) ? ~0ULL : ((1ULL << (m * 8)) - 1ULL);
                }
            }
            brs.push_back(std::move(b));
            if (bar == std::string_view::npos) break;
            pos = bar + 1;
        }

        if (can_fast) {
            re->use_fast_alts = true;
            bool unanchored = true;
            for (const auto& br : brs) {
                if (br.anchor_start || br.anchor_end) { unanchored = false; break; }
            }
            re->all_unanchored = unanchored;
            re->fast_flags = kFlagFastAlts | (icase ? kFlagIcase : 0u) | (unanchored ? kFlagUnanch : 0u);
            if (icase && unanchored && !brs.empty() && brs.size() <= 2) {
                bool all_short = true;
                for (const auto& br : brs) {
                    if (br.needle.empty() || br.needle.size() > 8) { all_short = false; break; }
                }
                if (all_short) {
                    re->inline_count = static_cast<std::uint8_t>(brs.size());
                    for (std::size_t bi = 0; bi < brs.size(); ++bi) {
                        auto& ib = re->inline_branches[bi];
                        ib.mask8 = brs[bi].mask8;
                        ib.n0_8 = brs[bi].n0_8;
                        ib.needle_word = brs[bi].needle_word;
                        ib.needle_case_mask = brs[bi].needle_case_mask;
                        ib.needle_len_mask = brs[bi].needle_len_mask;
                        ib.len = static_cast<std::uint8_t>(brs[bi].needle.size());
                        ib.n0 = static_cast<std::uint8_t>(brs[bi].needle[0]);
                        ib.first_mask = brs[bi].first_mask;
                    }
                    re->fast_flags |= kFlagInlineCi;
                }
            }
            re->branches = std::move(brs);
            return re;
        }
        re->nfa = NfaProgram::compile(pat, icase);
        return re;
    }
};

[[nodiscard]] inline std::uint64_t js_hash_str(std::string_view sv) noexcept {
    const char* p = sv.data();
    std::size_t n = sv.size();
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    std::uint32_t c0 = static_cast<std::uint32_t>(n ^ 0x9E3779B9u);
    std::uint32_t c1 = 0x85EBCA6Bu;
    while (n >= 16) {
        std::uint64_t w0, w1;
        std::memcpy(&w0, p, 8);
        std::memcpy(&w1, p + 8, 8);
        c0 = __crc32cd(c0, w0);
        c1 = __crc32cd(c1, w1);
        p += 16;
        n -= 16;
    }
    if (n >= 8) {
        std::uint64_t w0;
        std::memcpy(&w0, p, 8);
        c0 = __crc32cd(c0, w0);
        p += 8;
        n -= 8;
    }
    if (n >= 4) {
        std::uint32_t w4;
        std::memcpy(&w4, p, 4);
        c1 = __crc32cw(c1, w4);
        p += 4;
        n -= 4;
    }
    while (n > 0) {
        c0 = __crc32cb(c0, static_cast<std::uint8_t>(*p++));
        --n;
    }
    std::uint64_t h = (static_cast<std::uint64_t>(c0) << 32) | c1;
    h ^= (h >> 30);
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= (h >> 27);
    return h ? h : 1ULL;
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE4_2__)
    std::uint64_t c0 = static_cast<std::uint64_t>(n) ^ 0x9E3779B97F4A7C15ULL;
    std::uint64_t c1 = 0x85EBCA6B85EBCA6BULL;
    while (n >= 16) {
        std::uint64_t w0, w1;
        std::memcpy(&w0, p, 8);
        std::memcpy(&w1, p + 8, 8);
        c0 = _mm_crc32_u64(c0, w0);
        c1 = _mm_crc32_u64(c1, w1);
        p += 16;
        n -= 16;
    }
    if (n >= 8) {
        std::uint64_t w0;
        std::memcpy(&w0, p, 8);
        c0 = _mm_crc32_u64(c0, w0);
        p += 8;
        n -= 8;
    }
    while (n > 0) {
        c0 = _mm_crc32_u8(static_cast<std::uint32_t>(c0), static_cast<std::uint8_t>(*p++));
        --n;
    }
    std::uint64_t h = (c0 << 32) ^ c1;
    h ^= (h >> 30);
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= (h >> 27);
    return h ? h : 1ULL;
#else
    std::uint64_t h = 0x9E3779B97F4A7C15ULL ^ (static_cast<std::uint64_t>(n) * 0xBF58476D1CE4E5B9ULL);
    while (n >= 8) {
        std::uint64_t w;
        std::memcpy(&w, p, 8);
        h ^= w;
        h *= 0x94D049BB133111EBULL;
        h ^= (h >> 31);
        p += 8;
        n -= 8;
    }
    std::uint64_t tail = 0;
    if (n > 0) std::memcpy(&tail, p, n);
    h ^= tail;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= (h >> 27);
    return h ? h : 1ULL;
#endif
}

struct JsRegExpCache {
    struct Entry {
        std::uint64_t hash = 0;
        bool icase = false;
        std::shared_ptr<const FastRegExp> re;
    };
    std::array<Entry, 64> slots{};
    std::vector<std::shared_ptr<const FastRegExp>> retired; // keeps evicted ptrs alive until arena.reset()

    [[nodiscard]] const FastRegExp* get_or_compile_ptr(std::string_view pat, bool icase, bool keep_evicted) {
        const std::uint64_t h = js_hash_str(pat) ^ (icase ? 0x9E3779B97F4A7C15ULL : 0ULL);
        Entry& e = slots[h & 63u];
        if (e.hash == h && e.icase == icase && e.re && e.re->source == pat) [[likely]] {
            return e.re.get();
        }
        auto compiled = FastRegExp::compile(pat, icase);
        if (keep_evicted && e.re) retired.push_back(std::move(e.re));
        e.hash = h;
        e.icase = icase;
        e.re = std::move(compiled);
        return e.re.get();
    }

    void clear_retired() noexcept {
        if (!retired.empty()) retired.clear();
    }
};

using NativeFnPtr = JsVal(*)(RuntimeLimits&, std::span<const JsVal>);

struct JsFn {
    const JsProto* proto = nullptr;
    std::vector<JsVal*> upvals;
    NativeFnPtr native_ptr = nullptr;
    std::function<JsVal(RuntimeLimits&, std::span<const JsVal>)> native_closure;
    std::uint8_t fast_leaf_call1 = 0; // 1 iff !native && proto && num_boxes==0 && num_params==1
};

struct JsObj {
    static constexpr std::uint32_t kEmptyBucket = 0xFFFFFFFFu;
    bool frozen = false;
    const FastRegExp* regex_ptr = nullptr; // non-owning ptr into thread-local JsRegExpCache (zero atomic refcount!)
    std::vector<std::pair<std::string, JsVal>> props;
    std::vector<std::uint64_t> prop_hashes;
    std::vector<std::uint32_t> hash_buckets;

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
        if (regex_ptr && (k == "source" || k == "test")) return true;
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
        o->regex_ptr = nullptr;
        o->props.clear();
        o->prop_hashes.clear();
        o->hash_buckets.clear();
        if (reserve_props > o->props.capacity()) o->props.reserve(reserve_props);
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
        f->fast_leaf_call1 = 0;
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
                o.regex_ptr = nullptr;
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

struct JsThreadRuntime;
inline JsThreadRuntime& tls_js_runtime();
inline JsArena& tls_js_arena();
[[nodiscard]] const FastRegExp* js_get_cached_regexp_ptr(std::string_view pat, bool icase);

JsVal JsObj::get(std::string_view k) const {
    if (const std::size_t idx = find_idx(k); idx != std::string_view::npos) {
        return props[idx].second;
    }
    if (regex_ptr) {
        if (k == "source") return JsVal{&regex_ptr->source};
        if (k == "test") {
            JsFn* tf = tls_js_arena().new_fn();
            const FastRegExp* re = regex_ptr;
            tf->native_closure = [re](RuntimeLimits& l, std::span<const JsVal> ta) -> JsVal {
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

[[nodiscard]] constexpr std::string_view method_id_name(MethodId m) noexcept {
    switch (m) {
        case MethodId::Trim: return "trim";
        case MethodId::ToLowerCase: return "toLowerCase";
        case MethodId::ToUpperCase: return "toUpperCase";
        case MethodId::StartsWith: return "startsWith";
        case MethodId::EndsWith: return "endsWith";
        case MethodId::Includes: return "includes";
        case MethodId::IndexOf: return "indexOf";
        case MethodId::Slice: return "slice";
        case MethodId::Substring: return "substring";
        case MethodId::Replace: return "replace";
        case MethodId::ReplaceAll: return "replaceAll";
        case MethodId::Split: return "split";
        case MethodId::Join: return "join";
        case MethodId::Push: return "push";
        case MethodId::Map: return "map";
        case MethodId::Filter: return "filter";
        case MethodId::Every: return "every";
        case MethodId::Test: return "test";
        case MethodId::Length: return "length";
        default: return "";
    }
}

constexpr std::uint16_t kNoSlot = 0xFFFFu;
constexpr std::size_t kNoPc = std::numeric_limits<std::size_t>::max();
constexpr std::uint16_t kGlobalMissingFlag = 0x8000u;

// Compile-time resolution of immutable sandbox stdlib globals:
//   0..7 -> JsStdlib::entries[0..7]
//   8    -> undefined (undefined/Date/Temporal/SharedArrayBuffer/Atomics)
//   -1   -> unknown (ReferenceError on read; "undefined" on typeof)
[[nodiscard]] constexpr int resolve_js_stdlib_slot(std::string_view name) noexcept {
    if (name == "Error") return 0;
    if (name == "String") return 1;
    if (name == "Number") return 2;
    if (name == "RegExp") return 3;
    if (name == "JSON") return 4;
    if (name == "Object") return 5;
    if (name == "Reflect") return 6;
    if (name == "Math") return 7;
    if (name == "undefined" || name == "Date" || name == "Temporal" ||
        name == "SharedArrayBuffer" || name == "Atomics") return 8;
    return -1;
}

enum class Op : std::uint8_t {
    LoadUndef, LoadNull, LoadBool, LoadK, LoadRegExp, Move,
    GetGlobal,       // if (b & 0x8000) throw Ref(names[b&0x7FFF]) else R[a] = stdlib.entries[b]
    TypeofGlobal,    // R[a] = kTypeofGlobalStr[b] (0=undef, 1=function, 2=object)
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
    AddImm, SubImm, MulImm, // R[a] = R[b] op int16_t(c) (zero consts[] load!)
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
    Call1,           // direct 1-arg call: R[a] = R[b](R[c]) (zero Move setup!)
    CallMethod,      // R[a] = method(R[a], names[b], R[a+1..a+c], flags=MethodId|opt)
    CallMethod0,     // direct 0-arg method: R[a] = R[b].names[c]() (flags=MethodId|opt)
    CallMethod1,     // direct 1-arg known method: R[a] = R[b].mid(R[c]) (flags=MethodId|opt)
    RetAddImm,       // return R[a] + int16_t(b)
    RetMulImm,       // return R[a] * int16_t(b)
    Return,          // return R[a] (or undef if b == 0)
    ExportDefault,   // *out_export = R[a]

    EnterTry,        // push TryDesc[a] onto active tries
    LeaveTry,        // pop top try
    LeaveTryFinally, // mark top try in_finally=true, pending=None, jump to finally_pc
    EndFinally,      // pop top try and execute pending action (None/Jump/Return/Throw)
    ExitViaTry,      // unwind a tries for break/continue -> sbx target_pc
    JmpNeqK,         // if (!js_strict_eq(R[a], K[b])) pc += int16_t(c)
    JmpNeqImm,       // if (!js_strict_eq(R[a], int16_t(b))) pc += int16_t(c)
    JmpEqImm,        // if (js_strict_eq(R[a], int16_t(b))) pc += int16_t(c)
    JmpGtK,          // if (!(R[a] <= K[b])) pc += int16_t(c)
    JmpGtImm,        // if (!(R[a] <= int16_t(b))) pc += int16_t(c)
    JmpModNeq0,      // if (js_fmod(R[a], K[b]) != 0.0) pc += int16_t(c)
    JmpRegExpTestFalse, // if (!R[a].test(flags&1 ? R[b].trim() : R[b])) pc += int16_t(c)
    ForIncLeK,       // R[a] += 1; if (flags ? R[a] < K[b] : R[a] <= K[b]) pc += int16_t(c)
    ForIncLeImm,     // R[a] += 1; if (flags ? R[a] < int16_t(b) : R[a] <= int16_t(b)) pc += int16_t(c)
    Throw,           // throw JsError(R[a].to_str())
};

#if defined(__clang__) && __has_attribute(preserve_none)
#define JS_PRESERVE_NONE __attribute__((preserve_none))
#else
#define JS_PRESERVE_NONE
#endif

struct JsVmState;
struct JsThreadedInstr;
using JsOpHandler = void (JS_PRESERVE_NONE *)(
    const JsThreadedInstr* ip,
    JsVal* regs,
    const JsVal* consts,
    std::ptrdiff_t steps_rem,
    std::uint64_t ins_raw,
    JsVmState* st);

struct JsThreadedInstr {
    JsOpHandler fn = nullptr;
    std::uint64_t raw = 0;
};
static_assert(sizeof(JsThreadedInstr) == 16);

const JsOpHandler* js_op_table() noexcept;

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
    struct StaticExport {
        bool valid = false;
        bool has_id = false;
        bool has_only_pure_keys = false;
        std::string id;
        std::vector<std::pair<std::string, std::shared_ptr<const JsProto>>> hooks;
    };
    std::vector<Instr> code;
    std::vector<JsThreadedInstr> threaded;
    std::vector<JsVal> consts;
    std::vector<JsFastModK> const_fastmod;
    std::vector<std::shared_ptr<const FastRegExp>> const_regexes;
    std::deque<std::string> const_strings;
    std::vector<std::string> names;
    std::vector<std::shared_ptr<const JsProto>> sub_protos;
    std::vector<UpvalDesc> upval_descs;
    std::vector<TryDesc> try_descs;
    std::uint16_t num_params = 0;
    std::uint16_t max_regs = 0;
    std::uint16_t num_boxes = 0;
    bool uses_param0 = false;
    StaticExport static_export;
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
struct JsFlatNameSet {
    std::vector<std::string_view> items;
    void insert(std::string_view s) {
        for (std::string_view x : items) {
            if (x == s) return;
        }
        items.push_back(s);
    }
    [[nodiscard]] bool contains(std::string_view s) const noexcept {
        for (std::string_view x : items) {
            if (x == s) return true;
        }
        return false;
    }
};

void collect_js_nested_idents_expr(const Expr& e, bool inside_fn, JsFlatNameSet& out);
void collect_js_nested_idents_stmt(const Stmt& s, bool inside_fn, JsFlatNameSet& out);

void collect_js_nested_idents_expr(const Expr& e, bool inside_fn, JsFlatNameSet& out) {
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

void collect_js_nested_idents_stmt(const Stmt& s, bool inside_fn, JsFlatNameSet& out) {
    if (s.expr) collect_js_nested_idents_expr(*s.expr, inside_fn, out);
    if (s.expr2) collect_js_nested_idents_expr(*s.expr2, inside_fn, out);
    if (s.init_s) collect_js_nested_idents_stmt(*s.init_s, inside_fn, out);
    if (s.then_s) collect_js_nested_idents_stmt(*s.then_s, inside_fn, out);
    if (s.else_s) collect_js_nested_idents_stmt(*s.else_s, inside_fn, out);
    if (s.finally_s) collect_js_nested_idents_stmt(*s.finally_s, inside_fn, out);
    for (const auto& st : s.block) collect_js_nested_idents_stmt(*st, inside_fn, out);
}

[[nodiscard]] inline bool try_js_exact_i16(const JsAstLit& lit, std::int16_t& out) noexcept {
    if (!lit.is_num()) return false;
    const double d = lit.num;
    if (d >= -32768.0 && d <= 32767.0 && std::trunc(d) == d && !(d == 0.0 && std::signbit(d))) {
        out = static_cast<std::int16_t>(d);
        return true;
    }
    return false;
}

[[nodiscard]] bool is_js_inlineable_leaf_expr(
    const Expr& e, std::span<const std::string_view> allowed,
    std::string_view fn_name, std::string_view param_name, bool& param_assigned) noexcept {
    switch (e.kind) {
        case Expr::Kind::Lit:
            return true;
        case Expr::Kind::Ident:
            if (e.text == fn_name) return false;
            for (auto a : allowed) if (a == e.text) return true;
            return false;
        case Expr::Kind::Unary:
            if (e.text == "new") return false;
            return e.a && is_js_inlineable_leaf_expr(*e.a, allowed, fn_name, param_name, param_assigned);
        case Expr::Kind::Binary:
        case Expr::Kind::Index:
            return e.a && e.b &&
                   is_js_inlineable_leaf_expr(*e.a, allowed, fn_name, param_name, param_assigned) &&
                   is_js_inlineable_leaf_expr(*e.b, allowed, fn_name, param_name, param_assigned);
        case Expr::Kind::Cond:
            return e.a && e.b && e.c &&
                   is_js_inlineable_leaf_expr(*e.a, allowed, fn_name, param_name, param_assigned) &&
                   is_js_inlineable_leaf_expr(*e.b, allowed, fn_name, param_name, param_assigned) &&
                   is_js_inlineable_leaf_expr(*e.c, allowed, fn_name, param_name, param_assigned);
        case Expr::Kind::Postfix:
            if (!e.a || e.a->kind != Expr::Kind::Ident) return false;
            if (!is_js_inlineable_leaf_expr(*e.a, allowed, fn_name, param_name, param_assigned)) return false;
            if (e.a->text == param_name) param_assigned = true;
            return true;
        case Expr::Kind::Assign:
            if (!e.a || e.a->kind != Expr::Kind::Ident || !e.b) return false;
            if (!is_js_inlineable_leaf_expr(*e.a, allowed, fn_name, param_name, param_assigned)) return false;
            if (!is_js_inlineable_leaf_expr(*e.b, allowed, fn_name, param_name, param_assigned)) return false;
            if (e.a->text == param_name) param_assigned = true;
            return true;
        default:
            return false; // Reject Call, FnExpr, ObjLit, ArrLit, Member, OptMember
    }
}

[[nodiscard]] bool is_js_inlineable_leaf_stmt(
    const Stmt& s, std::vector<std::string_view>& allowed,
    std::string_view fn_name, std::string_view param_name, bool& param_assigned, std::size_t& budget) noexcept {
    if (++budget > 8) return false;
    switch (s.kind) {
        case Stmt::Kind::Block: {
            const std::size_t mark = allowed.size();
            for (const auto& st : s.block) {
                if (!is_js_inlineable_leaf_stmt(*st, allowed, fn_name, param_name, param_assigned, budget)) return false;
            }
            allowed.resize(mark);
            return true;
        }
        case Stmt::Kind::VarDecl:
            if (s.expr && !is_js_inlineable_leaf_expr(*s.expr, allowed, fn_name, param_name, param_assigned)) return false;
            allowed.push_back(s.name);
            return true;
        case Stmt::Kind::ExprStmt:
            return !s.expr || is_js_inlineable_leaf_expr(*s.expr, allowed, fn_name, param_name, param_assigned);
        case Stmt::Kind::IfStmt: {
            if (!s.expr || !is_js_inlineable_leaf_expr(*s.expr, allowed, fn_name, param_name, param_assigned)) return false;
            const std::size_t m0 = allowed.size();
            if (!s.then_s || !is_js_inlineable_leaf_stmt(*s.then_s, allowed, fn_name, param_name, param_assigned, budget)) return false;
            allowed.resize(m0);
            if (s.else_s) {
                const std::size_t m1 = allowed.size();
                if (!is_js_inlineable_leaf_stmt(*s.else_s, allowed, fn_name, param_name, param_assigned, budget)) return false;
                allowed.resize(m1);
            }
            return true;
        }
        case Stmt::Kind::ReturnStmt:
            return !s.expr || is_js_inlineable_leaf_expr(*s.expr, allowed, fn_name, param_name, param_assigned);
        default:
            return false;
    }
}

[[nodiscard]] bool check_js_inlineable_leaf_fn(
    const Expr& fn_expr, std::string_view fn_name, bool& param_assigned_out) noexcept {
    if (fn_expr.fn_params.size() != 1 || fn_expr.fn_params[0].second != nullptr) return false;
    param_assigned_out = false;
    std::vector<std::string_view> allowed;
    allowed.reserve(8);
    allowed.push_back(fn_expr.fn_params[0].first);
    if (fn_expr.a) {
        return is_js_inlineable_leaf_expr(*fn_expr.a, allowed, fn_name, fn_expr.fn_params[0].first, param_assigned_out);
    }
    if (fn_expr.fn_body.empty() || fn_expr.fn_body.size() > 8) return false;
    std::size_t budget = 0;
    for (const auto& st : fn_expr.fn_body) {
        if (!is_js_inlineable_leaf_stmt(*st, allowed, fn_name, fn_expr.fn_params[0].first, param_assigned_out, budget)) {
            return false;
        }
    }
    return true;
}

bool is_js_expr_only_direct_1arg(const Expr& e, std::string_view name) noexcept;
bool is_js_stmt_only_direct_1arg(const Stmt& s, std::string_view name) noexcept;
bool is_js_stmts_only_direct_1arg(std::span<const StmtPtr> stmts, std::string_view name) noexcept;

bool is_js_expr_only_direct_1arg(const Expr& e, std::string_view name) noexcept {
    switch (e.kind) {
        case Expr::Kind::Lit:
            return true;
        case Expr::Kind::Ident:
            return e.text != name;
        case Expr::Kind::ObjLit:
            for (const auto& [k, v] : e.obj_entries) {
                if (v && !is_js_expr_only_direct_1arg(*v, name)) return false;
            }
            return true;
        case Expr::Kind::ArrLit:
            for (const auto& it : e.list) {
                if (it && !is_js_expr_only_direct_1arg(*it, name)) return false;
            }
            return true;
        case Expr::Kind::FnExpr:
            return false; // conservatively bail on nested closures
        case Expr::Kind::Member:
        case Expr::Kind::OptMember:
        case Expr::Kind::Unary:
        case Expr::Kind::Postfix:
            return !e.a || is_js_expr_only_direct_1arg(*e.a, name);
        case Expr::Kind::Index:
        case Expr::Kind::Binary:
        case Expr::Kind::Assign:
            return (!e.a || is_js_expr_only_direct_1arg(*e.a, name)) &&
                   (!e.b || is_js_expr_only_direct_1arg(*e.b, name));
        case Expr::Kind::Cond:
            return (!e.a || is_js_expr_only_direct_1arg(*e.a, name)) &&
                   (!e.b || is_js_expr_only_direct_1arg(*e.b, name)) &&
                   (!e.c || is_js_expr_only_direct_1arg(*e.c, name));
        case Expr::Kind::Call: {
            const bool is_direct = (e.a && e.a->kind == Expr::Kind::Ident && e.a->text == name);
            if (is_direct) {
                if (e.list.size() != 1) return false;
            } else {
                if (e.a && !is_js_expr_only_direct_1arg(*e.a, name)) return false;
            }
            for (const auto& arg : e.list) {
                if (arg && !is_js_expr_only_direct_1arg(*arg, name)) return false;
            }
            return true;
        }
    }
    return false;
}

bool is_js_stmt_only_direct_1arg(const Stmt& s, std::string_view name) noexcept {
    switch (s.kind) {
        case Stmt::Kind::Block:
            return is_js_stmts_only_direct_1arg(s.block, name);
        case Stmt::Kind::VarDecl:
            return !s.expr || is_js_expr_only_direct_1arg(*s.expr, name);
        case Stmt::Kind::ExprStmt:
        case Stmt::Kind::ReturnStmt:
        case Stmt::Kind::ThrowStmt:
        case Stmt::Kind::ExportDefault:
            return !s.expr || is_js_expr_only_direct_1arg(*s.expr, name);
        case Stmt::Kind::IfStmt:
            return (!s.expr || is_js_expr_only_direct_1arg(*s.expr, name)) &&
                   (!s.then_s || is_js_stmt_only_direct_1arg(*s.then_s, name)) &&
                   (!s.else_s || is_js_stmt_only_direct_1arg(*s.else_s, name));
        case Stmt::Kind::WhileStmt:
        case Stmt::Kind::DoWhileStmt:
            return (!s.expr || is_js_expr_only_direct_1arg(*s.expr, name)) &&
                   (!s.then_s || is_js_stmt_only_direct_1arg(*s.then_s, name));
        case Stmt::Kind::ForClassicStmt: {
            if (s.init_s && !is_js_stmt_only_direct_1arg(*s.init_s, name)) return false;
            if (s.init_s && s.init_s->kind == Stmt::Kind::VarDecl && s.init_s->name == name) return true;
            return (!s.expr || is_js_expr_only_direct_1arg(*s.expr, name)) &&
                   (!s.expr2 || is_js_expr_only_direct_1arg(*s.expr2, name)) &&
                   (!s.then_s || is_js_stmt_only_direct_1arg(*s.then_s, name));
        }
        case Stmt::Kind::ForOfStmt:
        case Stmt::Kind::ForInStmt:
            if (s.expr && !is_js_expr_only_direct_1arg(*s.expr, name)) return false;
            if (s.name == name) return true;
            return !s.then_s || is_js_stmt_only_direct_1arg(*s.then_s, name);
        case Stmt::Kind::TryStmt:
            return (!s.then_s || is_js_stmt_only_direct_1arg(*s.then_s, name)) &&
                   (s.name == name || !s.else_s || is_js_stmt_only_direct_1arg(*s.else_s, name)) &&
                   (!s.finally_s || is_js_stmt_only_direct_1arg(*s.finally_s, name));
        case Stmt::Kind::BreakStmt:
        case Stmt::Kind::ContinueStmt:
            return true;
    }
    return false;
}

bool is_js_stmts_only_direct_1arg(std::span<const StmtPtr> stmts, std::string_view name) noexcept {
    for (const auto& sp : stmts) {
        if (!is_js_stmt_only_direct_1arg(*sp, name)) return false;
        if (sp->kind == Stmt::Kind::VarDecl && sp->name == name) return true; // shadowed in this block
    }
    return true;
}

struct JsCompiler {
    JsCompiler* parent = nullptr;
    std::shared_ptr<JsProto> proto = std::make_shared<JsProto>();
    JsFlatNameSet captured_names;

    struct LocalVar {
        std::string name;
        std::uint16_t slot = 0;
        bool boxed = false;
        bool is_const = false;
        const Expr* inline_leaf = nullptr;
        bool inline_leaf_param_assigned = false;
    };
    std::vector<LocalVar> locals;
    std::vector<std::uint16_t> scope_marks;
    std::vector<std::uint16_t> reg_marks;
    std::uint16_t next_reg = 0;
    std::uint16_t try_depth = 0;

    struct InlineReturnCtx {
        std::uint16_t dst = 0;
        bool at_tail = false;
        std::vector<std::size_t> end_jmps;
    };
    InlineReturnCtx* inline_ret = nullptr;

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
            if (proto->consts[i].raw_bits() == v.raw_bits()) return static_cast<std::uint16_t>(i);
        }
        auto idx = static_cast<std::uint16_t>(proto->consts.size());
        proto->consts.push_back(v);
        proto->const_fastmod.push_back(make_js_fastmod_k(v));
        return idx;
    }

    std::uint16_t add_const_num(double d) {
        if (d >= -2147483648.0 && d <= 2147483647.0 && std::trunc(d) == d && !(d == 0.0 && std::signbit(d))) {
            return add_const_val(JsVal::from_int(static_cast<std::int32_t>(d)));
        }
        return add_const_val(JsVal{d});
    }

    std::uint16_t add_const(const JsAstLit& lit) {
        switch (lit.tag) {
            case JsTag::Undef: return add_const_val(JsVal{});
            case JsTag::Null: return add_const_val(JsVal{nullptr});
            case JsTag::Bool: return add_const_val(JsVal{lit.b});
            case JsTag::Num: return add_const_num(lit.num);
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
        if (op == Op::JmpNeqK || op == Op::JmpNeqImm || op == Op::JmpEqImm || op == Op::JmpGtK || op == Op::JmpGtImm ||
            op == Op::JmpModNeq0 || op == Op::JmpRegExpTestFalse ||
            op == Op::ForIncLeK || op == Op::ForIncLeImm) {
            if (offset < -32768 || offset > 32767) throw JsError("Branch offset out of range");
            proto->code[jmp_pc].c = static_cast<std::uint16_t>(static_cast<std::int16_t>(offset));
        } else {
            proto->code[jmp_pc].set_sbx(offset);
        }
    }

    std::size_t emit_cond_jmp_false(const Expr& cond) {
        const std::uint16_t saved = next_reg;
        // Fused zero-copy regex test branch: `rx.test(s)` and `rx.test(s.trim())`!
        if (cond.kind == Expr::Kind::Call && cond.list.size() == 1 &&
            cond.a && cond.a->kind == Expr::Kind::Member && cond.a->text == "test") {
            const Expr& rx_e = *cond.a->a;
            const Expr& arg_e = *cond.list[0];
            const bool is_trim = (arg_e.kind == Expr::Kind::Call && arg_e.list.empty() &&
                                  arg_e.a && arg_e.a->kind == Expr::Kind::Member && arg_e.a->text == "trim");
            const Expr& str_e = is_trim ? *arg_e.a->a : arg_e;
            bool rx_stable = false;
            if (rx_e.kind == Expr::Kind::Ident) {
                const auto rv = resolve_var(rx_e.text);
                if (rv.kind == VarKind::LocalReg &&
                    (rv.is_const || str_e.kind == Expr::Kind::Ident || str_e.kind == Expr::Kind::Lit)) {
                    rx_stable = true;
                }
            }
            std::uint16_t rx_r;
            if (rx_stable) {
                rx_r = compile_expr_any(rx_e);
            } else {
                rx_r = alloc_reg();
                compile_expr_to(rx_e, rx_r);
            }
            std::uint16_t str_r = compile_expr_any(str_e);
            next_reg = saved;
            return emit(Op::JmpRegExpTestFalse, rx_r, str_r, 0, is_trim ? 1u : 0u);
        }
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
                std::int16_t imm16 = 0;
                if (try_js_exact_i16(cond.b->lit, imm16)) {
                    next_reg = saved;
                    return emit(Op::JmpNeqImm, lr, static_cast<std::uint16_t>(imm16), 0);
                }
                std::uint16_t ki = add_const(cond.b->lit);
                next_reg = saved;
                return emit(Op::JmpNeqK, lr, ki, 0);
            }
            if (cond.text == "<=" && cond.b->lit.is_num()) {
                std::uint16_t lr = compile_expr_any(*cond.a);
                std::int16_t imm16 = 0;
                if (try_js_exact_i16(cond.b->lit, imm16)) {
                    next_reg = saved;
                    return emit(Op::JmpGtImm, lr, static_cast<std::uint16_t>(imm16), 0);
                }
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
                if (i == 1 && parent->proto->num_params >= 1) parent->proto->uses_param0 = true;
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
                if (i == 1 && proto->num_params >= 1) proto->uses_param0 = true;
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
                    const int slot = resolve_js_stdlib_slot(e.text);
                    if (slot == 8) emit(Op::LoadUndef, dst);
                    else if (slot >= 0) emit(Op::GetGlobal, dst, static_cast<std::uint16_t>(slot));
                    else emit(Op::GetGlobal, dst, static_cast<std::uint16_t>(kGlobalMissingFlag | rv.idx));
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
                emit(is_dec ? Op::SubK : Op::AddK, nr, dst, add_const_num(1.0));
                emit_store_var(rv, nr);
                next_reg = saved;
                return;
            }
            case Expr::Kind::Call: {
                const std::size_t nargs = e.list.size();
                // Pre-compiled literal `new RegExp("pat", "flags")` / `RegExp(...)` -> Op::LoadRegExp!
                if (e.a->kind == Expr::Kind::Ident && e.a->text == "RegExp" && nargs <= 2 &&
                    resolve_var("RegExp").kind == VarKind::Global) {
                    const bool arg0_ok = (nargs == 0) || (e.list[0]->kind == Expr::Kind::Lit && e.list[0]->lit.is_str());
                    const bool arg1_ok = (nargs < 2) || (e.list[1]->kind == Expr::Kind::Lit && e.list[1]->lit.is_str());
                    if (arg0_ok && arg1_ok) {
                        const std::string_view pat = (nargs >= 1) ? std::string_view(e.list[0]->lit.str) : std::string_view{};
                        const std::string_view fl = (nargs >= 2) ? std::string_view(e.list[1]->lit.str) : std::string_view{};
                        if (pat.size() <= 1024) {
                            const bool icase = (fl.find('i') != std::string_view::npos);
                            try {
                                auto compiled = FastRegExp::compile(pat, icase);
                                const auto re_idx = static_cast<std::uint16_t>(proto->const_regexes.size());
                                proto->const_regexes.push_back(std::move(compiled));
                                emit(Op::LoadRegExp, dst, re_idx);
                                next_reg = saved;
                                return;
                            } catch (...) {
                                // Invalid pattern: fall through to runtime RegExp call so errors throw lazily when executed.
                            }
                        }
                    }
                }
                // Compile-time inlining for immutable, non-captured, pure tiny 1-arg leaf functions (`const f = (x) => ...`)
                if (nargs == 1 && e.a->kind == Expr::Kind::Ident && inline_ret == nullptr) {
                    const LocalVar* leaf_lv = nullptr;
                    for (std::size_t li = locals.size(); li > 0; --li) {
                        if (locals[li - 1].name == e.a->text) {
                            if (locals[li - 1].is_const && !locals[li - 1].boxed &&
                                locals[li - 1].inline_leaf != nullptr) {
                                leaf_lv = &locals[li - 1];
                            }
                            break;
                        }
                    }
                    if (leaf_lv != nullptr) {
                        const Expr& fn_e = *leaf_lv->inline_leaf;
                        const bool param_mut = leaf_lv->inline_leaf_param_assigned;
                        push_scope();
                        std::uint16_t arg_r = 0;
                        if (!param_mut && e.list[0]->kind == Expr::Kind::Ident) {
                            const auto arv = resolve_var(e.list[0]->text);
                            if (arv.kind == VarKind::LocalReg) {
                                arg_r = arv.idx;
                            } else {
                                arg_r = alloc_reg();
                                compile_expr_to(*e.list[0], arg_r);
                            }
                        } else {
                            arg_r = alloc_reg();
                            compile_expr_to(*e.list[0], arg_r);
                        }
                        locals.push_back(LocalVar{fn_e.fn_params[0].first, arg_r, false, false});
                        if (fn_e.a) {
                            compile_expr_to(*fn_e.a, dst);
                        } else if (fn_e.fn_body.size() == 1 && fn_e.fn_body[0]->kind == Stmt::Kind::ReturnStmt) {
                            const auto& rs = *fn_e.fn_body[0];
                            if (rs.expr) compile_expr_to(*rs.expr, dst);
                            else emit(Op::LoadUndef, dst);
                        } else {
                            InlineReturnCtx ctx{dst, false, {}};
                            inline_ret = &ctx;
                            for (std::size_t bi = 0; bi < fn_e.fn_body.size(); ++bi) {
                                ctx.at_tail = (bi + 1 == fn_e.fn_body.size());
                                compile_stmt(*fn_e.fn_body[bi]);
                            }
                            inline_ret = nullptr;
                            if (fn_e.fn_body.back()->kind != Stmt::Kind::ReturnStmt) {
                                emit(Op::LoadUndef, dst);
                            }
                            for (std::size_t rj : ctx.end_jmps) patch_jmp(rj, proto->code.size());
                        }
                        pop_scope();
                        next_reg = saved;
                        return;
                    }
                }
                auto is_stable_ident_reg = [&](const Expr& target, const Expr& other_arg) -> bool {
                    if (target.kind != Expr::Kind::Ident) return false;
                    const auto rv = resolve_var(target.text);
                    if (rv.kind != VarKind::LocalReg) return false;
                    if (rv.is_const) return true;
                    return other_arg.kind == Expr::Kind::Ident || other_arg.kind == Expr::Kind::Lit;
                };
                // Direct method call fast path without allocating bound JsFn closure!
                if (e.a->kind == Expr::Kind::Member || e.a->kind == Expr::Kind::OptMember) {
                    const MethodId mid_enum = resolve_method_id(e.a->text);
                    const std::uint8_t mid = static_cast<std::uint8_t>(mid_enum);
                    const std::uint8_t opt_bit = (e.a->kind == Expr::Kind::OptMember) ? 0x80u : 0u;
                    if (nargs == 0) {
                        std::uint16_t recv_r = compile_expr_any(*e.a->a);
                        emit(Op::CallMethod0, dst, recv_r, add_name(e.a->text), static_cast<std::uint8_t>(mid | opt_bit));
                        next_reg = saved;
                        return;
                    }
                    if (nargs == 1 && mid_enum != MethodId::None) {
                        std::uint16_t recv_r;
                        if (is_stable_ident_reg(*e.a->a, *e.list[0])) {
                            recv_r = compile_expr_any(*e.a->a);
                        } else {
                            recv_r = alloc_reg();
                            compile_expr_to(*e.a->a, recv_r);
                        }
                        std::uint16_t arg_r = compile_expr_any(*e.list[0]);
                        emit(Op::CallMethod1, dst, recv_r, arg_r, static_cast<std::uint8_t>(mid | opt_bit));
                        next_reg = saved;
                        return;
                    }
                    const std::uint16_t call_base = (dst >= saved) ? dst : next_reg;
                    if (call_base + 1 + nargs > next_reg) {
                        next_reg = static_cast<std::uint16_t>(call_base + 1 + nargs);
                        if (next_reg > proto->max_regs) proto->max_regs = next_reg;
                    }
                    compile_expr_to(*e.a->a, call_base);
                    for (std::size_t i = 0; i < nargs; ++i) {
                        compile_expr_to(*e.list[i], static_cast<std::uint16_t>(call_base + 1 + i));
                    }
                    emit(Op::CallMethod, call_base, add_name(e.a->text), static_cast<std::uint16_t>(nargs),
                         static_cast<std::uint8_t>(mid | opt_bit));
                    if (call_base != dst) emit(Op::Move, dst, call_base);
                    next_reg = saved;
                    return;
                }
                if (nargs == 1) {
                    std::uint16_t fn_r;
                    if (is_stable_ident_reg(*e.a, *e.list[0])) {
                        fn_r = compile_expr_any(*e.a);
                    } else {
                        fn_r = alloc_reg();
                        compile_expr_to(*e.a, fn_r);
                    }
                    std::uint16_t arg_r = compile_expr_any(*e.list[0]);
                    emit(Op::Call1, dst, fn_r, arg_r);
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
                            const int slot = resolve_js_stdlib_slot(e.a->text);
                            std::uint16_t tk = 0; // "undefined"
                            if (slot >= 0 && slot <= 3) tk = 1; // "function"
                            else if (slot >= 4 && slot <= 7) tk = 2; // "object"
                            emit(Op::TypeofGlobal, dst, tk);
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
                    std::int16_t imm16 = 0;
                    if (try_js_exact_i16(e.b->lit, imm16)) {
                        if (op == "+") { emit(Op::AddImm, dst, lr, static_cast<std::uint16_t>(imm16)); next_reg = saved; return; }
                        if (op == "-") { emit(Op::SubImm, dst, lr, static_cast<std::uint16_t>(imm16)); next_reg = saved; return; }
                        if (op == "*") { emit(Op::MulImm, dst, lr, static_cast<std::uint16_t>(imm16)); next_reg = saved; return; }
                    }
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
                        std::int16_t imm16 = 0;
                        if (try_js_exact_i16(e.b->lit, imm16)) {
                            emit(e.text == "+=" ? Op::AddImm : Op::SubImm, rv.idx, rv.idx, static_cast<std::uint16_t>(imm16));
                        } else {
                            emit(e.text == "+=" ? Op::AddK : Op::SubK, rv.idx, rv.idx, add_const(e.b->lit));
                        }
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

    void compile_stmt_list(std::span<const StmtPtr> list) {
        for (std::size_t i = 0; i < list.size(); ++i) {
            compile_stmt(*list[i], list.subspan(i + 1));
        }
    }

    void compile_stmt(const Stmt& s, std::span<const StmtPtr> trailing = {}) {
        const std::uint16_t saved = next_reg;
        switch (s.kind) {
            case Stmt::Kind::Block:
                push_scope();
                compile_stmt_list(s.block);
                pop_scope();
                return;
            case Stmt::Kind::VarDecl: {
                const bool is_fn = (s.expr && s.expr->kind == Expr::Kind::FnExpr);
                if (is_fn) {
                    const auto lv = declare_local(s.name, s.is_const);
                    const std::size_t lv_idx = locals.size() - 1;
                    if (lv.boxed) {
                        emit(Op::NewBox, lv.slot, kNoSlot);
                        const std::uint16_t sv = next_reg;
                        std::uint16_t tr = alloc_reg();
                        compile_expr_to(*s.expr, tr);
                        emit(Op::StoreBox, lv.slot, tr);
                        next_reg = sv;
                    } else {
                        bool param_mut = false;
                        const bool inlineable = s.is_const && check_js_inlineable_leaf_fn(*s.expr, s.name, param_mut);
                        if (inlineable) {
                            locals[lv_idx].inline_leaf = s.expr.get();
                            locals[lv_idx].inline_leaf_param_assigned = param_mut;
                        }
                        // Dead closure elision: if `const fn = ...` is only ever called directly with 1 arg,
                        // skip compiling sub_proto and emitting Op::Closure!
                        if (!inlineable || !is_js_stmts_only_direct_1arg(trailing, s.name)) {
                            compile_expr_to(*s.expr, lv.slot);
                        }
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
                                std::int16_t imm16 = 0;
                                if (try_js_exact_i16(s.expr->b->lit, imm16)) {
                                    emit(s.expr->text == "+=" ? Op::AddImm : Op::SubImm, rv.idx, rv.idx, static_cast<std::uint16_t>(imm16));
                                } else {
                                    emit(s.expr->text == "+=" ? Op::AddK : Op::SubK, rv.idx, rv.idx, add_const(s.expr->b->lit));
                                }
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
                if (inline_ret != nullptr) {
                    if (s.expr) compile_expr_to(*s.expr, inline_ret->dst);
                    else emit(Op::LoadUndef, inline_ret->dst);
                    if (!inline_ret->at_tail) {
                        inline_ret->end_jmps.push_back(emit_jmp(Op::Jmp));
                    }
                    next_reg = saved;
                    return;
                }
                if (s.expr) {
                    const auto& v = *s.expr;
                    if (v.kind == Expr::Kind::Binary && (v.text == "+" || v.text == "*") &&
                        v.b && v.b->kind == Expr::Kind::Lit) {
                        std::int16_t imm16 = 0;
                        if (try_js_exact_i16(v.b->lit, imm16)) {
                            const std::uint16_t lr = compile_expr_any(*v.a);
                            emit(v.text == "+" ? Op::RetAddImm : Op::RetMulImm, lr, static_cast<std::uint16_t>(imm16), 0);
                            next_reg = saved;
                            return;
                        }
                    }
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
                // Inverted single-instruction break/continue guard: `if (x === imm16) break/continue;`
                if (!s.else_s && !loops.empty() && try_depth == loops.back().try_depth && s.then_s &&
                    s.expr && s.expr->kind == Expr::Kind::Binary &&
                    (s.expr->text == "===" || s.expr->text == "==") &&
                    s.expr->b && s.expr->b->kind == Expr::Kind::Lit) {
                    const Stmt* leaf_then = s.then_s.get();
                    if (leaf_then->kind == Stmt::Kind::Block && leaf_then->block.size() == 1) {
                        leaf_then = leaf_then->block[0].get();
                    }
                    if (leaf_then->kind == Stmt::Kind::BreakStmt || leaf_then->kind == Stmt::Kind::ContinueStmt) {
                        std::int16_t imm16 = 0;
                        if (try_js_exact_i16(s.expr->b->lit, imm16)) {
                            const std::uint16_t lr = compile_expr_any(*s.expr->a);
                            next_reg = saved;
                            const std::size_t j = emit(Op::JmpEqImm, lr, static_cast<std::uint16_t>(imm16), 0);
                            if (leaf_then->kind == Stmt::Kind::BreakStmt) loops.back().break_jmps.push_back(j);
                            else loops.back().continue_jmps.push_back(j);
                            return;
                        }
                    }
                }
                const bool prev_tail = inline_ret ? inline_ret->at_tail : false;
                if (inline_ret) inline_ret->at_tail = false;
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
                if (inline_ret) inline_ret->at_tail = prev_tail;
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
                bool fused_is_imm = false;
                std::int16_t fused_imm16 = 0;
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
                        fused_is_imm = try_js_exact_i16(s.expr->b->lit, fused_imm16);
                        if (!fused_is_imm) fused_lim_k = add_const(s.expr->b->lit);
                        fused_is_lt = (s.expr->text == "<");
                        if (fused_is_imm && fused_is_lt && fused_imm16 > std::numeric_limits<std::int16_t>::min()) {
                            fused_imm16 = static_cast<std::int16_t>(fused_imm16 - 1);
                            fused_is_lt = false;
                        }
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
                        const std::size_t jloop = fused_is_imm
                            ? emit(Op::ForIncLeImm, fused_reg, static_cast<std::uint16_t>(fused_imm16), 0, fused_is_lt ? 1u : 0u)
                            : emit(Op::ForIncLeK, fused_reg, fused_lim_k, 0, fused_is_lt ? 1u : 0u);
                        patch_jmp(jloop, body_pc);
                    } else {
                        emit(Op::AddK, fused_reg, fused_reg, add_const_num(1.0));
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
                            emit(s.expr2->text == "--" ? Op::SubK : Op::AddK, rv.idx, rv.idx, add_const_num(1.0));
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
                if (i == 0) proto->uses_param0 = true;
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
            compile_stmt_list(body);
            emit(Op::Return, 0, 0);
        }
        // Detect zero-side-effect pure static plugin module:
        //   export default { id: "str", hooks: { "name": (...) => ... } };
        // Eliminates module-body VM execution and temp JsObj/JsFn churn on every hook invocation!
        if (!parent && params.empty() && !expr_body && body.size() == 1 &&
            body[0]->kind == Stmt::Kind::ExportDefault &&
            body[0]->expr && body[0]->expr->kind == Expr::Kind::ObjLit) {
            bool ok = true;
            bool has_id = false;
            bool only_pure_keys = true;
            std::string id_str;
            std::vector<std::pair<std::string, std::shared_ptr<const JsProto>>> hooks;
            std::size_t sub_idx = 0;
            for (const auto& [k, ve] : body[0]->expr->obj_entries) {
                if (k == "activate") { ok = false; break; }
                if (k != "id" && k != "hooks") only_pure_keys = false;
                if (k == "id") {
                    if (ve->kind == Expr::Kind::Lit && ve->lit.is_str()) {
                        has_id = true;
                        id_str = ve->lit.str;
                    } else {
                        ok = false; break;
                    }
                } else if (k == "hooks") {
                    if (ve->kind != Expr::Kind::ObjLit) { ok = false; break; }
                    for (const auto& [hk, hve] : ve->obj_entries) {
                        if (hve->kind != Expr::Kind::FnExpr || sub_idx >= proto->sub_protos.size()) {
                            ok = false; break;
                        }
                        const auto& hp = proto->sub_protos[sub_idx++];
                        if (!hp->upval_descs.empty()) { ok = false; break; }
                        bool replaced = false;
                        for (auto& [ek, ep] : hooks) {
                            if (ek == hk) { ep = hp; replaced = true; break; }
                        }
                        if (!replaced) hooks.emplace_back(hk, hp);
                    }
                    if (!ok) break;
                } else if (ve->kind == Expr::Kind::Lit) {
                    // Pure literal metadata property (ignored by hook lookup)
                } else {
                    ok = false; break;
                }
            }
            if (ok && sub_idx == proto->sub_protos.size()) {
                proto->static_export.valid = true;
                proto->static_export.has_id = has_id;
                proto->static_export.has_only_pure_keys = only_pure_keys;
                proto->static_export.id = std::move(id_str);
                proto->static_export.hooks = std::move(hooks);
            }
        }
        const JsOpHandler* const tbl = js_op_table();
        proto->threaded.reserve(proto->code.size());
        for (const Instr& ins : proto->code) {
            proto->threaded.push_back(JsThreadedInstr{
                tbl[static_cast<std::size_t>(ins.op)],
                std::bit_cast<std::uint64_t>(ins),
            });
        }
        return proto;
    }
};

// =============================================================================
// Thread-Local 64-Slot Compiled JS Module Cache (non-owning hit, zero atomic ops!)
// =============================================================================
struct JsProtoCache {
    struct Entry {
        std::uint64_t hash = 0;
        std::string source;
        std::shared_ptr<const JsProto> proto;
    };
    std::array<Entry, 64> slots{};

    [[nodiscard]] const JsProto* get_or_compile_ptr(std::string_view source, std::shared_ptr<const JsProto>& overflow_owner) {
        const std::uint64_t h = js_hash_str(source);
        Entry& e = slots[h & 63u];
        if (e.hash == h && e.proto && e.source == source) [[likely]] {
            return e.proto.get();
        }
        auto toks = tokenize(source);
        JsParser parser(std::move(toks));
        auto stmts = parser.parse_module();
        JsCompiler comp;
        auto proto = comp.compile_function({}, nullptr, stmts);
        if (source.size() <= 65536) {
            e.hash = h;
            e.source.assign(source);
            e.proto = std::move(proto);
            return e.proto.get();
        }
        overflow_owner = std::move(proto);
        return overflow_owner.get();
    }
};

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

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__AVX2__)
__attribute__((target("avx2")))
inline void js_ascii_lower_avx2(char* p, std::size_t n, std::size_t& i) noexcept {
    const __m256i v_sub = _mm256_set1_epi8(static_cast<char>(128 + 'A'));
    const __m256i v_lim = _mm256_set1_epi8(static_cast<char>(-128 + 26));
    const __m256i v_32 = _mm256_set1_epi8(0x20);
    for (; i + 32 <= n; i += 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        const __m256i mask = _mm256_cmpgt_epi8(v_lim, _mm256_sub_epi8(v, v_sub));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + i), _mm256_or_si256(v, _mm256_and_si256(mask, v_32)));
    }
    _mm256_zeroupper();
}

__attribute__((target("avx2")))
inline void js_ascii_upper_avx2(char* p, std::size_t n, std::size_t& i) noexcept {
    const __m256i v_sub = _mm256_set1_epi8(static_cast<char>(128 + 'a'));
    const __m256i v_lim = _mm256_set1_epi8(static_cast<char>(-128 + 26));
    const __m256i v_32 = _mm256_set1_epi8(0x20);
    for (; i + 32 <= n; i += 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        const __m256i mask = _mm256_cmpgt_epi8(v_lim, _mm256_sub_epi8(v, v_sub));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + i), _mm256_andnot_si256(_mm256_and_si256(mask, v_32), v));
    }
    _mm256_zeroupper();
}
#endif

inline void js_ascii_lower_inplace(char* p, std::size_t n) noexcept {
    std::size_t i = 0;
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__AVX2__)
    if (n >= 32 && fsus::detail::has_avx2()) js_ascii_lower_avx2(p, n, i);
#endif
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
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__AVX2__)
    if (n >= 32 && fsus::detail::has_avx2()) js_ascii_upper_avx2(p, n, i);
#endif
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
    if (v.is_int()) {
        char buf[16];
        auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), v.as_int_unchecked());
        (void)ec;
        out.append(buf, static_cast<std::size_t>(p - buf));
        return;
    }
    if (v.is_double()) {
        const double d = v.as_double_unchecked();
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
    std::array<JsVal, 8> slot_vals{};

    static JsStdlib build() {
        JsArena& sa = stdlib_js_arena();
        JsStdlib g;
        g.slot_vals[0] = make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            if (args.empty()) return JsVal{&kJsStrError};
            if (args[0].is_str()) return args[0];
            return JsVal{tls_js_arena().new_string(args[0].to_str())};
        }, sa);
        g.slot_vals[1] = make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            if (args.empty()) return JsVal{&kJsStrEmpty};
            if (args[0].is_str()) return args[0];
            return JsVal{tls_js_arena().new_string(args[0].to_str())};
        }, sa);
        g.slot_vals[2] = make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            if (args.empty()) return JsVal::from_int(0);
            if (args[0].is_num()) return args[0];
            if (args[0].is_bool()) return JsVal::from_int(args[0].as_bool_unchecked() ? 1 : 0);
            return JsVal{std::strtod(args[0].to_str().c_str(), nullptr)};
        }, sa);
        g.slot_vals[3] = make_native_fn([](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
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
            re_obj->regex_ptr = js_get_cached_regexp_ptr(pat, icase);
            return JsVal{re_obj};
        }, sa);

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
        g.slot_vals[4] = JsVal{json_ns};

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
        g.slot_vals[5] = JsVal{obj_ns};

        JsObj* reflect_ns = sa.new_obj();
        reflect_ns->set("ownKeys", keys_fn);
        reflect_ns->frozen = true;
        g.slot_vals[6] = JsVal{reflect_ns};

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
        g.slot_vals[7] = JsVal{math_ns};
        return g;
    }
};

const JsStdlib& js_stdlib() {
    static const JsStdlib inst = JsStdlib::build();
    return inst;
}

const std::string* const kJsTypeofGlobalStr[3] = {
    &kJsStrUndefined,
    &kJsStrFunction,
    &kJsStrObject,
};

// =============================================================================
// Register-Pinned [[clang::musttail]] 70-Opcode Zero-Frame Leaf JS VM Kernel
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
    const JsThreadedInstr* ret_ip = nullptr;
    JsVal* regs = nullptr;
    const JsVal* consts = nullptr;
    std::size_t base = 0;
    std::uint16_t ret_slot = 0;
    std::uint8_t fast_ret = 0; // 1 iff !entry_cf && num_boxes == 0 && tries.empty()
    std::uint64_t owned_str_mask = 0;
    std::vector<JsVal*> boxes;
    std::vector<ActiveTry> tries;
};

struct JsVmPool {
    std::vector<JsVal> stack;
    std::array<JsVmFrame, MaxRecursionDepth + 6> frames{};
    std::size_t active_top = 0;
    std::size_t active_fp = 0;
    JsVmPool() { stack.assign(256, JsVal{}); }
};

struct JsThreadRuntime {
    JsArena arena;
    JsProtoCache proto_cache;
    JsRegExpCache re_cache;
    JsVmPool pool;
};

thread_local JsThreadRuntime* g_js_rt_ptr = nullptr;

[[gnu::noinline]] JsThreadRuntime* init_js_runtime() {
    thread_local JsThreadRuntime rt;
    g_js_rt_ptr = &rt;
    return &rt;
}

[[gnu::always_inline]] inline JsThreadRuntime& tls_js_runtime() {
    JsThreadRuntime* p = g_js_rt_ptr;
    if (!p) [[unlikely]] p = init_js_runtime();
    return *p;
}

inline JsArena& tls_js_arena() {
    return tls_js_runtime().arena;
}

[[nodiscard]] const FastRegExp* js_get_cached_regexp_ptr(std::string_view pat, bool icase) {
    JsThreadRuntime& rt = tls_js_runtime();
    return rt.re_cache.get_or_compile_ptr(pat, icase, rt.arena.active_depth > 0);
}

struct JsArenaScope {
    JsThreadRuntime& rt;
    JsArena& arena;
    JsArenaScope() : rt(tls_js_runtime()), arena(rt.arena) { ++arena.active_depth; }
    ~JsArenaScope() {
        if (--arena.active_depth == 0) {
            arena.reset();
            rt.re_cache.clear_retired();
        }
    }
};

struct JsVmState {
    std::uint64_t owned_str_mask = 0;  // offset 0
    JsVmFrame* cf = nullptr;           // offset 8
    const JsProto* pr = nullptr;       // offset 16
    const JsFastModK* fastmod = nullptr; // offset 24
    JsVal* stack_end = nullptr;        // offset 32
    JsVal* high_water_ptr = nullptr;   // offset 40
    JsVmFrame* frames_limit = nullptr; // offset 48
    JsVmFrame* entry_cf = nullptr;     // offset 56
    JsVmFrame* max_cf_used = nullptr;  // offset 64
    JsVmFrame* frames_base = nullptr;  // offset 72
    JsVal* stack_base = nullptr;       // offset 80
    const JsVal* stdlib_vals = nullptr;// offset 88
    JsVmPool* pool = nullptr;
    JsArena* arena = nullptr;
    RuntimeLimits* lim = nullptr;
    std::optional<JsVal>* out_export = nullptr;
    std::size_t entry_rec = 0;
    std::ptrdiff_t step_batch = 0;
    std::ptrdiff_t steps_rem = 0;
    JsVal ret_val{};

    [[nodiscard]] inline std::size_t cur_fp() const noexcept {
        return static_cast<std::size_t>(cf - frames_base);
    }

    [[nodiscard]] inline std::size_t high_water_count() const noexcept {
        const auto diff = reinterpret_cast<std::uintptr_t>(high_water_ptr) -
                          reinterpret_cast<std::uintptr_t>(stack_base);
        return static_cast<std::size_t>(diff / sizeof(JsVal));
    }

    inline void sync_rec() noexcept {
        lim->recursion = entry_rec + static_cast<std::size_t>(cf - entry_cf);
    }

    inline void refresh_stack_ptrs() noexcept {
        JsVal* sb = pool->stack.data();
        if (sb != stack_base) [[unlikely]] {
            const std::size_t hw = high_water_count();
            stack_base = sb;
            high_water_ptr = sb + hw;
        }
        stack_end = stack_base + pool->stack.size();
        if (cf != nullptr) {
            for (JsVmFrame* f = frames_base; f <= cf; ++f) f->regs = stack_base + f->base;
        }
    }

    inline void ensure_stack(std::size_t needed) {
        if (needed > pool->stack.size()) [[unlikely]] {
            if (needed > 32768) throw JsError("JS stack overflow", true);
            const std::size_t hw = high_water_count();
            pool->stack.resize(std::max(pool->stack.size() * 2, needed + 64), JsVal{});
            stack_base = pool->stack.data();
            stack_end = stack_base + pool->stack.size();
            high_water_ptr = stack_base + std::max(hw, needed);
            if (cf != nullptr) {
                for (JsVmFrame* f = frames_base; f <= cf; ++f) f->regs = stack_base + f->base;
            }
            return;
        }
        JsVal* need_ptr = stack_base + needed;
        if (need_ptr > high_water_ptr) high_water_ptr = need_ptr;
    }

    inline std::ptrdiff_t reload_steps() noexcept {
        if (lim->statements >= MaxStatements) [[unlikely]] {
            steps_rem = 1;
            step_batch = 1;
            return 1;
        }
        const std::ptrdiff_t batch = static_cast<std::ptrdiff_t>(
            std::min<std::size_t>(4096uz, (MaxStatements - lim->statements) + 1uz));
        steps_rem = batch;
        step_batch = batch;
        return batch;
    }

    inline void sync_steps(std::ptrdiff_t cur_rem) noexcept {
        const std::ptrdiff_t used = step_batch - cur_rem;
        if (used > 0) lim->statements += static_cast<std::size_t>(used);
        steps_rem = cur_rem;
        step_batch = cur_rem;
        sync_rec();
        const std::size_t fp = cur_fp();
        pool->active_top = cf->base + cf->proto->max_regs;
        pool->active_fp = fp + 1;
    }

    void init_frame(std::size_t fidx, const JsFn* fn, std::size_t base, std::size_t nargs,
                    std::uint16_t ret_slot, const JsVal* ext_args) {
        JsVmFrame* fp_ptr = frames_base + fidx;
        if (fp_ptr > max_cf_used) max_cf_used = fp_ptr;
        JsVmFrame& f = *fp_ptr;
        const JsProto* fpr = fn->proto;
        f.proto = fpr;
        f.fn = fn;
        f.ret_ip = fpr->threaded.data();
        f.consts = fpr->consts.data();
        f.base = base;
        f.ret_slot = ret_slot;
        f.owned_str_mask = 0;
        ensure_stack(base + fpr->max_regs + 4);
        f.regs = stack_base + base;
        if (ext_args != nullptr) {
            const std::size_t copy_n = std::min<std::size_t>(nargs, fpr->num_params);
            for (std::size_t i = 0; i < copy_n; ++i) stack_base[base + i] = ext_args[i];
        }
        for (std::size_t i = nargs; i < fpr->num_params; ++i) stack_base[base + i].set_undef();
        if (fpr->num_boxes > 0) [[unlikely]] f.boxes.resize(fpr->num_boxes);
        else if (!f.boxes.empty()) f.boxes.clear();
        if (!f.tries.empty()) f.tries.clear();
        f.fast_ret = (fp_ptr != entry_cf && fpr->num_boxes == 0) ? 1u : 0u;
        pool->active_top = base + fpr->max_regs;
        pool->active_fp = fidx + 1;
    }

    std::optional<JsVal> try_return(JsVal rv) {
        JsVmFrame& cur = *cf;
        while (!cur.tries.empty()) {
            ActiveTry& tr = cur.tries.back();
            if (!tr.in_finally && tr.desc->finally_pc != kNoPc) {
                tr.in_finally = true;
                tr.pending = ActiveTry::Pending::Return;
                tr.pending_val = rv;
                cur.ret_ip = cur.proto->threaded.data() + tr.desc->finally_pc;
                cur.fast_ret = 0;
                return std::nullopt;
            }
            cur.tries.pop_back();
        }
        if (cf == entry_cf) return rv;
        const std::uint16_t ret_slot = cur.ret_slot;
        if (cur.proto->num_boxes != 0) cur.boxes.clear();
        --cf;
        sync_rec();
        JsVmFrame& caller = *cf;
        caller.regs[ret_slot] = rv;
        pr = caller.proto;
        fastmod = pr->const_fastmod.data();
        owned_str_mask = caller.owned_str_mask;
        if (owned_str_mask != 0ULL && ret_slot < 64) owned_str_mask &= ~(1ULL << ret_slot);
        pool->active_top = caller.base + pr->max_regs;
        pool->active_fp = cur_fp() + 1;
        return std::nullopt;
    }

    void try_jump(std::size_t target_pc, std::uint16_t max_unwind) {
        JsVmFrame& cur = *cf;
        for (std::uint16_t u = 0; u < max_unwind && !cur.tries.empty(); ++u) {
            ActiveTry& tr = cur.tries.back();
            if (!tr.in_finally && tr.desc->finally_pc != kNoPc) {
                tr.in_finally = true;
                tr.pending = ActiveTry::Pending::Jump;
                tr.pending_unwind = static_cast<std::uint16_t>(max_unwind - 1 - u);
                tr.pending_pc = target_pc;
                cur.ret_ip = cur.proto->threaded.data() + tr.desc->finally_pc;
                cur.fast_ret = 0;
                return;
            }
            cur.tries.pop_back();
        }
        cur.ret_ip = cur.proto->threaded.data() + target_pc;
        if (cur.tries.empty()) cur.fast_ret = (cf != entry_cf && cur.proto->num_boxes == 0) ? 1u : 0u;
    }

    bool handle_error(const JsError& err) {
        if (err.uncatchable) return false;
        refresh_stack_ptrs();
        while (true) {
            JsVmFrame& cur = *cf;
            while (!cur.tries.empty()) {
                ActiveTry& tr = cur.tries.back();
                if (!tr.in_catch && !tr.in_finally && tr.desc->catch_pc != kNoPc) {
                    tr.in_catch = true;
                    if (tr.desc->catch_slot != kNoSlot) {
                        JsObj* eobj = arena->new_obj(1);
                        eobj->set("message", JsVal{arena->new_string(err.what())});
                        if (tr.desc->catch_boxed) {
                            cur.boxes[tr.desc->catch_slot] = arena->new_box(JsVal{eobj});
                        } else {
                            cur.regs[tr.desc->catch_slot].set_obj(eobj);
                        }
                    }
                    cur.ret_ip = cur.proto->threaded.data() + tr.desc->catch_pc;
                    cur.fast_ret = 0;
                    pr = cur.proto;
                    fastmod = pr->const_fastmod.data();
                    owned_str_mask = 0;
                    return true;
                }
                if (!tr.in_finally && tr.desc->finally_pc != kNoPc) {
                    tr.in_finally = true;
                    tr.pending = ActiveTry::Pending::Throw;
                    tr.pending_err = err.what();
                    cur.ret_ip = cur.proto->threaded.data() + tr.desc->finally_pc;
                    cur.fast_ret = 0;
                    pr = cur.proto;
                    fastmod = pr->const_fastmod.data();
                    owned_str_mask = 0;
                    return true;
                }
                cur.tries.pop_back();
            }
            if (cf == entry_cf) return false;
            if (!cur.boxes.empty()) cur.boxes.clear();
            --cf;
            sync_rec();
            pr = cf->proto;
            fastmod = pr->const_fastmod.data();
            owned_str_mask = 0;
            pool->active_top = cf->base + pr->max_regs;
            pool->active_fp = cur_fp() + 1;
        }
    }
};

#if defined(__clang__) && __has_cpp_attribute(clang::musttail)
#define JS_MUSTTAIL [[clang::musttail]]
#else
#define JS_MUSTTAIL
#endif

#define JS_DISPATCH_ARGS \
    const JsThreadedInstr* ip, JsVal* regs, const JsVal* consts, std::ptrdiff_t steps_rem, std::uint64_t ins_raw, JsVmState* st

#define JS_NEXT()                                                                    \
    do {                                                                             \
        const JsThreadedInstr next_ = *ip;                                           \
        JS_MUSTTAIL return next_.fn(ip + 1, regs, consts, steps_rem, next_.raw, st); \
    } while (0)

[[gnu::always_inline]] inline void js_clear_owned(JsVmState* st, std::uint16_t r) noexcept {
    if (st->owned_str_mask != 0ULL) [[unlikely]] {
        if (r < 64) st->owned_str_mask &= ~(1ULL << r);
    }
}

[[gnu::always_inline]] inline void js_clear_owned_range(JsVmState* st, std::uint16_t start, std::uint16_t count) noexcept {
    if (st->owned_str_mask != 0ULL) [[unlikely]] {
        for (std::uint16_t k = 0; k < count; ++k) {
            const std::uint16_t r = static_cast<std::uint16_t>(start + k);
            if (r >= 64) break;
            st->owned_str_mask &= ~(1ULL << r);
        }
    }
}

[[gnu::always_inline]] inline void js_set_owned(JsVmState* st, std::uint16_t r) noexcept {
    if (r < 64) st->owned_str_mask |= (1ULL << r);
}

[[gnu::noinline, gnu::cold]] void js_throw_error(JsVmState* st, std::ptrdiff_t steps_rem, const char* msg, bool uncatchable = false) {
    st->sync_steps(steps_rem);
    throw JsError(msg, uncatchable);
}

[[gnu::noinline, gnu::cold]] std::ptrdiff_t js_slow_step_check(JsVmState* st, std::ptrdiff_t steps_rem) {
    st->sync_steps(steps_rem);
    if (st->lim->statements > MaxStatements) [[unlikely]] throw JsError("Statement budget exceeded", true);
    if (fast_monotonic_ticks() > st->lim->deadline_ticks) [[unlikely]] throw JsError("Execution timeout", true);
    return st->reload_steps();
}

[[gnu::noinline, gnu::cold]] static void JS_PRESERVE_NONE op_StepCheck_slow(JS_DISPATCH_ARGS) {
    (void)ins_raw;
    steps_rem = js_slow_step_check(st, steps_rem);
    JS_NEXT();
}

[[gnu::noinline]] void js_append_val_to_str(std::string& dst, const JsVal& v) {
    if (v.is_str()) {
        dst.append(v.as_str_unchecked());
    } else if (v.is_int()) {
        char buf[16];
        auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), v.as_int_unchecked());
        (void)ec;
        dst.append(buf, static_cast<std::size_t>(p - buf));
    } else if (v.is_double()) {
        const double d = v.as_double_unchecked();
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
}

[[gnu::noinline, gnu::cold]] static void JS_PRESERVE_NONE op_GetGlobal_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->sync_steps(steps_rem);
    throw JsError("ReferenceError: " + st->pr->names[ins.b & 0x7FFFu]);
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_Add_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal r = (ins.op == Op::AddImm)
        ? JsVal::from_int(static_cast<std::int16_t>(ins.c))
        : ((ins.op == Op::AddK) ? consts[ins.c] : regs[ins.c]);
    if (l.is_str() || r.is_str()) {
        if (l.is_str() && ins.a == ins.b && ins.a < 64 &&
            ((st->owned_str_mask >> ins.a) & 1ULL) != 0ULL) [[likely]] {
            auto* dst = const_cast<std::string*>(l.as_str_ptr_unchecked());
            const std::size_t before = dst->size();
            if (ins.op == Op::Add && ins.c == ins.a) {
                dst->reserve(before * 2);
                dst->append(dst->data(), before);
            } else {
                js_append_val_to_str(*dst, r);
            }
            st->lim->approx_bytes += (dst->size() - before);
            if (st->lim->approx_bytes > MaxMemoryBytes) [[unlikely]] {
                js_throw_error(st, steps_rem, "Memory budget exceeded", true);
            }
        } else {
            {
                std::string cat;
                if (l.is_str() && r.is_str()) {
                    const auto& ls = l.as_str_unchecked();
                    const auto& rs = r.as_str_unchecked();
                    cat.reserve(ls.size() + rs.size());
                    cat.append(ls);
                    cat.append(rs);
                } else {
                    js_append_val_to_str(cat, l);
                    js_append_val_to_str(cat, r);
                }
                st->lim->approx_bytes += cat.size();
                if (st->lim->approx_bytes > MaxMemoryBytes) [[unlikely]] {
                    js_throw_error(st, steps_rem, "Memory budget exceeded", true);
                }
                regs[ins.a].set_str(st->arena->new_string(std::move(cat)));
            }
            js_set_owned(st, ins.a);
        }
        JS_NEXT();
    }
    js_clear_owned(st, ins.a);
    regs[ins.a].set_num((l.is_num() ? l.as_num_unchecked() : 0.0) +
                        (r.is_num() ? r.as_num_unchecked() : 0.0));
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_Mod_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const double ld = regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0;
    const double rd = (ins.op == Op::ModK)
        ? consts[ins.c].as_num_unchecked()
        : (regs[ins.c].is_num() ? regs[ins.c].as_num_unchecked() : 0.0);
    regs[ins.a].set_num(js_fmod(ld, rd));
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_Eq_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (ins.op == Op::EqK) regs[ins.a].set_bool(js_strict_eq(regs[ins.b], consts[ins.c]));
    else if (ins.op == Op::Neq) regs[ins.a].set_bool(!js_strict_eq(regs[ins.b], regs[ins.c]));
    else regs[ins.a].set_bool(js_strict_eq(regs[ins.b], regs[ins.c]));
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_JmpNeqK_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (!js_strict_eq(regs[ins.a], consts[ins.b])) ip += static_cast<std::int16_t>(ins.c);
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_JmpModNeq0_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const double ld = regs[ins.a].is_num() ? regs[ins.a].as_num_unchecked() : 0.0;
    const JsFastModK fm = st->fastmod[ins.b];
    bool eq0;
    if (fm.d != 0 && ld >= 0.0 && ld < 2147483648.0) [[likely]] {
        const auto li = static_cast<std::uint32_t>(ld);
        if (static_cast<double>(li) == ld) [[likely]] eq0 = (fm.c * static_cast<std::uint64_t>(li)) < fm.c;
        else eq0 = (js_fmod(ld, consts[ins.b].as_num_unchecked()) == 0.0);
    } else {
        eq0 = (js_fmod(ld, consts[ins.b].as_num_unchecked()) == 0.0);
    }
    if (!eq0) ip += static_cast<std::int16_t>(ins.c);
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_ForIncLeK_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const double cur = (regs[ins.a].is_num() ? regs[ins.a].as_num_unchecked() : 0.0) + 1.0;
    regs[ins.a].set_num(cur);
    const double lim_v = (ins.op == Op::ForIncLeImm)
        ? static_cast<double>(static_cast<std::int16_t>(ins.b))
        : consts[ins.b].as_num_unchecked();
    if (ins.flags ? (cur < lim_v) : (cur <= lim_v)) [[likely]] {
        const std::int16_t off = static_cast<std::int16_t>(ins.c);
        ip += off;
        steps_rem -= (static_cast<std::ptrdiff_t>(-off) + 1);
        if (steps_rem <= 0) [[unlikely]] {
            JS_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
        }
    }
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_JmpRegExpTestFalse_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    JsVmFrame* cf = st->cf;
    const JsVal recv = regs[ins.a];
    JsVal arg = regs[ins.b];
    if ((ins.flags & 1u) != 0u) {
        if (arg.is_str()) [[likely]] {
            const std::string& s = arg.as_str_unchecked();
            std::size_t a = 0, b = s.size();
            while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
            while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
            if (a != 0 || b != s.size()) {
                arg.set_str(st->arena->new_string(std::string_view(s.data() + a, b - a)));
            }
        } else if (arg.is_obj()) {
            JsVal trim_fn = arg.as_obj_unchecked()->get("trim");
            if (!trim_fn.is_fn()) js_throw_error(st, steps_rem, "Value is not callable");
            cf->ret_ip = ip;
            st->sync_steps(steps_rem);
            arg = invoke_fn(trim_fn.as_fn_unchecked(), {}, *st->lim);
            steps_rem = st->reload_steps();
            st->refresh_stack_ptrs();
            regs = cf->regs;
        } else {
            js_throw_error(st, steps_rem, "Cannot read property 'trim' of primitive/undefined");
        }
    }
    bool truthy = false;
    if (recv.is_obj()) [[likely]] {
        const auto& obj = *recv.as_obj_unchecked();
        if (obj.regex_ptr) [[likely]] {
            const auto& re = *obj.regex_ptr;
            if (arg.is_str()) [[likely]] {
                const auto& s = arg.as_str_unchecked();
                if (s.size() > 16384) js_throw_error(st, steps_rem, "RegExp input too long");
                st->lim->approx_bytes += s.size();
                if (st->lim->approx_bytes > MaxMemoryBytes) js_throw_error(st, steps_rem, "Memory budget exceeded", true);
                if (!re.use_fast_alts) { cf->ret_ip = ip; st->sync_steps(steps_rem); }
                truthy = re.test(s, st->lim);
                if (!re.use_fast_alts) steps_rem = st->reload_steps();
            } else {
                std::string s = arg.to_str();
                if (s.size() > 16384) js_throw_error(st, steps_rem, "RegExp input too long");
                st->lim->approx_bytes += s.size();
                if (st->lim->approx_bytes > MaxMemoryBytes) js_throw_error(st, steps_rem, "Memory budget exceeded", true);
                if (!re.use_fast_alts) { cf->ret_ip = ip; st->sync_steps(steps_rem); }
                truthy = re.test(s, st->lim);
                if (!re.use_fast_alts) steps_rem = st->reload_steps();
            }
        } else {
            JsVal test_fn = obj.get("test");
            if (!test_fn.is_fn()) js_throw_error(st, steps_rem, "Value is not callable");
            cf->ret_ip = ip;
            st->sync_steps(steps_rem);
            std::array<JsVal, 1> targs{arg};
            JsVal res = invoke_fn(test_fn.as_fn_unchecked(), targs, *st->lim);
            steps_rem = st->reload_steps();
            st->refresh_stack_ptrs();
            regs = cf->regs;
            truthy = res.truthy();
        }
    } else {
        js_throw_error(st, steps_rem, "Cannot read property 'test' of primitive/undefined");
    }
    if (!truthy) ip += static_cast<std::int16_t>(ins.c);
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_RetArithImm_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.a];
    const std::int32_t imm = static_cast<std::int16_t>(ins.b);
    JsVal rv{};
    if (ins.op == Op::RetAddImm) {
        if (l.is_str()) {
            std::string cat;
            cat.reserve(l.as_str_unchecked().size() + 12);
            cat.append(l.as_str_unchecked());
            js_append_val_to_str(cat, JsVal::from_int(imm));
            st->lim->approx_bytes += cat.size();
            if (st->lim->approx_bytes > MaxMemoryBytes) js_throw_error(st, steps_rem, "Memory budget exceeded", true);
            rv.set_str(st->arena->new_string(std::move(cat)));
        } else {
            rv.set_num((l.is_num() ? l.as_num_unchecked() : 0.0) + static_cast<double>(imm));
        }
    } else {
        rv.set_num((l.is_num() ? l.as_num_unchecked() : 0.0) * static_cast<double>(imm));
    }
    st->owned_str_mask = 0;
    JsVmFrame* cf = st->cf;
    if (!cf->tries.empty()) {
        st->sync_steps(steps_rem);
        if (auto done = st->try_return(rv)) {
            st->ret_val = *done;
            return;
        }
        steps_rem = st->reload_steps();
        cf = st->cf;
        st->pr = cf->proto;
        st->fastmod = st->pr->const_fastmod.data();
        ip = cf->ret_ip;
        consts = cf->consts;
        regs = cf->regs;
        JS_NEXT();
    }
    if (cf == st->entry_cf) {
        st->sync_steps(steps_rem);
        st->ret_val = rv;
        return;
    }
    const std::uint16_t ret_slot = cf->ret_slot;
    if (st->pr->num_boxes != 0) cf->boxes.clear();
    JsVmFrame* caller = cf - 1;
    JsVal* cregs = caller->regs;
    cregs[ret_slot] = rv;
    st->cf = caller;
    st->pr = caller->proto;
    st->fastmod = st->pr->const_fastmod.data();
    st->owned_str_mask = caller->owned_str_mask;
    js_clear_owned(st, ret_slot);
    ip = caller->ret_ip;
    consts = caller->consts;
    regs = cregs;
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_Call_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned_range(st, ins.a, static_cast<std::uint16_t>(ins.b + 1));
    const JsVal callee = regs[ins.a];
    if (!callee.is_fn()) [[unlikely]] js_throw_error(st, steps_rem, "Value is not callable");
    const JsFn* fn = callee.as_fn_unchecked();
    JsVmFrame* cf = st->cf;
    if (fn->native_ptr || fn->native_closure) {
        {
            cf->ret_ip = ip;
            st->sync_steps(steps_rem);
            JsVal r;
            if (ins.b <= 4) {
                std::array<JsVal, 4> sargs;
                for (std::uint16_t i = 0; i < ins.b; ++i) sargs[i] = regs[ins.a + 1 + i];
                r = fn->native_ptr
                    ? fn->native_ptr(*st->lim, std::span<const JsVal>(sargs.data(), ins.b))
                    : fn->native_closure(*st->lim, std::span<const JsVal>(sargs.data(), ins.b));
            } else {
                std::vector<JsVal> vargs(regs + ins.a + 1, regs + ins.a + 1 + ins.b);
                r = fn->native_ptr ? fn->native_ptr(*st->lim, vargs) : fn->native_closure(*st->lim, vargs);
            }
            steps_rem = st->reload_steps();
            st->refresh_stack_ptrs();
            regs = cf->regs;
            regs[ins.a] = r;
        }
        JS_NEXT();
    }
    JsVmFrame* nf = cf + 1;
    if (nf >= st->frames_limit) [[unlikely]] js_throw_error(st, steps_rem, "Recursion depth exceeded", true);
    steps_rem -= 4;
    if (steps_rem <= 0) [[unlikely]] steps_rem = js_slow_step_check(st, steps_rem);
    const JsProto* cpr = fn->proto;
    cf->ret_ip = ip;
    cf->owned_str_mask = st->owned_str_mask;
    const std::size_t new_base = cf->base + ins.a + 1;
    const std::size_t new_fp = static_cast<std::size_t>(nf - st->frames_base);
    st->init_frame(new_fp, fn, new_base, ins.b, ins.a, nullptr);
    st->cf = nf;
    st->pr = cpr;
    st->fastmod = cpr->const_fastmod.data();
    st->owned_str_mask = 0;
    ip = cpr->threaded.data();
    consts = nf->consts;
    regs = nf->regs;
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_Call1_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    js_clear_owned(st, ins.b);
    js_clear_owned(st, ins.c);
    const JsVal callee = regs[ins.b];
    const JsVal arg0 = regs[ins.c];
    if (!callee.is_fn()) [[unlikely]] js_throw_error(st, steps_rem, "Value is not callable");
    const JsFn* fn = callee.as_fn_unchecked();
    JsVmFrame* cf = st->cf;
    if (fn->native_ptr || fn->native_closure) {
        {
            cf->ret_ip = ip;
            st->sync_steps(steps_rem);
            std::array<JsVal, 1> sargs{arg0};
            JsVal r = fn->native_ptr ? fn->native_ptr(*st->lim, sargs) : fn->native_closure(*st->lim, sargs);
            steps_rem = st->reload_steps();
            st->refresh_stack_ptrs();
            regs = cf->regs;
            regs[ins.a] = r;
        }
        JS_NEXT();
    }
    JsVmFrame* nf = cf + 1;
    if (nf >= st->frames_limit) [[unlikely]] js_throw_error(st, steps_rem, "Recursion depth exceeded", true);
    steps_rem -= 4;
    if (steps_rem <= 0) [[unlikely]] steps_rem = js_slow_step_check(st, steps_rem);
    const JsProto* cpr = fn->proto;
    cf->ret_ip = ip;
    cf->owned_str_mask = st->owned_str_mask;
    const std::size_t new_base = cf->base + st->pr->max_regs;
    const std::size_t new_fp = static_cast<std::size_t>(nf - st->frames_base);
    st->init_frame(new_fp, fn, new_base, 1, ins.a, &arg0);
    st->cf = nf;
    st->pr = cpr;
    st->fastmod = cpr->const_fastmod.data();
    st->owned_str_mask = 0;
    ip = cpr->threaded.data();
    consts = nf->consts;
    regs = nf->regs;
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_CallMethod0_trim_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal recv = regs[ins.b];
    const std::string& s = recv.as_str_unchecked();
    std::size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    if (a == 0 && b == s.size()) {
        regs[ins.a] = recv;
    } else {
        regs[ins.a].set_str(st->arena->new_string(std::string_view(s.data() + a, b - a)));
    }
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_CallMethod1_test_icase(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const FastRegExp* re = regs[ins.b].as_obj_unchecked()->regex_ptr;
    const std::string& s = regs[ins.c].as_str_unchecked();
    st->lim->approx_bytes += s.size();
    bool matched = false;
    const std::string_view input(s);
    for (const auto& b : re->branches) {
        if (b.anchor_start && b.anchor_end) {
            if (ascii_ci_equals(input, b.needle)) { matched = true; break; }
        } else if (b.anchor_start) {
            if (input.size() >= b.needle.size() && ascii_ci_equals(input.substr(0, b.needle.size()), b.needle)) { matched = true; break; }
        } else if (b.anchor_end) {
            if (input.size() >= b.needle.size() && ascii_ci_equals(input.substr(input.size() - b.needle.size()), b.needle)) { matched = true; break; }
        } else {
            if (FastRegExp::ascii_ci_contains_branch(input, b)) { matched = true; break; }
        }
    }
    regs[ins.a].set_bool(matched);
    JS_NEXT();
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_CallMethod_dispatch_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const bool opt = (ins.flags & 0x80u) != 0;
    const auto mid = static_cast<MethodId>(ins.flags & 0x7Fu);
    std::uint16_t dst_slot = ins.a;
    JsVal recv;
    std::string_view prop;
    JsVal arg0_copy{};
    const JsVal* args_ptr = nullptr;
    std::uint16_t nargs = 0;
    std::size_t new_frame_base = 0;
    if (ins.op == Op::CallMethod0) {
        js_clear_owned(st, ins.a);
        js_clear_owned(st, ins.b);
        recv = regs[ins.b];
        prop = st->pr->names[ins.c];
        args_ptr = nullptr;
        nargs = 0;
        new_frame_base = st->cf->base + st->pr->max_regs;
    } else if (ins.op == Op::CallMethod1) {
        js_clear_owned(st, ins.a);
        js_clear_owned(st, ins.b);
        js_clear_owned(st, ins.c);
        recv = regs[ins.b];
        prop = method_id_name(mid);
        arg0_copy = regs[ins.c];
        args_ptr = &arg0_copy;
        nargs = 1;
        new_frame_base = st->cf->base + st->pr->max_regs;
    } else {
        js_clear_owned_range(st, ins.a, static_cast<std::uint16_t>(ins.c + 1));
        recv = regs[ins.a];
        prop = st->pr->names[ins.b];
        args_ptr = regs + ins.a + 1;
        nargs = ins.c;
        new_frame_base = st->cf->base + ins.a + 1;
    }
    JsVmFrame* cf = st->cf;
    if (opt && recv.is_nullish()) {
        js_throw_error(st, steps_rem, "Value is not callable");
    }
    if (recv.is_str()) {
        if (mid == MethodId::Trim) {
            const std::string& s = recv.as_str_unchecked();
            std::size_t a = 0, b = s.size();
            while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
            while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
            regs[dst_slot] = (a == 0 && b == s.size())
                ? recv
                : JsVal{st->arena->new_string(std::string_view(s.data() + a, b - a))};
            JS_NEXT();
        }
        if (mid == MethodId::Length) js_throw_error(st, steps_rem, "Value is not callable");
        {
            cf->ret_ip = ip;
            st->sync_steps(steps_rem);
            const std::string& s = recv.as_str_unchecked();
            JsVal r;
            if (nargs <= 4) {
                std::array<JsVal, 4> sargs;
                for (std::uint16_t i = 0; i < nargs; ++i) sargs[i] = args_ptr[i];
                r = call_string_method_id(s, mid, prop, std::span<const JsVal>(sargs.data(), nargs), *st->lim);
            } else {
                std::vector<JsVal> vargs(args_ptr, args_ptr + nargs);
                r = call_string_method_id(s, mid, prop, vargs, *st->lim);
            }
            steps_rem = st->reload_steps();
            st->refresh_stack_ptrs();
            regs = cf->regs;
            regs[dst_slot] = r;
        }
        JS_NEXT();
    }
    if (recv.is_arr()) {
        if (mid == MethodId::Length) js_throw_error(st, steps_rem, "Value is not callable");
        {
            cf->ret_ip = ip;
            st->sync_steps(steps_rem);
            JsArr* arr = recv.as_arr_unchecked();
            JsVal r;
            if (nargs <= 4) {
                std::array<JsVal, 4> sargs;
                for (std::uint16_t i = 0; i < nargs; ++i) sargs[i] = args_ptr[i];
                r = call_array_method_id(arr, mid, prop, std::span<const JsVal>(sargs.data(), nargs), *st->lim);
            } else {
                std::vector<JsVal> vargs(args_ptr, args_ptr + nargs);
                r = call_array_method_id(arr, mid, prop, vargs, *st->lim);
            }
            steps_rem = st->reload_steps();
            st->refresh_stack_ptrs();
            regs = cf->regs;
            regs[dst_slot] = r;
        }
        JS_NEXT();
    }
    if (recv.is_obj()) [[likely]] {
        const auto& obj = *recv.as_obj_unchecked();
        if (mid == MethodId::Test && obj.regex_ptr) [[likely]] {
            const auto& re = *obj.regex_ptr;
            if (nargs == 0) {
                if (!re.use_fast_alts) { cf->ret_ip = ip; st->sync_steps(steps_rem); }
                const bool matched = re.test({}, st->lim);
                if (!re.use_fast_alts) steps_rem = st->reload_steps();
                regs[dst_slot].set_bool(matched);
            } else if (args_ptr[0].is_str()) [[likely]] {
                const auto& s = args_ptr[0].as_str_unchecked();
                if (s.size() > 16384) js_throw_error(st, steps_rem, "RegExp input too long");
                st->lim->approx_bytes += s.size();
                if (st->lim->approx_bytes > MaxMemoryBytes) js_throw_error(st, steps_rem, "Memory budget exceeded", true);
                if (!re.use_fast_alts) { cf->ret_ip = ip; st->sync_steps(steps_rem); }
                const bool matched = re.test(s, st->lim);
                if (!re.use_fast_alts) steps_rem = st->reload_steps();
                regs[dst_slot].set_bool(matched);
            } else {
                bool matched = false;
                {
                    std::string s = args_ptr[0].to_str();
                    if (s.size() > 16384) js_throw_error(st, steps_rem, "RegExp input too long");
                    st->lim->approx_bytes += s.size();
                    if (st->lim->approx_bytes > MaxMemoryBytes) js_throw_error(st, steps_rem, "Memory budget exceeded", true);
                    if (!re.use_fast_alts) { cf->ret_ip = ip; st->sync_steps(steps_rem); }
                    matched = re.test(s, st->lim);
                    if (!re.use_fast_alts) steps_rem = st->reload_steps();
                }
                regs[dst_slot].set_bool(matched);
            }
            JS_NEXT();
        }
        JsVal callee = obj.get(prop);
        if (!callee.is_fn()) js_throw_error(st, steps_rem, "Value is not callable");
        const JsFn* fn = callee.as_fn_unchecked();
        if (fn->native_ptr || fn->native_closure) {
            {
                cf->ret_ip = ip;
                st->sync_steps(steps_rem);
                JsVal r;
                if (nargs <= 4) {
                    std::array<JsVal, 4> sargs;
                    for (std::uint16_t i = 0; i < nargs; ++i) sargs[i] = args_ptr[i];
                    r = fn->native_ptr
                        ? fn->native_ptr(*st->lim, std::span<const JsVal>(sargs.data(), nargs))
                        : fn->native_closure(*st->lim, std::span<const JsVal>(sargs.data(), nargs));
                } else {
                    std::vector<JsVal> vargs(args_ptr, args_ptr + nargs);
                    r = fn->native_ptr ? fn->native_ptr(*st->lim, vargs) : fn->native_closure(*st->lim, vargs);
                }
                steps_rem = st->reload_steps();
                st->refresh_stack_ptrs();
                regs = cf->regs;
                regs[dst_slot] = r;
            }
            JS_NEXT();
        }
        JsVmFrame* nf = cf + 1;
        if (nf >= st->frames_limit) js_throw_error(st, steps_rem, "Recursion depth exceeded", true);
        steps_rem -= 4;
        if (steps_rem <= 0) steps_rem = js_slow_step_check(st, steps_rem);
        const JsProto* cpr = fn->proto;
        cf->ret_ip = ip;
        cf->owned_str_mask = st->owned_str_mask;
        const std::size_t new_fp = static_cast<std::size_t>(nf - st->frames_base);
        const JsVal* ext = (ins.op != Op::CallMethod) ? args_ptr : nullptr;
        st->init_frame(new_fp, fn, new_frame_base, nargs, dst_slot, ext);
        st->cf = nf;
        st->pr = cpr;
        st->fastmod = cpr->const_fastmod.data();
        st->owned_str_mask = 0;
        ip = cpr->threaded.data();
        consts = nf->consts;
        regs = nf->regs;
        JS_NEXT();
    }
    st->sync_steps(steps_rem);
    throw JsError("Cannot read property '" + std::string(prop) + "' of primitive/undefined");
}

[[gnu::noinline]] static void JS_PRESERVE_NONE op_Return_slow(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->owned_str_mask = 0;
    const JsVal rv = (ins.b != 0) ? regs[ins.a] : JsVal{};
    JsVmFrame* cf = st->cf;
    if (!cf->tries.empty()) {
        st->sync_steps(steps_rem);
        if (auto done = st->try_return(rv)) {
            st->ret_val = *done;
            return;
        }
        steps_rem = st->reload_steps();
        cf = st->cf;
        st->pr = cf->proto;
        st->fastmod = st->pr->const_fastmod.data();
        ip = cf->ret_ip;
        consts = cf->consts;
        regs = cf->regs;
        JS_NEXT();
    }
    if (cf == st->entry_cf) {
        st->sync_steps(steps_rem);
        st->ret_val = rv;
        return;
    }
    const std::uint16_t ret_slot = cf->ret_slot;
    if (st->pr->num_boxes != 0) cf->boxes.clear();
    JsVmFrame* caller = cf - 1;
    JsVal* cregs = caller->regs;
    cregs[ret_slot] = rv;
    st->cf = caller;
    st->pr = caller->proto;
    st->fastmod = st->pr->const_fastmod.data();
    st->owned_str_mask = caller->owned_str_mask;
    js_clear_owned(st, ret_slot);
    ip = caller->ret_ip;
    consts = caller->consts;
    regs = cregs;
    JS_NEXT();
}

// --- 70 Register-Pinned Zero-Frame Tail-Call Opcode Handlers ---
static void JS_PRESERVE_NONE op_LoadUndef(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    regs[ins.a].set_undef();
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_LoadNull(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    regs[ins.a].set_null();
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_LoadBool(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    regs[ins.a].set_bool(ins.b != 0);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_LoadK(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    regs[ins.a] = consts[ins.b];
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_LoadRegExp(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    JsObj* re_obj = st->arena->new_obj();
    re_obj->regex_ptr = st->pr->const_regexes[ins.b].get();
    regs[ins.a].set_obj(re_obj);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Move(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (ins.a != ins.b) {
        if (st->owned_str_mask != 0ULL) [[unlikely]] {
            if (ins.a < 64) st->owned_str_mask &= ~(1ULL << ins.a);
            if (ins.b < 64) st->owned_str_mask &= ~(1ULL << ins.b);
        }
        regs[ins.a] = regs[ins.b];
    }
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_GetGlobal(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if ((ins.b & kGlobalMissingFlag) != 0) [[unlikely]] {
        JS_MUSTTAIL return op_GetGlobal_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    js_clear_owned(st, ins.a);
    const JsVal* sv = st->stdlib_vals;
    if (!sv) [[unlikely]] {
        sv = js_stdlib().slot_vals.data();
        st->stdlib_vals = sv;
    }
    regs[ins.a] = sv[ins.b];
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_TypeofGlobal(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    regs[ins.a].set_str(kJsTypeofGlobalStr[ins.b]);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_ThrowConst(JS_DISPATCH_ARGS) {
    (void)ip; (void)regs; (void)consts; (void)ins_raw;
    js_throw_error(st, steps_rem, "TypeError: Assignment to constant variable");
}
static void JS_PRESERVE_NONE op_ThrowRef(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->sync_steps(steps_rem);
    throw JsError("ReferenceError in strict mode: " + st->pr->names[ins.a]);
}
static void JS_PRESERVE_NONE op_NewBox(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (ins.b != kNoSlot) js_clear_owned(st, ins.b);
    st->cf->boxes[ins.a] = st->arena->new_box(ins.b == kNoSlot ? JsVal{} : regs[ins.b]);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_LoadBox(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    regs[ins.a] = *st->cf->boxes[ins.b];
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_StoreBox(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.b);
    *st->cf->boxes[ins.a] = regs[ins.b];
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_GetUpval(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    regs[ins.a] = *st->cf->fn->upvals[ins.b];
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_SetUpval(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.b);
    *st->cf->fn->upvals[ins.a] = regs[ins.b];
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_NewObj(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    JsObj* o = st->arena->new_obj(ins.b);
    st->lim->approx_bytes += static_cast<std::size_t>(ins.b) * 32;
    if (st->lim->approx_bytes > MaxMemoryBytes) [[unlikely]] {
        js_throw_error(st, steps_rem, "Memory budget exceeded", true);
    }
    regs[ins.a].set_obj(o);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_NewArr(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    JsArr* a = st->arena->new_arr(ins.b);
    st->lim->approx_bytes += static_cast<std::size_t>(ins.b) * 16;
    if (st->lim->approx_bytes > MaxMemoryBytes) [[unlikely]] {
        js_throw_error(st, steps_rem, "Memory budget exceeded", true);
    }
    regs[ins.a].set_arr(a);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_ArrPushReg(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.b);
    regs[ins.a].as_arr_unchecked()->items.push_back(regs[ins.b]);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_GetProp(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    const JsVal recv = regs[ins.b];
    if (recv.is_obj()) [[likely]] {
        regs[ins.a] = recv.as_obj_unchecked()->get(st->pr->names[ins.c]);
    } else if (recv.is_arr()) {
        if (st->pr->names[ins.c] == "length") [[likely]] {
            regs[ins.a].set_int(static_cast<std::int32_t>(recv.as_arr_unchecked()->items.size()));
        } else {
            regs[ins.a] = eval_member_or_method(recv, st->pr->names[ins.c]);
        }
    } else if (recv.is_str()) {
        if (st->pr->names[ins.c] == "length") [[likely]] {
            regs[ins.a].set_int(static_cast<std::int32_t>(utf16_length(recv.as_str_unchecked())));
        } else {
            regs[ins.a] = eval_member_or_method(recv, st->pr->names[ins.c]);
        }
    } else if (ins.flags != 0 && recv.is_nullish()) {
        regs[ins.a].set_undef();
    } else {
        st->sync_steps(steps_rem);
        regs[ins.a] = eval_member_or_method(recv, st->pr->names[ins.c]);
    }
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_SetProp(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.c);
    const JsVal recv = regs[ins.a];
    if (!recv.is_obj()) [[unlikely]] js_throw_error(st, steps_rem, "Cannot set property on non-object");
    JsObj* o = recv.as_obj_unchecked();
    if (o->frozen) [[unlikely]] js_throw_error(st, steps_rem, "Cannot modify frozen object");
    o->set(st->pr->names[ins.b], regs[ins.c]);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_GetIdx(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    const JsVal recv = regs[ins.b];
    const JsVal idx = regs[ins.c];
    if (recv.is_arr()) [[likely]] {
        const auto& items = recv.as_arr_unchecked()->items;
        if (idx.is_int()) [[likely]] {
            const auto i = static_cast<std::uint32_t>(idx.as_int_unchecked());
            if (i < items.size()) [[likely]] {
                regs[ins.a] = items[i];
                JS_NEXT();
            }
            regs[ins.a].set_undef();
            JS_NEXT();
        }
        if (idx.is_double()) {
            const double d = idx.as_double_unchecked();
            if (d >= 0.0 && d < static_cast<double>(items.size())) {
                const auto i = static_cast<std::size_t>(d);
                if (static_cast<double>(i) == d) { regs[ins.a] = items[i]; JS_NEXT(); }
            }
        }
        regs[ins.a].set_undef();
        JS_NEXT();
    }
    if (recv.is_obj()) {
        regs[ins.a] = idx.is_str()
            ? recv.as_obj_unchecked()->get(idx.as_str_unchecked())
            : recv.as_obj_unchecked()->get(idx.to_str());
    } else {
        regs[ins.a].set_undef();
    }
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Add(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal r = regs[ins.c];
    if (JsVal::both_int(l, r)) [[likely]] {
        js_clear_owned(st, ins.a);
        std::int32_t res;
        if (!__builtin_add_overflow(l.as_int_unchecked(), r.as_int_unchecked(), &res)) [[likely]] {
            regs[ins.a].set_int(res);
            JS_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(l.as_int_unchecked()) + static_cast<double>(r.as_int_unchecked()));
        JS_NEXT();
    }
    if (l.is_num() && r.is_num()) [[likely]] {
        js_clear_owned(st, ins.a);
        regs[ins.a].set_num(l.as_num_unchecked() + r.as_num_unchecked());
        JS_NEXT();
    }
    JS_MUSTTAIL return op_Add_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_Sub(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal r = regs[ins.c];
    if (JsVal::both_int(l, r)) [[likely]] {
        std::int32_t res;
        if (!__builtin_sub_overflow(l.as_int_unchecked(), r.as_int_unchecked(), &res)) [[likely]] {
            regs[ins.a].set_int(res);
            JS_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(l.as_int_unchecked()) - static_cast<double>(r.as_int_unchecked()));
        JS_NEXT();
    }
    regs[ins.a].set_num((l.is_num() ? l.as_num_unchecked() : 0.0) -
                        (r.is_num() ? r.as_num_unchecked() : 0.0));
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Mul(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal r = regs[ins.c];
    if (JsVal::both_int(l, r)) [[likely]] {
        std::int32_t res;
        if (!__builtin_mul_overflow(l.as_int_unchecked(), r.as_int_unchecked(), &res)) [[likely]] {
            regs[ins.a].set_int(res);
            JS_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(l.as_int_unchecked()) * static_cast<double>(r.as_int_unchecked()));
        JS_NEXT();
    }
    regs[ins.a].set_num((l.is_num() ? l.as_num_unchecked() : 0.0) *
                        (r.is_num() ? r.as_num_unchecked() : 0.0));
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Div(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    regs[ins.a].set_num((regs[ins.b].is_num() ? regs[ins.b].as_num_unchecked() : 0.0) /
                        (regs[ins.c].is_num() ? regs[ins.c].as_num_unchecked() : 0.0));
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Mod(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal r = regs[ins.c];
    if (JsVal::both_int(l, r)) [[likely]] {
        const std::int32_t li = l.as_int_unchecked();
        const std::int32_t ri = r.as_int_unchecked();
        if (li >= 0 && ri > 0) [[likely]] {
            regs[ins.a].set_int(li % ri);
            JS_NEXT();
        }
    }
    JS_MUSTTAIL return op_Mod_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_AddK(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal k = consts[ins.c];
    if (JsVal::both_int(l, k)) [[likely]] {
        js_clear_owned(st, ins.a);
        std::int32_t res;
        if (!__builtin_add_overflow(l.as_int_unchecked(), k.as_int_unchecked(), &res)) [[likely]] {
            regs[ins.a].set_int(res);
            JS_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(l.as_int_unchecked()) + static_cast<double>(k.as_int_unchecked()));
        JS_NEXT();
    }
    if (l.is_num()) [[likely]] {
        js_clear_owned(st, ins.a);
        regs[ins.a].set_num(l.as_num_unchecked() + k.as_num_unchecked());
        JS_NEXT();
    }
    JS_MUSTTAIL return op_Add_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_SubK(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal k = consts[ins.c];
    if (JsVal::both_int(l, k)) [[likely]] {
        std::int32_t res;
        if (!__builtin_sub_overflow(l.as_int_unchecked(), k.as_int_unchecked(), &res)) [[likely]] {
            regs[ins.a].set_int(res);
            JS_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(l.as_int_unchecked()) - static_cast<double>(k.as_int_unchecked()));
        JS_NEXT();
    }
    regs[ins.a].set_num((l.is_num() ? l.as_num_unchecked() : 0.0) - k.as_num_unchecked());
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_MulK(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal k = consts[ins.c];
    if (JsVal::both_int(l, k)) [[likely]] {
        std::int32_t res;
        if (!__builtin_mul_overflow(l.as_int_unchecked(), k.as_int_unchecked(), &res)) [[likely]] {
            regs[ins.a].set_int(res);
            JS_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(l.as_int_unchecked()) * static_cast<double>(k.as_int_unchecked()));
        JS_NEXT();
    }
    regs[ins.a].set_num((l.is_num() ? l.as_num_unchecked() : 0.0) * k.as_num_unchecked());
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_ModK(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsFastModK fm = st->fastmod[ins.c];
    if (l.is_int() && fm.d != 0) [[likely]] {
        const std::int32_t li = l.as_int_unchecked();
        if (li >= 0) [[likely]] {
            __extension__ using u128 = unsigned __int128;
            const std::uint64_t lowbits = fm.c * static_cast<std::uint64_t>(static_cast<std::uint32_t>(li));
            const auto rem = static_cast<std::int32_t>((static_cast<u128>(lowbits) * fm.d) >> 64);
            regs[ins.a].set_int(rem);
            JS_NEXT();
        }
    }
    JS_MUSTTAIL return op_Mod_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_AddImm(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const std::int32_t imm = static_cast<std::int16_t>(ins.c);
    if (l.is_int()) [[likely]] {
        js_clear_owned(st, ins.a);
        std::int32_t res;
        if (!__builtin_add_overflow(l.as_int_unchecked(), imm, &res)) [[likely]] {
            regs[ins.a].set_int(res);
            JS_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(l.as_int_unchecked()) + static_cast<double>(imm));
        JS_NEXT();
    }
    if (l.is_num()) [[likely]] {
        js_clear_owned(st, ins.a);
        regs[ins.a].set_num(l.as_num_unchecked() + static_cast<double>(imm));
        JS_NEXT();
    }
    JS_MUSTTAIL return op_Add_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_SubImm(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const std::int32_t imm = static_cast<std::int16_t>(ins.c);
    if (l.is_int()) [[likely]] {
        std::int32_t res;
        if (!__builtin_sub_overflow(l.as_int_unchecked(), imm, &res)) [[likely]] {
            regs[ins.a].set_int(res);
            JS_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(l.as_int_unchecked()) - static_cast<double>(imm));
        JS_NEXT();
    }
    regs[ins.a].set_num((l.is_num() ? l.as_num_unchecked() : 0.0) - static_cast<double>(imm));
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_MulImm(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const std::int32_t imm = static_cast<std::int16_t>(ins.c);
    if (l.is_int()) [[likely]] {
        std::int32_t res;
        if (!__builtin_mul_overflow(l.as_int_unchecked(), imm, &res)) [[likely]] {
            regs[ins.a].set_int(res);
            JS_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(l.as_int_unchecked()) * static_cast<double>(imm));
        JS_NEXT();
    }
    regs[ins.a].set_num((l.is_num() ? l.as_num_unchecked() : 0.0) * static_cast<double>(imm));
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_IncLocal(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal cur = regs[ins.b];
    if (cur.is_int()) [[likely]] {
        const std::int32_t iv = cur.as_int_unchecked();
        std::int32_t nv;
        const bool ov = ins.flags ? __builtin_sub_overflow(iv, 1, &nv) : __builtin_add_overflow(iv, 1, &nv);
        if (!ov) [[likely]] {
            regs[ins.b].set_int(nv);
            regs[ins.a] = cur;
            JS_NEXT();
        }
    }
    const double v = cur.is_num() ? cur.as_num_unchecked() : 0.0;
    regs[ins.b].set_num(ins.flags ? (v - 1.0) : (v + 1.0));
    regs[ins.a].set_num(v);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Not(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    regs[ins.a].set_bool(!regs[ins.b].truthy());
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Neg(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal v = regs[ins.b];
    if (v.is_int()) [[likely]] {
        const std::int32_t iv = v.as_int_unchecked();
        if (iv != 0 && iv != std::numeric_limits<std::int32_t>::min()) [[likely]] {
            regs[ins.a].set_int(-iv);
            JS_NEXT();
        }
    }
    regs[ins.a].set_num(-(v.is_num() ? v.as_num_unchecked() : 0.0));
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Pos(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal v = regs[ins.b];
    if (v.is_num()) [[likely]] regs[ins.a] = v;
    else regs[ins.a].set_int(0);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Typeof(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    const JsVal v = regs[ins.b];
    if (v.is_undef()) regs[ins.a].set_str(&kJsStrUndefined);
    else if (v.is_bool()) regs[ins.a].set_str(&kJsStrBoolean);
    else if (v.is_num()) regs[ins.a].set_str(&kJsStrNumber);
    else if (v.is_str()) regs[ins.a].set_str(&kJsStrString);
    else if (v.is_fn()) regs[ins.a].set_str(&kJsStrFunction);
    else regs[ins.a].set_str(&kJsStrObject);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Eq(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal r = regs[ins.c];
    if (JsVal::both_int(l, r)) [[likely]] {
        regs[ins.a].set_bool(l.raw_bits() == r.raw_bits());
        JS_NEXT();
    }
    JS_MUSTTAIL return op_Eq_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_Neq(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal r = regs[ins.c];
    if (JsVal::both_int(l, r)) [[likely]] {
        regs[ins.a].set_bool(l.raw_bits() != r.raw_bits());
        JS_NEXT();
    }
    JS_MUSTTAIL return op_Eq_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_Lt(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal r = regs[ins.c];
    if (JsVal::both_int(l, r)) [[likely]] {
        regs[ins.a].set_bool(l.as_int_unchecked() < r.as_int_unchecked());
        JS_NEXT();
    }
    regs[ins.a].set_bool((l.is_num() ? l.as_num_unchecked() : 0.0) <
                         (r.is_num() ? r.as_num_unchecked() : 0.0));
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Le(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal r = regs[ins.c];
    if (JsVal::both_int(l, r)) [[likely]] {
        regs[ins.a].set_bool(l.as_int_unchecked() <= r.as_int_unchecked());
        JS_NEXT();
    }
    regs[ins.a].set_bool((l.is_num() ? l.as_num_unchecked() : 0.0) <=
                         (r.is_num() ? r.as_num_unchecked() : 0.0));
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Gt(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal r = regs[ins.c];
    if (JsVal::both_int(l, r)) [[likely]] {
        regs[ins.a].set_bool(l.as_int_unchecked() > r.as_int_unchecked());
        JS_NEXT();
    }
    regs[ins.a].set_bool((l.is_num() ? l.as_num_unchecked() : 0.0) >
                         (r.is_num() ? r.as_num_unchecked() : 0.0));
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Ge(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal r = regs[ins.c];
    if (JsVal::both_int(l, r)) [[likely]] {
        regs[ins.a].set_bool(l.as_int_unchecked() >= r.as_int_unchecked());
        JS_NEXT();
    }
    regs[ins.a].set_bool((l.is_num() ? l.as_num_unchecked() : 0.0) >=
                         (r.is_num() ? r.as_num_unchecked() : 0.0));
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_EqK(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal k = consts[ins.c];
    if (JsVal::both_int(l, k)) [[likely]] {
        regs[ins.a].set_bool(l.raw_bits() == k.raw_bits());
        JS_NEXT();
    }
    JS_MUSTTAIL return op_Eq_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_LeK(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal l = regs[ins.b];
    const JsVal k = consts[ins.c];
    if (JsVal::both_int(l, k)) [[likely]] {
        regs[ins.a].set_bool(l.as_int_unchecked() <= k.as_int_unchecked());
        JS_NEXT();
    }
    regs[ins.a].set_bool((l.is_num() ? l.as_num_unchecked() : 0.0) <= k.as_num_unchecked());
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Jmp(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const std::int32_t off = ins.sbx();
    ip += off;
    if (off < 0) {
        steps_rem -= static_cast<std::ptrdiff_t>(-off);
        if (steps_rem <= 0) [[unlikely]] {
            JS_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
        }
    }
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_JmpFalse(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (!regs[ins.a].truthy()) {
        const std::int32_t off = ins.sbx();
        ip += off;
        if (off < 0) {
            steps_rem -= static_cast<std::ptrdiff_t>(-off);
            if (steps_rem <= 0) [[unlikely]] {
                JS_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
            }
        }
    }
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_JmpTrue(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (regs[ins.a].truthy()) {
        const std::int32_t off = ins.sbx();
        ip += off;
        if (off < 0) {
            steps_rem -= static_cast<std::ptrdiff_t>(-off);
            if (steps_rem <= 0) [[unlikely]] {
                JS_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
            }
        }
    }
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_JmpNullish(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (regs[ins.a].is_nullish()) ip += ins.sbx();
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_JmpNotNullish(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (!regs[ins.a].is_nullish()) ip += ins.sbx();
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_JmpNotUndef(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (!regs[ins.a].is_undef()) ip += ins.sbx();
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_ForOfPrep(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (!regs[ins.a].is_arr()) js_throw_error(st, steps_rem, "for-of requires iterable array");
    regs[ins.a + 1].set_int(0);
    if (regs[ins.a].as_arr_unchecked()->items.empty()) ip += ins.sbx();
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_ForOfNext(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const auto& items = regs[ins.a].as_arr_unchecked()->items;
    const auto idx = static_cast<std::size_t>(regs[ins.a + 1].as_int_unchecked());
    if (idx >= items.size()) {
        ip += ins.sbx();
    } else {
        js_clear_owned(st, static_cast<std::uint16_t>(ins.a + 2));
        regs[ins.a + 2] = items[idx];
        regs[ins.a + 1].set_int(static_cast<std::int32_t>(idx + 1));
    }
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_ForInPrep(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    regs[ins.a + 1].set_int(0);
    if (!regs[ins.a].is_obj() || regs[ins.a].as_obj_unchecked()->props.empty()) ip += ins.sbx();
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_ForInNext(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const auto& props = regs[ins.a].as_obj_unchecked()->props;
    const auto idx = static_cast<std::size_t>(regs[ins.a + 1].as_int_unchecked());
    if (idx >= props.size()) {
        ip += ins.sbx();
    } else {
        js_clear_owned(st, static_cast<std::uint16_t>(ins.a + 2));
        regs[ins.a + 2].set_str(st->arena->new_string(props[idx].first));
        regs[ins.a + 1].set_int(static_cast<std::int32_t>(idx + 1));
    }
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Closure(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsProto* sub = st->pr->sub_protos[ins.b].get();
    JsFn* fn = st->arena->new_fn(sub, nullptr);
    fn->fast_leaf_call1 = (sub->num_boxes == 0 && sub->num_params == 1) ? 1u : 0u;
    if (!sub->upval_descs.empty()) {
        fn->upvals.reserve(sub->upval_descs.size());
        for (const auto& ud : sub->upval_descs) {
            fn->upvals.push_back(ud.from_box ? st->cf->boxes[ud.idx] : st->cf->fn->upvals[ud.idx]);
        }
    }
    regs[ins.a].set_fn(fn);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Call(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal callee = regs[ins.a];
    if (!callee.is_fn() || st->owned_str_mask != 0ULL) [[unlikely]] {
        JS_MUSTTAIL return op_Call_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    const JsFn* fn = callee.as_fn_unchecked();
    JsVmFrame* cf = st->cf;
    JsVmFrame* nf = cf + 1;
    const JsProto* cpr = fn->proto;
    if (fn->native_ptr || fn->native_closure || nf >= st->frames_limit || steps_rem <= 4 ||
        cpr->num_boxes != 0 || ins.b != cpr->num_params) [[unlikely]] {
        JS_MUSTTAIL return op_Call_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    JsVal* new_regs = regs + ins.a + 1;
    JsVal* need_hw = new_regs + cpr->max_regs + 4;
    if (need_hw > st->stack_end) [[unlikely]] {
        JS_MUSTTAIL return op_Call_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    steps_rem -= 4;
    cf->ret_ip = ip;
    cf->owned_str_mask = 0;
    if (nf > st->max_cf_used) st->max_cf_used = nf;
    if (need_hw > st->high_water_ptr) st->high_water_ptr = need_hw;
    const JsVal* cconsts = cpr->consts.data();
    nf->proto = cpr;
    nf->fn = fn;
    nf->regs = new_regs;
    nf->consts = cconsts;
    nf->base = cf->base + ins.a + 1;
    nf->ret_slot = ins.a;
    nf->fast_ret = 1;
    st->cf = nf;
    st->pr = cpr;
    st->fastmod = cpr->const_fastmod.data();
    ip = cpr->threaded.data();
    consts = cconsts;
    regs = new_regs;
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_Call1(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal callee = regs[ins.b];
    const JsVal arg0 = regs[ins.c];
    if (!callee.is_fn() || st->owned_str_mask != 0ULL) [[unlikely]] {
        JS_MUSTTAIL return op_Call1_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    const JsFn* fn = callee.as_fn_unchecked();
    JsVmFrame* cf = st->cf;
    JsVmFrame* nf = cf + 1;
    if (!fn->fast_leaf_call1 || nf >= st->frames_limit || steps_rem <= 4) [[unlikely]] {
        JS_MUSTTAIL return op_Call1_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    const JsProto* cpr = fn->proto;
    JsVal* new_regs = regs + st->pr->max_regs;
    JsVal* need_hw = new_regs + cpr->max_regs + 4;
    if (need_hw > st->stack_end) [[unlikely]] {
        JS_MUSTTAIL return op_Call1_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    steps_rem -= 4;
    cf->ret_ip = ip;
    cf->owned_str_mask = 0;
    if (nf > st->max_cf_used) st->max_cf_used = nf;
    if (need_hw > st->high_water_ptr) st->high_water_ptr = need_hw;
    const JsVal* cconsts = cpr->consts.data();
    nf->proto = cpr;
    nf->fn = fn;
    nf->regs = new_regs;
    nf->consts = cconsts;
    nf->base = cf->base + st->pr->max_regs;
    nf->ret_slot = ins.a;
    nf->fast_ret = 1;
    new_regs[0] = arg0;
    st->cf = nf;
    st->pr = cpr;
    st->fastmod = cpr->const_fastmod.data();
    ip = cpr->threaded.data();
    consts = cconsts;
    regs = new_regs;
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_CallMethod(JS_DISPATCH_ARGS) {
    JS_MUSTTAIL return op_CallMethod_dispatch_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_CallMethod0(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (st->owned_str_mask == 0ULL && static_cast<MethodId>(ins.flags & 0x7Fu) == MethodId::Trim) [[likely]] {
        const JsVal recv = regs[ins.b];
        if (recv.is_str()) [[likely]] {
            const std::string& s = recv.as_str_unchecked();
            const char* p = s.data();
            const std::size_t sz = s.size();
            std::size_t a = 0, b = sz;
            while (a < b && (p[a] == ' ' || p[a] == '\t' || p[a] == '\r' || p[a] == '\n')) ++a;
            while (b > a && (p[b - 1] == ' ' || p[b - 1] == '\t' || p[b - 1] == '\r' || p[b - 1] == '\n')) --b;
            if (a == 0 && b == sz) {
                regs[ins.a] = recv;
                JS_NEXT();
            }
            const std::size_t tlen = b - a;
            auto& sp = st->arena->strings;
            if (tlen <= 64 && sp.used < 128 && !sp.slabs.empty()) [[likely]] {
                std::string* dst = &sp.slabs[0]->items[sp.used];
                if (dst->size() == tlen) [[likely]] {
                    ++sp.used;
                    char* dp = dst->data();
                    const char* sp_src = p + a;
                    std::size_t k = 0;
                    for (; k + 8 <= tlen; k += 8) {
                        std::uint64_t w;
                        std::memcpy(&w, sp_src + k, 8);
                        std::memcpy(dp + k, &w, 8);
                    }
                    for (; k < tlen; ++k) dp[k] = sp_src[k];
                    regs[ins.a].set_str(dst);
                    JS_NEXT();
                }
            }
            JS_MUSTTAIL return op_CallMethod0_trim_slow(ip, regs, consts, steps_rem, ins_raw, st);
        }
    }
    JS_MUSTTAIL return op_CallMethod_dispatch_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_CallMethod1(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (st->owned_str_mask == 0ULL && static_cast<MethodId>(ins.flags & 0x7Fu) == MethodId::Test) [[likely]] {
        const JsVal recv = regs[ins.b];
        const JsVal arg0 = regs[ins.c];
        if (recv.is_obj() && arg0.is_str()) [[likely]] {
            const FastRegExp* re = recv.as_obj_unchecked()->regex_ptr;
            if (re != nullptr && re->use_fast_alts && re->icase) [[likely]] {
                const std::string& s = arg0.as_str_unchecked();
                const std::size_t sz = s.size();
                if (sz <= 16384 && st->lim->approx_bytes + sz <= MaxMemoryBytes) [[likely]] {
                    if (re->all_unanchored) [[likely]] {
                        st->lim->approx_bytes += sz;
                        const std::string_view input(s.data(), sz);
                        bool matched = false;
                        for (const auto& br : re->branches) {
                            if (FastRegExp::ascii_ci_contains_branch(input, br)) {
                                matched = true;
                                break;
                            }
                        }
                        regs[ins.a].set_bool(matched);
                        JS_NEXT();
                    }
                    JS_MUSTTAIL return op_CallMethod1_test_icase(ip, regs, consts, steps_rem, ins_raw, st);
                }
            }
        }
    }
    JS_MUSTTAIL return op_CallMethod_dispatch_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_RetAddImm(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    JsVmFrame* cf = st->cf;
    const JsVal la = regs[ins.a];
    if (cf->fast_ret && la.is_int()) [[likely]] {
        std::int32_t r;
        const std::int32_t imm = static_cast<std::int16_t>(ins.b);
        if (!__builtin_add_overflow(la.as_int_unchecked(), imm, &r)) [[likely]] {
            JsVmFrame* caller = cf - 1;
            JsVal* cregs = caller->regs;
            const std::uint64_t cmask = caller->owned_str_mask;
            st->owned_str_mask = cmask;
            if (cmask != 0ULL) [[unlikely]] {
                if (cf->ret_slot < 64) st->owned_str_mask = cmask & ~(1ULL << cf->ret_slot);
            }
            cregs[cf->ret_slot].set_int(r);
            const JsProto* caller_pr = caller->proto;
            st->cf = caller;
            st->pr = caller_pr;
            st->fastmod = caller_pr->const_fastmod.data();
            ip = caller->ret_ip;
            consts = caller->consts;
            regs = cregs;
            JS_NEXT();
        }
    }
    JS_MUSTTAIL return op_RetArithImm_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_RetMulImm(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    JsVmFrame* cf = st->cf;
    const JsVal la = regs[ins.a];
    if (cf->fast_ret && la.is_int()) [[likely]] {
        std::int32_t r;
        const std::int32_t imm = static_cast<std::int16_t>(ins.b);
        if (!__builtin_mul_overflow(la.as_int_unchecked(), imm, &r)) [[likely]] {
            JsVmFrame* caller = cf - 1;
            JsVal* cregs = caller->regs;
            const std::uint64_t cmask = caller->owned_str_mask;
            st->owned_str_mask = cmask;
            if (cmask != 0ULL) [[unlikely]] {
                if (cf->ret_slot < 64) st->owned_str_mask = cmask & ~(1ULL << cf->ret_slot);
            }
            cregs[cf->ret_slot].set_int(r);
            const JsProto* caller_pr = caller->proto;
            st->cf = caller;
            st->pr = caller_pr;
            st->fastmod = caller_pr->const_fastmod.data();
            ip = caller->ret_ip;
            consts = caller->consts;
            regs = cregs;
            JS_NEXT();
        }
    }
    JS_MUSTTAIL return op_RetArithImm_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_Return(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    JsVmFrame* cf = st->cf;
    if (cf->fast_ret == 0) [[unlikely]] {
        JS_MUSTTAIL return op_Return_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    JsVmFrame* caller = cf - 1;
    JsVal* cregs = caller->regs;
    const std::uint64_t cmask = caller->owned_str_mask;
    st->owned_str_mask = cmask;
    if (cmask != 0ULL) [[unlikely]] {
        if (cf->ret_slot < 64) st->owned_str_mask = cmask & ~(1ULL << cf->ret_slot);
    }
    cregs[cf->ret_slot] = (ins.b != 0) ? regs[ins.a] : JsVal{};
    const JsProto* caller_pr = caller->proto;
    st->cf = caller;
    st->pr = caller_pr;
    st->fastmod = caller_pr->const_fastmod.data();
    ip = caller->ret_ip;
    consts = caller->consts;
    regs = cregs;
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_ExportDefault(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    js_clear_owned(st, ins.a);
    if (!st->out_export || st->out_export->has_value()) js_throw_error(st, steps_rem, "Invalid export default");
    *st->out_export = regs[ins.a];
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_EnterTry(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->owned_str_mask = 0;
    st->cf->fast_ret = 0;
    {
        ActiveTry tr{};
        tr.desc = &st->pr->try_descs[ins.a];
        st->cf->tries.push_back(std::move(tr));
    }
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_LeaveTry(JS_DISPATCH_ARGS) {
    (void)ins_raw;
    if (!st->cf->tries.empty()) st->cf->tries.pop_back();
    if (st->cf->tries.empty()) {
        st->cf->fast_ret = (st->cf != st->entry_cf && st->pr->num_boxes == 0) ? 1u : 0u;
    }
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_LeaveTryFinally(JS_DISPATCH_ARGS) {
    (void)ins_raw;
    st->owned_str_mask = 0;
    ActiveTry& tr = st->cf->tries.back();
    tr.in_finally = true;
    tr.pending = ActiveTry::Pending::None;
    ip = st->pr->threaded.data() + tr.desc->finally_pc;
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_EndFinally(JS_DISPATCH_ARGS) {
    (void)ins_raw;
    st->owned_str_mask = 0;
    {
        st->sync_steps(steps_rem);
        ActiveTry tr = std::move(st->cf->tries.back());
        st->cf->tries.pop_back();
        if (st->cf->tries.empty()) {
            st->cf->fast_ret = (st->cf != st->entry_cf && st->pr->num_boxes == 0) ? 1u : 0u;
        }
        if (tr.pending == ActiveTry::Pending::Jump) {
            st->try_jump(tr.pending_pc, tr.pending_unwind);
            steps_rem = st->reload_steps();
            ip = st->cf->ret_ip;
        } else if (tr.pending == ActiveTry::Pending::Return) {
            if (auto done = st->try_return(tr.pending_val)) {
                st->ret_val = *done;
                return;
            }
            steps_rem = st->reload_steps();
            JsVmFrame* cf = st->cf;
            st->pr = cf->proto;
            st->fastmod = st->pr->const_fastmod.data();
            ip = cf->ret_ip;
            consts = cf->consts;
            regs = cf->regs;
        } else if (tr.pending == ActiveTry::Pending::Throw) {
            throw JsError(tr.pending_err);
        } else {
            steps_rem = st->reload_steps();
        }
    }
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_ExitViaTry(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->owned_str_mask = 0;
    st->sync_steps(steps_rem);
    const std::size_t cur_pc = static_cast<std::size_t>(ip - st->pr->threaded.data());
    const std::size_t target = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(cur_pc) + ins.sbx());
    st->try_jump(target, ins.a);
    steps_rem = st->reload_steps();
    ip = st->cf->ret_ip;
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_JmpNeqK(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal la = regs[ins.a];
    const JsVal kb = consts[ins.b];
    if (JsVal::both_int(la, kb)) [[likely]] {
        if (la.raw_bits() != kb.raw_bits()) ip += static_cast<std::int16_t>(ins.c);
        JS_NEXT();
    }
    JS_MUSTTAIL return op_JmpNeqK_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_JmpNeqImm(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal la = regs[ins.a];
    const std::int32_t imm = static_cast<std::int16_t>(ins.b);
    if (la.is_int()) [[likely]] {
        if (la.as_int_unchecked() != imm) ip += static_cast<std::int16_t>(ins.c);
        JS_NEXT();
    }
    if (!js_strict_eq(la, JsVal::from_int(imm))) ip += static_cast<std::int16_t>(ins.c);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_JmpEqImm(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal la = regs[ins.a];
    const std::int32_t imm = static_cast<std::int16_t>(ins.b);
    if (la.is_int()) [[likely]] {
        if (la.as_int_unchecked() == imm) [[unlikely]] ip += static_cast<std::int16_t>(ins.c);
        JS_NEXT();
    }
    if (js_strict_eq(la, JsVal::from_int(imm))) ip += static_cast<std::int16_t>(ins.c);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_JmpGtK(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal la = regs[ins.a];
    const JsVal kb = consts[ins.b];
    if (JsVal::both_int(la, kb)) [[likely]] {
        if (la.as_int_unchecked() > kb.as_int_unchecked()) ip += static_cast<std::int16_t>(ins.c);
        JS_NEXT();
    }
    const double lv = la.is_num() ? la.as_num_unchecked() : 0.0;
    if (!(lv <= kb.as_num_unchecked())) ip += static_cast<std::int16_t>(ins.c);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_JmpGtImm(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal la = regs[ins.a];
    const std::int32_t imm = static_cast<std::int16_t>(ins.b);
    if (la.is_int()) [[likely]] {
        if (la.as_int_unchecked() > imm) ip += static_cast<std::int16_t>(ins.c);
        JS_NEXT();
    }
    const double lv = la.is_num() ? la.as_num_unchecked() : 0.0;
    if (!(lv <= static_cast<double>(imm))) ip += static_cast<std::int16_t>(ins.c);
    JS_NEXT();
}
static void JS_PRESERVE_NONE op_JmpModNeq0(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal la = regs[ins.a];
    const std::uint64_t fmc = st->fastmod[ins.b].c;
    const std::uint64_t u = la.raw_bits() - JsVal::kTagInt;
    if (u < 0x80000000ULL && fmc != 0ULL) [[likely]] {
        if ((fmc * u) >= fmc) {
            ip += static_cast<std::int16_t>(ins.c);
        }
        JS_NEXT();
    }
    JS_MUSTTAIL return op_JmpModNeq0_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_JmpRegExpTestFalse(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal recv = regs[ins.a];
    const JsVal arg = regs[ins.b];
    if (recv.is_obj() && arg.is_str()) [[likely]] {
        const FastRegExp* re = recv.as_obj_unchecked()->regex_ptr;
        if (re != nullptr && (re->fast_flags & FastRegExp::kFlagInlineCi) != 0u) [[likely]] {
            const std::string& s = arg.as_str_unchecked();
            const char* p = s.data();
            std::size_t sz = s.size();
            if ((ins.flags & 1u) != 0u && sz > 0) {
                std::size_t a = 0, b = sz;
                if (static_cast<unsigned char>(p[0]) <= 0x20u) {
                    while (a < b && (p[a] == ' ' || p[a] == '\t' || p[a] == '\r' || p[a] == '\n')) ++a;
                }
                if (b > a && static_cast<unsigned char>(p[b - 1]) <= 0x20u) {
                    while (b > a && (p[b - 1] == ' ' || p[b - 1] == '\t' || p[b - 1] == '\r' || p[b - 1] == '\n')) --b;
                }
                p += a;
                sz = b - a;
            }
            if (sz <= 16384 && st->lim->approx_bytes + sz <= MaxMemoryBytes) [[likely]] {
                st->lim->approx_bytes += sz;
                const auto* hp = reinterpret_cast<const std::uint8_t*>(p);
                bool matched = FastRegExp::ascii_ci_contains_inline(hp, sz, re->inline_branches[0]);
                if (!matched && re->inline_count == 2u) {
                    matched = FastRegExp::ascii_ci_contains_inline(hp, sz, re->inline_branches[1]);
                }
                if (!matched) ip += static_cast<std::int16_t>(ins.c);
                JS_NEXT();
            }
        } else if (re != nullptr && re->use_fast_alts && re->icase && re->all_unanchored) {
            const std::string& s = arg.as_str_unchecked();
            const char* p = s.data();
            std::size_t sz = s.size();
            if ((ins.flags & 1u) != 0u) {
                std::size_t a = 0, b = sz;
                while (a < b && (p[a] == ' ' || p[a] == '\t' || p[a] == '\r' || p[a] == '\n')) ++a;
                while (b > a && (p[b - 1] == ' ' || p[b - 1] == '\t' || p[b - 1] == '\r' || p[b - 1] == '\n')) --b;
                p += a;
                sz = b - a;
            }
            if (sz <= 16384 && st->lim->approx_bytes + sz <= MaxMemoryBytes) [[likely]] {
                st->lim->approx_bytes += sz;
                const std::string_view input(p, sz);
                bool matched = false;
                for (const auto& br : re->branches) {
                    if (FastRegExp::ascii_ci_contains_branch(input, br)) {
                        matched = true;
                        break;
                    }
                }
                if (!matched) ip += static_cast<std::int16_t>(ins.c);
                JS_NEXT();
            }
        }
    }
    JS_MUSTTAIL return op_JmpRegExpTestFalse_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_ForIncLeK(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal ra = regs[ins.a];
    const JsVal kb = consts[ins.b];
    if (JsVal::both_int(ra, kb)) [[likely]] {
        const std::int32_t cur = ra.as_int_unchecked();
        const std::int32_t lim_i = kb.as_int_unchecked();
        if (cur < std::numeric_limits<std::int32_t>::max()) [[likely]] {
            const std::int32_t next = cur + 1;
            regs[ins.a].set_int(next);
            if (ins.flags ? (next < lim_i) : (next <= lim_i)) [[likely]] {
                const std::int16_t off = static_cast<std::int16_t>(ins.c);
                ip += off;
                steps_rem -= (static_cast<std::ptrdiff_t>(-off) + 1);
                if (steps_rem <= 0) [[unlikely]] {
                    JS_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
                }
            }
            JS_NEXT();
        }
    }
    JS_MUSTTAIL return op_ForIncLeK_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_ForIncLeImm(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const JsVal ra = regs[ins.a];
    const std::int32_t lim_i = static_cast<std::int16_t>(ins.b);
    if (ra.is_int()) [[likely]] {
        const std::int32_t cur = ra.as_int_unchecked();
        // Because lim_i is int16_t <= 32767, cur < lim_i guarantees cur + 1 <= 32767 (zero overflow!).
        if (ins.flags == 0u && cur < lim_i) [[likely]] {
            regs[ins.a].set_int(cur + 1);
            const std::int16_t off = static_cast<std::int16_t>(ins.c);
            ip += off;
            steps_rem -= (static_cast<std::ptrdiff_t>(-off) + 1);
            if (steps_rem <= 0) [[unlikely]] {
                JS_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
            }
            JS_NEXT();
        }
        if (cur < std::numeric_limits<std::int32_t>::max()) [[likely]] {
            const std::int32_t next = cur + 1;
            regs[ins.a].set_int(next);
            if (ins.flags ? (next < lim_i) : (next <= lim_i)) [[unlikely]] {
                const std::int16_t off = static_cast<std::int16_t>(ins.c);
                ip += off;
                steps_rem -= (static_cast<std::ptrdiff_t>(-off) + 1);
                if (steps_rem <= 0) [[unlikely]] {
                    JS_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
                }
            }
            JS_NEXT();
        }
    }
    JS_MUSTTAIL return op_ForIncLeK_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void JS_PRESERVE_NONE op_Throw(JS_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->sync_steps(steps_rem);
    throw JsError(regs[ins.a].to_str());
}

const JsOpHandler kJsOpTable[static_cast<std::size_t>(Op::Throw) + 1] = {
    &op_LoadUndef, &op_LoadNull, &op_LoadBool, &op_LoadK, &op_LoadRegExp, &op_Move,
    &op_GetGlobal, &op_TypeofGlobal, &op_ThrowConst, &op_ThrowRef,
    &op_NewBox, &op_LoadBox, &op_StoreBox, &op_GetUpval, &op_SetUpval,
    &op_NewObj, &op_NewArr, &op_ArrPushReg, &op_GetProp, &op_SetProp, &op_GetIdx,
    &op_Add, &op_Sub, &op_Mul, &op_Div, &op_Mod,
    &op_AddK, &op_SubK, &op_MulK, &op_ModK,
    &op_AddImm, &op_SubImm, &op_MulImm, &op_IncLocal,
    &op_Not, &op_Neg, &op_Pos, &op_Typeof,
    &op_Eq, &op_Neq, &op_Lt, &op_Le, &op_Gt, &op_Ge, &op_EqK, &op_LeK,
    &op_Jmp, &op_JmpFalse, &op_JmpTrue, &op_JmpNullish, &op_JmpNotNullish, &op_JmpNotUndef,
    &op_ForOfPrep, &op_ForOfNext, &op_ForInPrep, &op_ForInNext,
    &op_Closure, &op_Call, &op_Call1, &op_CallMethod, &op_CallMethod0, &op_CallMethod1,
    &op_RetAddImm, &op_RetMulImm, &op_Return, &op_ExportDefault,
    &op_EnterTry, &op_LeaveTry, &op_LeaveTryFinally, &op_EndFinally, &op_ExitViaTry,
    &op_JmpNeqK, &op_JmpNeqImm, &op_JmpEqImm, &op_JmpGtK, &op_JmpGtImm, &op_JmpModNeq0, &op_JmpRegExpTestFalse,
    &op_ForIncLeK, &op_ForIncLeImm, &op_Throw,
};
static_assert(std::size(kJsOpTable) == 81);

const JsOpHandler* js_op_table() noexcept {
    return kJsOpTable;
}

#undef JS_DISPATCH_ARGS
#undef JS_NEXT
#undef JS_MUSTTAIL

JsVal js_vm_execute(
    const JsFn* entry_fn,
    std::span<const JsVal> entry_args,
    RuntimeLimits& lim,
    std::optional<JsVal>* out_export,
    JsThreadRuntime* rt_hint = nullptr) {
    JsThreadRuntime& rt = rt_hint ? *rt_hint : tls_js_runtime();
    JsVmPool& pool = rt.pool;
    JsArena& arena = rt.arena;

    const std::size_t entry_base = pool.active_top;
    const std::size_t entry_fp = pool.active_fp;

    JsVmState st{};
    st.stdlib_vals = nullptr;
    st.pool = &pool;
    st.arena = &arena;
    st.lim = &lim;
    st.out_export = out_export;
    st.frames_base = pool.frames.data();
    st.entry_cf = st.frames_base + entry_fp;
    st.max_cf_used = st.entry_cf;
    st.stack_base = pool.stack.data();
    st.stack_end = st.stack_base + pool.stack.size();
    st.high_water_ptr = st.stack_base + entry_base;

    struct Guard {
        JsVmPool& p;
        std::size_t prev_top;
        std::size_t prev_fp;
        JsVmState& st_ref;
        std::size_t& rec;
        std::size_t start_rec;
        ~Guard() {
            const std::size_t limit = std::min(st_ref.high_water_count(), p.stack.size());
            if (limit > prev_top) {
                std::fill_n(p.stack.data() + prev_top, limit - prev_top, JsVal{});
            }
            const std::size_t max_fp = static_cast<std::size_t>(st_ref.max_cf_used - st_ref.frames_base);
            for (std::size_t f = prev_fp; f <= max_fp && f < p.frames.size(); ++f) {
                if (!p.frames[f].boxes.empty()) p.frames[f].boxes.clear();
                if (!p.frames[f].tries.empty()) p.frames[f].tries.clear();
            }
            p.active_top = prev_top;
            p.active_fp = prev_fp;
            rec = start_rec;
        }
    } guard{pool, entry_base, entry_fp, st, lim.recursion, lim.recursion};

    if (++lim.recursion > MaxRecursionDepth || entry_fp >= pool.frames.size()) {
        throw JsError("Recursion depth exceeded", true);
    }
    st.entry_rec = lim.recursion;
    const std::size_t max_rec_steps = MaxRecursionDepth - st.entry_rec;
    const std::size_t max_fp_allowed = std::min(pool.frames.size() - 1uz, entry_fp + max_rec_steps);
    st.frames_limit = st.frames_base + max_fp_allowed + 1uz;

    st.init_frame(entry_fp, entry_fn, entry_base, entry_args.size(), 0, entry_args.data());
    st.cf = st.entry_cf;
    st.pr = st.cf->proto;
    st.fastmod = st.pr->const_fastmod.data();

    for (;;) {
        try {
            const JsThreadedInstr* ip = st.cf->ret_ip;
            const JsThreadedInstr first = *ip;
            first.fn(ip + 1, st.cf->regs, st.cf->consts, st.reload_steps(), first.raw, &st);
            return st.ret_val;
        } catch (const JsError& err) {
            if (!st.handle_error(err)) throw;
        }
    }
}

// Single-entry batch executor for Array.prototype.{map, filter, every}: eliminates per-element
// js_vm_execute() Guard/try-catch/TLS/stack-clear overhead!
JsVal js_vm_run_array_cb(const JsFn* fn, JsArr* arr, MethodId mid, RuntimeLimits& lim) {
    JsThreadRuntime& rt = tls_js_runtime();
    JsArena& arena = rt.arena;
    JsArr* out_arr = (mid == MethodId::Map) ? arena.new_arr(arr->items.size())
                                            : (mid == MethodId::Filter ? arena.new_arr() : nullptr);

    if (fn->native_ptr || fn->native_closure) {
        if (++lim.recursion > MaxRecursionDepth) throw JsError("Recursion depth exceeded", true);
        struct RGuard { std::size_t& r; ~RGuard() { --r; } } rg{lim.recursion};
        for (std::size_t i = 0; i < arr->items.size(); ++i) {
            lim.tick();
            std::array<JsVal, 2> cb_args = {arr->items[i], JsVal::from_int(static_cast<std::int32_t>(i))};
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

    JsVmPool& pool = rt.pool;
    const std::size_t entry_base = pool.active_top;
    const std::size_t entry_fp = pool.active_fp;

    JsVmState st{};
    st.stdlib_vals = nullptr;
    st.pool = &pool;
    st.arena = &arena;
    st.lim = &lim;
    st.out_export = nullptr;
    st.frames_base = pool.frames.data();
    st.entry_cf = st.frames_base + entry_fp;
    st.max_cf_used = st.entry_cf;
    st.stack_base = pool.stack.data();
    st.stack_end = st.stack_base + pool.stack.size();
    st.high_water_ptr = st.stack_base + entry_base;

    struct Guard {
        JsVmPool& p;
        std::size_t prev_top;
        std::size_t prev_fp;
        JsVmState& st_ref;
        std::size_t& rec;
        std::size_t start_rec;
        ~Guard() {
            const std::size_t limit = std::min(st_ref.high_water_count(), p.stack.size());
            if (limit > prev_top) {
                std::fill_n(p.stack.data() + prev_top, limit - prev_top, JsVal{});
            }
            const std::size_t max_fp = static_cast<std::size_t>(st_ref.max_cf_used - st_ref.frames_base);
            for (std::size_t f = prev_fp; f <= max_fp && f < p.frames.size(); ++f) {
                if (!p.frames[f].boxes.empty()) p.frames[f].boxes.clear();
                if (!p.frames[f].tries.empty()) p.frames[f].tries.clear();
            }
            p.active_top = prev_top;
            p.active_fp = prev_fp;
            rec = start_rec;
        }
    } guard{pool, entry_base, entry_fp, st, lim.recursion, lim.recursion};

    if (++lim.recursion > MaxRecursionDepth || entry_fp >= pool.frames.size()) {
        throw JsError("Recursion depth exceeded", true);
    }
    st.entry_rec = lim.recursion;
    const std::size_t max_rec_steps = MaxRecursionDepth - st.entry_rec;
    const std::size_t max_fp_allowed = std::min(pool.frames.size() - 1uz, entry_fp + max_rec_steps);
    st.frames_limit = st.frames_base + max_fp_allowed + 1uz;

    const JsProto* cpr = fn->proto;
    const bool fast_reinit = (cpr->num_boxes == 0 && entry_base + cpr->max_regs + 4 <= pool.stack.size());

    if (fast_reinit) {
        JsVal* need_hw = st.stack_base + entry_base + cpr->max_regs + 4;
        if (need_hw > st.high_water_ptr) st.high_water_ptr = need_hw;
        JsVmFrame& nf = *st.entry_cf;
        nf.proto = cpr;
        nf.fn = fn;
        nf.base = entry_base;
        nf.consts = cpr->consts.data();
        nf.ret_slot = 0;
        nf.fast_ret = 0;
    }

    for (std::size_t i = 0; i < arr->items.size(); ++i) {
        lim.tick();
        st.cf = st.entry_cf;
        st.pr = cpr;
        st.fastmod = cpr->const_fastmod.data();
        st.owned_str_mask = 0;
        if (fast_reinit) [[likely]] {
            st.refresh_stack_ptrs();
            JsVal* regs = st.stack_base + entry_base;
            if (cpr->max_regs > 0) std::fill_n(regs, cpr->max_regs, JsVal{});
            if (cpr->num_params >= 1) regs[0] = arr->items[i];
            if (cpr->num_params >= 2) regs[1].set_int(static_cast<std::int32_t>(i));
            JsVmFrame& nf = *st.entry_cf;
            nf.regs = regs;
            nf.ret_ip = cpr->threaded.data();
            nf.owned_str_mask = 0;
            nf.fast_ret = 0;
            if (!nf.tries.empty()) nf.tries.clear();
            pool.active_top = entry_base + cpr->max_regs;
            pool.active_fp = entry_fp + 1;
        } else {
            std::array<JsVal, 2> cb_args = {arr->items[i], JsVal::from_int(static_cast<std::int32_t>(i))};
            st.init_frame(entry_fp, fn, entry_base, 2, 0, cb_args.data());
        }
        JsVal res;
        for (;;) {
            try {
                const JsThreadedInstr* ip = st.cf->ret_ip;
                const JsThreadedInstr first = *ip;
                first.fn(ip + 1, st.cf->regs, st.cf->consts, st.reload_steps(), first.raw, &st);
                res = st.ret_val;
                break;
            } catch (const JsError& err) {
                if (!st.handle_error(err)) throw;
            }
        }
        if (mid == MethodId::Map) out_arr->items.push_back(res);
        else if (mid == MethodId::Filter) { if (res.truthy()) out_arr->items.push_back(arr->items[i]); }
        else if (!res.truthy()) return JsVal{false};
    }
    return (mid == MethodId::Every) ? JsVal{true} : JsVal{out_arr};
}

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

        std::shared_ptr<const JsProto> overflow_proto;
        const JsProto* proto = arena_scope.rt.proto_cache.get_or_compile_ptr(req.source, overflow_proto);

        const JsFn* registered_handler = nullptr;
        JsFn static_handler_fn{};
        if (proto->static_export.valid) [[likely]] {
            const auto& se = proto->static_export;
            if (!se.has_id || se.id != req.id || !se.has_only_pure_keys ||
                se.hooks.size() != 1 || se.hooks[0].first != PureRenderHook) {
                return std::nullopt;
            }
            static_handler_fn.proto = se.hooks[0].second.get();
            registered_handler = &static_handler_fn;
        } else {
            JsFn mod_fn{proto, {}, nullptr, {}};
            std::optional<JsVal> default_export;
            (void)js_vm_execute(&mod_fn, {}, lim, &default_export, &arena_scope.rt);

            if (!default_export || !default_export->is_obj()) return std::nullopt;
            JsObj* def = default_export->as_obj_unchecked();

            // Exact V2 PurePluginInterpreter.__fsusRun contract enforcement:
            if (!def->has_own("id")) return std::nullopt;
            auto id_val = def->get("id");
            if (!id_val.is_str() || id_val.as_str_unchecked() != req.id) return std::nullopt;
            for (const auto& [k, _] : def->props) {
                if (k != "id" && k != "hooks" && k != "activate") return std::nullopt;
            }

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
        }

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
        JsVal raw = js_vm_execute(registered_handler, run_args, lim, nullptr, &arena_scope.rt);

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

        std::shared_ptr<const JsProto> overflow_proto;
        const JsProto* proto = arena_scope.rt.proto_cache.get_or_compile_ptr(req.source, overflow_proto);

        const JsFn* handler = nullptr;
        JsFn static_handler_fn{};
        if (proto->static_export.valid) [[likely]] {
            for (const auto& [hk, hp] : proto->static_export.hooks) {
                if (hk == req.hook_name) {
                    static_handler_fn.proto = hp.get();
                    handler = &static_handler_fn;
                    break;
                }
            }
        } else {
            JsFn mod_fn{proto, {}, nullptr, {}};
            std::optional<JsVal> default_export;
            (void)js_vm_execute(&mod_fn, {}, lim, &default_export, &arena_scope.rt);

            if (!default_export || !default_export->is_obj()) {
                out.error = "JS plugin must export default object.";
                return out;
            }
            JsObj* def = default_export->as_obj_unchecked();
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
        }
        if (!handler) {
            out.ok = true;
            out.result_json = req.payload_json.empty() ? "null" : req.payload_json;
            return out;
        }

        JsVal res;
        if (handler->proto && !handler->native_ptr && !handler->native_closure &&
            (handler->proto->num_params == 0 || !handler->proto->uses_param0)) {
            res = js_vm_execute(handler, {}, lim, nullptr, &arena_scope.rt);
        } else {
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
            if (!handler->native_ptr && !handler->native_closure) {
                res = js_vm_execute(handler, hargs, lim, nullptr, &arena_scope.rt);
            } else {
                res = invoke_fn(handler, hargs, lim);
            }
        }
        out.ok = true;
        out.result_json = stringify_js_to_json(res);
        return out;
    } catch (const std::exception& ex) {
        out.error = ex.what();
        return out;
    }
}

} // namespace fsus::js
