#pragma once
#pragma STDC FP_CONTRACT OFF
// Single-source freestanding zero-dependency C++23 waveform backdrop kernel.
// Shared identically between:
//   1. Browser WebAssembly SIMD128 (wasm/backdrop_wasm.cpp -> web/src/authoring/backdrop/backdrop-kernel.generated.ts)
//   2. Native C++23 Named Module   (src/core/backdrop_kernel.cppm -> fsusblog-server & fsusblog-cli)
//
// Zero libc / libc++ / std / libm dependencies: uses deterministic IEEE-754 double math so
// macOS ARM64, Linux x86_64, and browser wasm32 produce byte-for-byte identical FBP1 v1 packs.

#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

namespace fsus_backdrop_kernel {

using u8 = __UINT8_TYPE__;
using u16 = __UINT16_TYPE__;
using u32 = __UINT32_TYPE__;
using i32 = __INT32_TYPE__;
using u64 = __UINT64_TYPE__;
using i64 = __INT64_TYPE__;
using usize = __SIZE_TYPE__;

// =============================================================================
// Constants & Shared Protocol Limits
// =============================================================================

inline constexpr u32 FBP1_MAGIC = 0x31504246u; // "FBP1" LE
inline constexpr u8 FBP1_VERSION = 1u;
inline constexpr u32 FBP1_HEADER_SIZE = 18u;
inline constexpr u32 FBP1_MAX_BYTES = 5120u;

inline constexpr u32 BSC1_MAGIC = 0x31435342u; // "BSC1" Sculpt command buffer
inline constexpr u32 BFC1_MAGIC = 0x31434642u; // "BFC1" Formula command buffer
inline constexpr u32 BSP2_MAGIC = 0x32505342u; // "BSP2" Sculpt pre-formatted ASCII SVG preview

inline constexpr double LOGICAL_WIDTH = 1600.0;
inline constexpr double LOGICAL_HEIGHT = 1000.0;
inline constexpr double QUANT_MIN_X = -160.0;
inline constexpr double QUANT_SPAN_X = 1920.0;
inline constexpr double QUANT_MIN_Y = -100.0;
inline constexpr double QUANT_SPAN_Y = 1200.0;
inline constexpr double SAFE_X_MIN = -152.0;
inline constexpr double SAFE_X_MAX = 1752.0;
inline constexpr double SAFE_Y_MIN = -92.0;
inline constexpr double SAFE_Y_MAX = 1092.0;

inline constexpr u32 MAX_TOTAL_BEAMS = 128u;
inline constexpr u32 MAX_SCULPT_BEAMS = 48u;
inline constexpr u32 MAX_SCULPT_OPS = 64u;
inline constexpr u32 MAX_SCULPT_STROKE_PTS = 64u;
inline constexpr u32 MAX_SCULPT_CHAINS = 512u;
inline constexpr u32 MAX_SCULPT_VERTS = 16384u;
inline constexpr u32 MAX_CHAIN_VERTS = 192u;
inline constexpr u32 BASE_SCULPT_SAMPLES = 88u;

inline constexpr u32 MAX_GROUPS = 4u;
inline constexpr u32 MAX_BEAMS_PER_GROUP = 48u;
inline constexpr u32 MAX_ANCHORS = 32u;
inline constexpr u32 MAX_SEGMENTS = 16u;
inline constexpr u32 MAX_TOTAL_SAMPLES = 24000u;
inline constexpr u32 MAX_TOTAL_CUBICS = 420u;
inline constexpr u32 MAX_TOTAL_SUBPATHS = 256u;
inline constexpr u32 MAX_CUBICS_PER_SUBPATH = 256u;
inline constexpr u32 MAX_EXPR_LEN = 2048u;
inline constexpr u32 MAX_AST_NODES = 256u;
inline constexpr u32 MAX_AST_DEPTH = 32u;

enum StatusCode : i32 {
    STATUS_OK = 0,
    STATUS_INVALID_SOURCE = 1,
    STATUS_SYNTAX_ERROR = 2,
    STATUS_UNKNOWN_IDENT = 3,
    STATUS_UNKNOWN_FUNC = 4,
    STATUS_BAD_ARITY = 5,
    STATUS_EXPR_TOO_COMPLEX = 6,
    STATUS_DIV_BY_ZERO = 7,
    STATUS_NON_FINITE_VALUE = 8,
    STATUS_EMPTY_GEOMETRY = 9,
    STATUS_BUDGET_EXCEEDED = 10,
    STATUS_PACK_TOO_LARGE = 11,
    STATUS_TIMEOUT = 12,
};

enum FieldId : i32 {
    FIELD_NONE = 0,
    FIELD_DX = 1,
    FIELD_DY = 2,
    FIELD_OPACITY = 3,
};

struct KernelMeta {
    i32 status;
    u32 byte_length;
    u32 path_count;
    u32 subpath_count;
    u32 cubic_count;
    u32 sample_count;
    i32 group_index;
    i32 segment_index;
    i32 field_id;
    i32 column;
};

// =============================================================================
// 1. Deterministic Freestanding IEEE-754 Double Math (Zero libm Dependency)
// =============================================================================

inline constexpr double K_PI = 3.14159265358979323846;
inline constexpr double K_TAU = 6.28318530717958647692;
inline constexpr double K_HALF_PI = 1.57079632679489661923;
inline constexpr double K_E = 2.71828182845904523536;
inline constexpr double K_LN2 = 0.69314718055994530942;
inline constexpr double K_LN10 = 2.30258509299404568402;
inline constexpr double K_PHI = 1.61803398874989484820;

inline u64 f64_to_bits(double x) noexcept {
    u64 b = 0;
    __builtin_memcpy(&b, &x, 8);
    return b;
}

inline double bits_to_f64(u64 b) noexcept {
    double x = 0.0;
    __builtin_memcpy(&x, &b, 8);
    return x;
}

inline double k_nan() noexcept { return bits_to_f64(0x7FF8000000000000ULL); }
inline double k_inf() noexcept { return bits_to_f64(0x7FF0000000000000ULL); }

inline bool k_isfinite(double x) noexcept {
    return __builtin_fabs(x) < k_inf();
}

inline bool k_isnan(double x) noexcept {
    const u64 b = f64_to_bits(x);
    return (b & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL && (b & 0x000FFFFFFFFFFFFFULL) != 0ULL;
}

inline double k_abs(double x) noexcept { return __builtin_fabs(x); }
inline double k_sqrt(double x) noexcept { return x < 0.0 ? k_nan() : __builtin_sqrt(x); }
inline double k_floor(double x) noexcept { return __builtin_floor(x); }
inline double k_ceil(double x) noexcept { return __builtin_ceil(x); }
inline double k_min(double a, double b) noexcept { return a < b ? a : b; }
inline double k_max(double a, double b) noexcept { return a > b ? a : b; }
inline double k_clamp(double v, double lo, double hi) noexcept { return v < lo ? lo : (v > hi ? hi : v); }
inline double k_round_js(double x) noexcept { return k_floor(x + 0.5); }
inline double k_sign(double x) noexcept { return x > 0.0 ? 1.0 : (x < 0.0 ? -1.0 : 0.0); }

inline double k_fmod(double x, double y) noexcept {
    if (!k_isfinite(x) || !k_isfinite(y) || y == 0.0) return k_nan();
    const double q = x / y;
    const double t = q >= 0.0 ? k_floor(q) : k_ceil(q);
    return x - t * y;
}

inline double k_ldexp_int(double x, i32 exp) noexcept {
    if (x == 0.0 || !k_isfinite(x)) return x;
    if (exp > 1023) {
        x *= bits_to_f64(static_cast<u64>(1023 + 1023) << 52);
        exp -= 1023;
        if (exp > 1023) return x > 0.0 ? k_inf() : -k_inf();
    } else if (exp < -1022) {
        x *= bits_to_f64(static_cast<u64>(1) << 52);
        exp += 1022;
        if (exp < -1022) return 0.0;
    }
    const u64 scale = static_cast<u64>(exp + 1023) << 52;
    return x * bits_to_f64(scale);
}

inline double k_sin_poly(double x) noexcept {
    // High-accuracy minimax/Taylor on [-pi/4, pi/4]
    const double x2 = x * x;
    return x * (1.0 + x2 * (-1.66666666666666324348e-01
        + x2 * (8.33333333332248946124e-03
        + x2 * (-1.98412698298579493134e-04
        + x2 * (2.75573137070700676789e-06
        + x2 * (-2.50507602534068634195e-08
        + x2 * 1.58969099521155010221e-10))))));
}

inline double k_cos_poly(double x) noexcept {
    const double x2 = x * x;
    return 1.0 + x2 * (-0.5
        + x2 * (4.16666666666666019037e-02
        + x2 * (-1.38888888888741095749e-03
        + x2 * (2.48015872894767294178e-05
        + x2 * (-2.75573143513906633035e-07
        + x2 * (2.08757232129817482790e-09
        + x2 * -1.13596475577881948265e-11))))));
}

inline void k_sincos(double x, double& out_sin, double& out_cos) noexcept {
    if (!k_isfinite(x)) { out_sin = k_nan(); out_cos = k_nan(); return; }
    // Cody-Waite reduction by pi/2
    constexpr double INV_PIO2 = 0.63661977236758134308;
    constexpr double PIO2_HI = 1.57079632673412561417e+00;
    constexpr double PIO2_LO = 6.07710050650619224932e-11;
    const double kf = k_floor(x * INV_PIO2 + 0.5);
    const i64 q = static_cast<i64>(kf);
    const double r = (x - kf * PIO2_HI) - kf * PIO2_LO;
    const double s = k_sin_poly(r);
    const double c = k_cos_poly(r);
    switch (static_cast<u32>(q) & 3u) {
        case 0u: out_sin = s;  out_cos = c;  break;
        case 1u: out_sin = c;  out_cos = -s; break;
        case 2u: out_sin = -s; out_cos = -c; break;
        default: out_sin = -c; out_cos = s;  break;
    }
}

inline double k_sin(double x) noexcept { double s, c; k_sincos(x, s, c); return s; }
inline double k_cos(double x) noexcept { double s, c; k_sincos(x, s, c); return c; }

#if defined(__wasm_simd128__)
inline v128_t k_sincos_lane_x2(v128_t x, bool want_cos) noexcept {
    constexpr double INV_PIO2 = 0.63661977236758134308;
    constexpr double PIO2_HI = 1.57079632673412561417e+00;
    constexpr double PIO2_LO = 6.07710050650619224932e-11;
    const v128_t kf = wasm_f64x2_floor(wasm_f64x2_add(wasm_f64x2_mul(x, wasm_f64x2_splat(INV_PIO2)), wasm_f64x2_splat(0.5)));
    const u32 m0 = static_cast<u32>(static_cast<i64>(wasm_f64x2_extract_lane(kf, 0))) & 3u;
    const u32 m1 = static_cast<u32>(static_cast<i64>(wasm_f64x2_extract_lane(kf, 1))) & 3u;
    const v128_t r = wasm_f64x2_sub(
        wasm_f64x2_sub(x, wasm_f64x2_mul(kf, wasm_f64x2_splat(PIO2_HI))),
        wasm_f64x2_mul(kf, wasm_f64x2_splat(PIO2_LO)));
    const v128_t r2 = wasm_f64x2_mul(r, r);
    v128_t sp = wasm_f64x2_splat(1.58969099521155010221e-10);
    sp = wasm_f64x2_add(wasm_f64x2_splat(-2.50507602534068634195e-08), wasm_f64x2_mul(r2, sp));
    sp = wasm_f64x2_add(wasm_f64x2_splat(2.75573137070700676789e-06), wasm_f64x2_mul(r2, sp));
    sp = wasm_f64x2_add(wasm_f64x2_splat(-1.98412698298579493134e-04), wasm_f64x2_mul(r2, sp));
    sp = wasm_f64x2_add(wasm_f64x2_splat(8.33333333332248946124e-03), wasm_f64x2_mul(r2, sp));
    sp = wasm_f64x2_add(wasm_f64x2_splat(-1.66666666666666324348e-01), wasm_f64x2_mul(r2, sp));
    const v128_t s = wasm_f64x2_mul(r, wasm_f64x2_add(wasm_f64x2_splat(1.0), wasm_f64x2_mul(r2, sp)));

    v128_t cp = wasm_f64x2_splat(-1.13596475577881948265e-11);
    cp = wasm_f64x2_add(wasm_f64x2_splat(2.08757232129817482790e-09), wasm_f64x2_mul(r2, cp));
    cp = wasm_f64x2_add(wasm_f64x2_splat(-2.75573143513906633035e-07), wasm_f64x2_mul(r2, cp));
    cp = wasm_f64x2_add(wasm_f64x2_splat(2.48015872894767294178e-05), wasm_f64x2_mul(r2, cp));
    cp = wasm_f64x2_add(wasm_f64x2_splat(-1.38888888888741095749e-03), wasm_f64x2_mul(r2, cp));
    cp = wasm_f64x2_add(wasm_f64x2_splat(4.16666666666666019037e-02), wasm_f64x2_mul(r2, cp));
    cp = wasm_f64x2_add(wasm_f64x2_splat(-0.5), wasm_f64x2_mul(r2, cp));
    const v128_t c = wasm_f64x2_add(wasm_f64x2_splat(1.0), wasm_f64x2_mul(r2, cp));

    const v128_t sel_mask = wasm_i64x2_make(
        (m0 & 1u) ? -1LL : 0LL,
        (m1 & 1u) ? -1LL : 0LL);
    const v128_t res = want_cos ? wasm_v128_bitselect(s, c, sel_mask) : wasm_v128_bitselect(c, s, sel_mask);
    const u64 n0 = (want_cos ? ((m0 + 1u) & 2u) : (m0 & 2u)) ? 0x8000000000000000ULL : 0ULL;
    const u64 n1 = (want_cos ? ((m1 + 1u) & 2u) : (m1 & 2u)) ? 0x8000000000000000ULL : 0ULL;
    return wasm_v128_xor(res, wasm_i64x2_make(static_cast<i64>(n0), static_cast<i64>(n1)));
}

inline v128_t k_quintic_smoothstep_x2(v128_t r) noexcept {
    const v128_t c = wasm_f64x2_pmax(wasm_f64x2_splat(0.0), wasm_f64x2_pmin(wasm_f64x2_splat(1.0), r));
    const v128_t c2 = wasm_f64x2_mul(c, c);
    return wasm_f64x2_mul(
        wasm_f64x2_mul(c2, c),
        wasm_f64x2_add(wasm_f64x2_mul(c, wasm_f64x2_sub(wasm_f64x2_mul(c, wasm_f64x2_splat(6.0)), wasm_f64x2_splat(15.0))), wasm_f64x2_splat(10.0)));
}
#endif

inline double k_tan(double x) noexcept {
    double s, c;
    k_sincos(x, s, c);
    return c == 0.0 ? k_nan() : s / c;
}

inline double k_exp(double x) noexcept {
    if (k_isnan(x)) return k_nan();
    if (x > 709.782712893384) return k_inf();
    if (x < -745.1332191019412) return 0.0;
    constexpr double INV_LN2 = 1.44269504088896340736;
    constexpr double LN2_HI = 6.93147180369123816490e-01;
    constexpr double LN2_LO = 1.90821492927058770002e-10;
    const double kf = k_floor(x * INV_LN2 + 0.5);
    const i32 k = static_cast<i32>(kf);
    const double r = (x - kf * LN2_HI) - kf * LN2_LO;
    // Degree-11 Taylor/minimax on [-ln2/2, ln2/2] (< 1e-15 error)
    const double p = 1.0 + r * (1.0 + r * (0.5
        + r * (1.66666666666666657415e-01
        + r * (4.16666666666666643537e-02
        + r * (8.33333333333333321769e-03
        + r * (1.38888888888888894193e-03
        + r * (1.98412698412698412698e-04
        + r * (2.48015873015873015873e-05
        + r * (2.75573192239858906526e-06
        + r * (2.75573192239858906526e-07
        + r * 2.50521083854417187751e-08))))))))));
    return k_ldexp_int(p, k);
}

inline double k_log(double x) noexcept {
    if (k_isnan(x) || x < 0.0) return k_nan();
    if (x == 0.0) return -k_inf();
    if (!k_isfinite(x)) return k_inf();
    u64 bits = f64_to_bits(x);
    i32 exp = static_cast<i32>((bits >> 52) & 0x7FFu) - 1023;
    if (exp == -1023) {
        // Subnormal normalization
        x *= bits_to_f64(static_cast<u64>(1023 + 54) << 52);
        bits = f64_to_bits(x);
        exp = static_cast<i32>((bits >> 52) & 0x7FFu) - 1023 - 54;
    }
    double m = bits_to_f64((bits & 0x000FFFFFFFFFFFFFULL) | (1023ULL << 52));
    if (m > 1.4142135623730950488) {
        m *= 0.5;
        exp += 1;
    }
    const double y = (m - 1.0) / (m + 1.0);
    const double y2 = y * y;
    // Odd series on |y| <= (sqrt(2)-1)/(sqrt(2)+1) ~= 0.17157 (< 1e-16 error)
    const double series = y * (2.0 + y2 * (2.0 / 3.0
        + y2 * (2.0 / 5.0
        + y2 * (2.0 / 7.0
        + y2 * (2.0 / 9.0
        + y2 * (2.0 / 11.0
        + y2 * (2.0 / 13.0
        + y2 * (2.0 / 15.0))))))));
    return static_cast<double>(exp) * K_LN2 + series;
}

inline double k_log2(double x) noexcept { return k_log(x) / K_LN2; }
inline double k_log10(double x) noexcept { return k_log(x) / K_LN10; }

inline double k_pow(double a, double b) noexcept {
    if (b == 0.0) return 1.0;
    if (k_isnan(a) || k_isnan(b)) return k_nan();
    if (a == 1.0) return 1.0;
    if (a == 0.0) return b > 0.0 ? 0.0 : k_inf();
    // Exact integer exponents support negative bases cleanly
    const double br = k_floor(b);
    if (b == br && k_abs(b) <= 64.0) {
        i32 n = static_cast<i32>(br);
        bool neg = n < 0;
        u32 e = static_cast<u32>(neg ? -n : n);
        double res = 1.0;
        double base = a;
        while (e > 0u) {
            if (e & 1u) res *= base;
            base *= base;
            e >>= 1u;
        }
        return neg ? (1.0 / res) : res;
    }
    if (a < 0.0) return k_nan();
    return k_exp(b * k_log(a));
}

inline double k_cbrt(double x) noexcept {
    if (x == 0.0 || !k_isfinite(x)) return x;
    return x < 0.0 ? -k_pow(-x, 1.0 / 3.0) : k_pow(x, 1.0 / 3.0);
}

inline double k_atan(double x) noexcept {
    if (k_isnan(x)) return k_nan();
    const bool neg = x < 0.0;
    double ax = neg ? -x : x;
    double offset = 0.0;
    double sign = 1.0;
    if (ax > 2.414213562373095) {
        offset = K_HALF_PI;
        sign = -1.0;
        ax = 1.0 / ax;
    } else if (ax > 0.414213562373095) {
        offset = K_HALF_PI * 0.5;
        ax = (ax - 1.0) / (ax + 1.0);
    }
    const double z2 = ax * ax;
    const double p = ax * (1.0 + z2 * (-3.33333333333329318027e-01
        + z2 * (1.99999999998764832476e-01
        + z2 * (-1.42857142725034663711e-01
        + z2 * (1.11111104054623557880e-01
        + z2 * (-9.09088713343650656196e-02
        + z2 * (7.69187620504482999495e-02
        + z2 * (-6.66107313738753120669e-02
        + z2 * (5.83357013379057348645e-02
        + z2 * -4.97687799461593236017e-02)))))))));
    const double r = offset + sign * p;
    return neg ? -r : r;
}

inline double k_atan2(double y, double x) noexcept {
    if (k_isnan(y) || k_isnan(x)) return k_nan();
    if (x > 0.0) return k_atan(y / x);
    if (x < 0.0) return y >= 0.0 ? k_atan(y / x) + K_PI : k_atan(y / x) - K_PI;
    if (y > 0.0) return K_HALF_PI;
    if (y < 0.0) return -K_HALF_PI;
    return 0.0;
}

inline double k_asin(double x) noexcept {
    if (k_isnan(x) || x < -1.0 || x > 1.0) return k_nan();
    return k_atan2(x, k_sqrt(1.0 - x * x));
}

inline double k_acos(double x) noexcept {
    if (k_isnan(x) || x < -1.0 || x > 1.0) return k_nan();
    return k_atan2(k_sqrt(1.0 - x * x), x);
}

inline double k_sinh(double x) noexcept {
    const double ep = k_exp(x);
    const double em = k_exp(-x);
    return 0.5 * (ep - em);
}

inline double k_cosh(double x) noexcept {
    const double ep = k_exp(x);
    const double em = k_exp(-x);
    return 0.5 * (ep + em);
}

inline double k_tanh(double x) noexcept {
    if (x > 20.0) return 1.0;
    if (x < -20.0) return -1.0;
    const double e2 = k_exp(2.0 * x);
    return (e2 - 1.0) / (e2 + 1.0);
}

inline double k_hypot(double a, double b) noexcept { return k_sqrt(a * a + b * b); }

inline double quintic_smoothstep(double r) noexcept {
    const double c = k_clamp(r, 0.0, 1.0);
    return c * c * c * (c * (c * 6.0 - 15.0) + 10.0);
}

// =============================================================================
// 2. Little-Endian Binary Helpers & FBP1 v1 Encoder
// =============================================================================

inline u16 rd_u16(const u8* p) noexcept {
    return static_cast<u16>(static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8u));
}

inline u32 rd_u32(const u8* p) noexcept {
    return static_cast<u32>(p[0])
         | (static_cast<u32>(p[1]) << 8u)
         | (static_cast<u32>(p[2]) << 16u)
         | (static_cast<u32>(p[3]) << 24u);
}

inline float rd_f32(const u8* p) noexcept {
    const u32 bits = rd_u32(p);
    float f = 0.0f;
    __builtin_memcpy(&f, &bits, 4);
    return f;
}

inline void wr_u16(u8* p, u16 v) noexcept {
    p[0] = static_cast<u8>(v & 0xFFu);
    p[1] = static_cast<u8>((v >> 8u) & 0xFFu);
}

inline void wr_u32(u8* p, u32 v) noexcept {
    p[0] = static_cast<u8>(v & 0xFFu);
    p[1] = static_cast<u8>((v >> 8u) & 0xFFu);
    p[2] = static_cast<u8>((v >> 16u) & 0xFFu);
    p[3] = static_cast<u8>((v >> 24u) & 0xFFu);
}

inline void wr_f32(u8* p, float v) noexcept {
    u32 bits = 0;
    __builtin_memcpy(&bits, &v, 4);
    wr_u32(p, bits);
}

inline u16 quantize_x(double x) noexcept {
    const double c = k_clamp((x - QUANT_MIN_X) / QUANT_SPAN_X, 0.0, 1.0);
    return static_cast<u16>(k_round_js(c * 65535.0));
}

inline u16 quantize_y(double y) noexcept {
    const double c = k_clamp((y - QUANT_MIN_Y) / QUANT_SPAN_Y, 0.0, 1.0);
    return static_cast<u16>(k_round_js(c * 65535.0));
}

struct Vec2 {
    double x;
    double y;
};

struct BackdropCubic {
    double c1x, c1y, c2x, c2y, x, y;
};

struct PackedSubpath {
    double start_x;
    double start_y;
    u32 cubic_offset;
    u32 cubic_count;
};

struct PackedPath {
    u8 opacity_weight;
    u32 subpath_offset;
    u32 subpath_count;
};

struct PackBuilder {
    PackedPath paths[MAX_TOTAL_BEAMS];
    u32 path_count = 0;
    PackedSubpath subpaths[MAX_TOTAL_SUBPATHS];
    u32 subpath_count = 0;
    BackdropCubic cubics[MAX_TOTAL_CUBICS];
    u32 cubic_count = 0;

    void reset() noexcept {
        path_count = 0;
        subpath_count = 0;
        cubic_count = 0;
    }

    i32 encode_fbp1(
        u8 tone,
        u8 intensity,
        u16 mvx, u16 mvy, u16 mvw, u16 mvh,
        u8* out_buf,
        u32 out_cap,
        u32& out_len
    ) const noexcept {
        if (path_count == 0u || path_count > MAX_TOTAL_BEAMS) return STATUS_EMPTY_GEOMETRY;
        if (subpath_count > MAX_TOTAL_SUBPATHS || cubic_count > MAX_TOTAL_CUBICS) return STATUS_BUDGET_EXCEEDED;
        u32 total = FBP1_HEADER_SIZE;
        for (u32 pi = 0; pi < path_count; ++pi) {
            if (paths[pi].subpath_count == 0u || paths[pi].subpath_count > 64u) return STATUS_BUDGET_EXCEEDED;
            total += 2u;
            for (u32 si = 0; si < paths[pi].subpath_count; ++si) {
                const auto& sub = subpaths[paths[pi].subpath_offset + si];
                if (sub.cubic_count == 0u || sub.cubic_count > MAX_CUBICS_PER_SUBPATH) return STATUS_BUDGET_EXCEEDED;
                total += 6u + sub.cubic_count * 12u;
            }
        }
        if (total > FBP1_MAX_BYTES || total > out_cap) return STATUS_PACK_TOO_LARGE;

        wr_u32(out_buf + 0, FBP1_MAGIC);
        out_buf[4] = FBP1_VERSION;
        out_buf[5] = tone == 1u ? 1u : 0u;
        out_buf[6] = intensity < 77u ? 77u : intensity;
        out_buf[7] = 0u;
        wr_u16(out_buf + 8, mvx);
        wr_u16(out_buf + 10, mvy);
        wr_u16(out_buf + 12, mvw);
        wr_u16(out_buf + 14, mvh);
        wr_u16(out_buf + 16, static_cast<u16>(path_count));

        u32 pos = FBP1_HEADER_SIZE;
        for (u32 pi = 0; pi < path_count; ++pi) {
            const auto& path = paths[pi];
            out_buf[pos++] = path.opacity_weight < 1u ? 1u : path.opacity_weight;
            out_buf[pos++] = static_cast<u8>(path.subpath_count);
            for (u32 si = 0; si < path.subpath_count; ++si) {
                const auto& sub = subpaths[path.subpath_offset + si];
                wr_u16(out_buf + pos, static_cast<u16>(sub.cubic_count));
                wr_u16(out_buf + pos + 2, quantize_x(sub.start_x));
                wr_u16(out_buf + pos + 4, quantize_y(sub.start_y));
                pos += 6u;
                for (u32 ci = 0; ci < sub.cubic_count; ++ci) {
                    const auto& c = cubics[sub.cubic_offset + ci];
                    wr_u16(out_buf + pos + 0, quantize_x(c.c1x));
                    wr_u16(out_buf + pos + 2, quantize_y(c.c1y));
                    wr_u16(out_buf + pos + 4, quantize_x(c.c2x));
                    wr_u16(out_buf + pos + 6, quantize_y(c.c2y));
                    wr_u16(out_buf + pos + 8, quantize_x(c.x));
                    wr_u16(out_buf + pos + 10, quantize_y(c.y));
                    pos += 12u;
                }
            }
        }
        out_len = pos;
        return STATUS_OK;
    }
};

// =============================================================================
// 3. Adaptive Cubic Bezier Fitter (Schneider) & Iterative RDP Simplifier
// =============================================================================

inline Vec2 norm_vec(double dx, double dy, double fx, double fy) noexcept {
    const double len = k_sqrt(dx * dx + dy * dy);
    if (len <= 1e-9) return {fx, fy};
    return {dx / len, dy / len};
}

inline Vec2 eval_cubic(Vec2 p0, Vec2 p1, Vec2 p2, Vec2 p3, double u) noexcept {
    const double m = 1.0 - u;
    const double m2 = m * m;
    const double u2 = u * u;
    return {
        m2 * m * p0.x + 3.0 * m2 * u * p1.x + 3.0 * m * u2 * p2.x + u2 * u * p3.x,
        m2 * m * p0.y + 3.0 * m2 * u * p1.y + 3.0 * m * u2 * p2.y + u2 * u * p3.y,
    };
}

inline Vec2 eval_cubic_d1(Vec2 p0, Vec2 p1, Vec2 p2, Vec2 p3, double u) noexcept {
    const double m = 1.0 - u;
    return {
        3.0 * m * m * (p1.x - p0.x) + 6.0 * m * u * (p2.x - p1.x) + 3.0 * u * u * (p3.x - p2.x),
        3.0 * m * m * (p1.y - p0.y) + 6.0 * m * u * (p2.y - p1.y) + 3.0 * u * u * (p3.y - p2.y),
    };
}

inline Vec2 eval_cubic_d2(Vec2 p0, Vec2 p1, Vec2 p2, Vec2 p3, double u) noexcept {
    const double m = 1.0 - u;
    return {
        6.0 * m * (p2.x - 2.0 * p1.x + p0.x) + 6.0 * u * (p3.x - 2.0 * p2.x + p1.x),
        6.0 * m * (p2.y - 2.0 * p1.y + p0.y) + 6.0 * u * (p3.y - 2.0 * p2.y + p1.y),
    };
}

inline Vec2 left_tangent(const Vec2* pts, u32 first, u32 last) noexcept {
    for (u32 i = first + 1u; i <= last; ++i) {
        const double dx = pts[i].x - pts[first].x;
        const double dy = pts[i].y - pts[first].y;
        if (dx * dx + dy * dy > 1e-10) {
            if (i + 1u <= last) {
                const double qx = -3.0 * pts[first].x + 4.0 * pts[i].x - pts[i + 1u].x;
                const double qy = -3.0 * pts[first].y + 4.0 * pts[i].y - pts[i + 1u].y;
                if (qx * dx + qy * dy > 0.0 && qx * qx + qy * qy > 1e-10) {
                    return norm_vec(qx, qy, dx, dy);
                }
            }
            return norm_vec(dx, dy, 0.0, 1.0);
        }
    }
    return {0.0, 1.0};
}

inline Vec2 right_tangent(const Vec2* pts, u32 first, u32 last) noexcept {
    for (i32 i = static_cast<i32>(last) - 1; i >= static_cast<i32>(first); --i) {
        const double dx = pts[i].x - pts[last].x;
        const double dy = pts[i].y - pts[last].y;
        if (dx * dx + dy * dy > 1e-10) {
            if (i - 1 >= static_cast<i32>(first)) {
                const double qx = -3.0 * pts[last].x + 4.0 * pts[i].x - pts[i - 1].x;
                const double qy = -3.0 * pts[last].y + 4.0 * pts[i].y - pts[i - 1].y;
                if (qx * dx + qy * dy > 0.0 && qx * qx + qy * qy > 1e-10) {
                    return norm_vec(qx, qy, dx, dy);
                }
            }
            return norm_vec(dx, dy, 0.0, -1.0);
        }
    }
    return {0.0, -1.0};
}

inline Vec2 center_tangent(const Vec2* pts, u32 c) noexcept {
    const double v1x = pts[c - 1u].x - pts[c].x;
    const double v1y = pts[c - 1u].y - pts[c].y;
    const double v2x = pts[c].x - pts[c + 1u].x;
    const double v2y = pts[c].y - pts[c + 1u].y;
    return norm_vec((v1x + v2x) * 0.5, (v1y + v2y) * 0.5, v1x, v1y);
}

inline void generate_bezier(
    const Vec2* pts, u32 first, u32 last,
    const double* u_prime, Vec2 t1, Vec2 t2,
    Vec2 out_bez[4]
) noexcept {
    const Vec2 p0 = pts[first];
    const Vec2 p3 = pts[last];
    const u32 n = last - first + 1u;
    double c00 = 0.0, c01 = 0.0, c11 = 0.0, x0 = 0.0, x1 = 0.0;
    for (u32 i = 0; i < n; ++i) {
        const double u = u_prime[i];
        const double m = 1.0 - u;
        const double m2 = m * m;
        const double u2 = u * u;
        const double b0 = m2 * m;
        const double b1 = 3.0 * m2 * u;
        const double b2 = 3.0 * m * u2;
        const double b3 = u2 * u;
        const double a1x = t1.x * b1;
        const double a1y = t1.y * b1;
        const double a2x = t2.x * b2;
        const double a2y = t2.y * b2;
        c00 += a1x * a1x + a1y * a1y;
        c01 += a1x * a2x + a1y * a2y;
        c11 += a2x * a2x + a2y * a2y;
        const double b01 = b0 + b1;
        const double b23 = b2 + b3;
        const double tx = pts[first + i].x - (p0.x * b01 + p3.x * b23);
        const double ty = pts[first + i].y - (p0.y * b01 + p3.y * b23);
        x0 += a1x * tx + a1y * ty;
        x1 += a2x * tx + a2y * ty;
    }
    const double det = c00 * c11 - c01 * c01;
    double al = 0.0, ar = 0.0;
    if (k_abs(det) > 1e-12) {
        al = (x0 * c11 - x1 * c01) / det;
        ar = (c00 * x1 - c01 * x0) / det;
    }
    const double seg_len = k_sqrt((p3.x - p0.x) * (p3.x - p0.x) + (p3.y - p0.y) * (p3.y - p0.y));
    const double eps = 1e-6 * seg_len;
    out_bez[0] = p0;
    out_bez[3] = p3;
    if (al < eps || ar < eps || al > seg_len * 2.0 || ar > seg_len * 2.0) {
        const double dist = seg_len / 3.0;
        out_bez[1] = {p0.x + t1.x * dist, p0.y + t1.y * dist};
        out_bez[2] = {p3.x + t2.x * dist, p3.y + t2.y * dist};
    } else {
        out_bez[1] = {p0.x + t1.x * al, p0.y + t1.y * al};
        out_bez[2] = {p3.x + t2.x * ar, p3.y + t2.y * ar};
    }
}

inline void max_error_cubic(
    const Vec2* pts, u32 first, u32 last,
    const Vec2 bez[4], const double* u,
    double& max_dist_sq, u32& split_pt
) noexcept {
    max_dist_sq = 0.0;
    split_pt = (last - first + 1u) / 2u + first;
    const double p0x = bez[0].x, p0y = bez[0].y;
    const double p1x = bez[1].x, p1y = bez[1].y;
    const double p2x = bez[2].x, p2y = bez[2].y;
    const double p3x = bez[3].x, p3y = bez[3].y;
    u32 i = first + 1u;
#if defined(__wasm_simd128__)
    if (i + 1u < last) {
        const v128_t vone = wasm_f64x2_splat(1.0);
        const v128_t vthree = wasm_f64x2_splat(3.0);
        const v128_t vp0x = wasm_f64x2_splat(p0x), vp0y = wasm_f64x2_splat(p0y);
        const v128_t vp1x = wasm_f64x2_splat(p1x), vp1y = wasm_f64x2_splat(p1y);
        const v128_t vp2x = wasm_f64x2_splat(p2x), vp2y = wasm_f64x2_splat(p2y);
        const v128_t vp3x = wasm_f64x2_splat(p3x), vp3y = wasm_f64x2_splat(p3y);
        v128_t vmax = wasm_f64x2_splat(0.0);
        for (; i + 1u < last; i += 2u) {
            const v128_t ui = wasm_v128_load(u + (i - first));
            const v128_t m = wasm_f64x2_sub(vone, ui);
            const v128_t m2 = wasm_f64x2_mul(m, m);
            const v128_t u2 = wasm_f64x2_mul(ui, ui);
            const v128_t b0 = wasm_f64x2_mul(m2, m);
            const v128_t b1 = wasm_f64x2_mul(wasm_f64x2_mul(vthree, m2), ui);
            const v128_t b2 = wasm_f64x2_mul(wasm_f64x2_mul(vthree, m), u2);
            const v128_t b3 = wasm_f64x2_mul(u2, ui);
            const v128_t pa = wasm_v128_load(&pts[i]);
            const v128_t pb = wasm_v128_load(&pts[i + 1u]);
            const v128_t ptx = wasm_i64x2_shuffle(pa, pb, 0, 2);
            const v128_t pty = wasm_i64x2_shuffle(pa, pb, 1, 3);
            const v128_t px = wasm_f64x2_add(
                wasm_f64x2_add(wasm_f64x2_add(wasm_f64x2_mul(b0, vp0x), wasm_f64x2_mul(b1, vp1x)), wasm_f64x2_mul(b2, vp2x)),
                wasm_f64x2_mul(b3, vp3x));
            const v128_t py = wasm_f64x2_add(
                wasm_f64x2_add(wasm_f64x2_add(wasm_f64x2_mul(b0, vp0y), wasm_f64x2_mul(b1, vp1y)), wasm_f64x2_mul(b2, vp2y)),
                wasm_f64x2_mul(b3, vp3y));
            const v128_t dx = wasm_f64x2_sub(px, ptx);
            const v128_t dy = wasm_f64x2_sub(py, pty);
            const v128_t dsq = wasm_f64x2_add(wasm_f64x2_mul(dx, dx), wasm_f64x2_mul(dy, dy));
            if (__builtin_expect(wasm_v128_any_true(wasm_f64x2_ge(dsq, vmax)), 0)) {
                const double d0 = wasm_f64x2_extract_lane(dsq, 0);
                if (d0 >= max_dist_sq) { max_dist_sq = d0; split_pt = i; }
                const double d1 = wasm_f64x2_extract_lane(dsq, 1);
                if (d1 >= max_dist_sq) { max_dist_sq = d1; split_pt = i + 1u; }
                vmax = wasm_f64x2_splat(max_dist_sq);
            }
        }
    }
#endif
    for (; i < last; ++i) {
        const double ui = u[i - first];
        const double m = 1.0 - ui;
        const double m2 = m * m;
        const double u2 = ui * ui;
        const double b0 = m2 * m, b1 = 3.0 * m2 * ui, b2 = 3.0 * m * u2, b3 = u2 * ui;
        const double dx = (b0 * p0x + b1 * p1x + b2 * p2x + b3 * p3x) - pts[i].x;
        const double dy = (b0 * p0y + b1 * p1y + b2 * p2y + b3 * p3y) - pts[i].y;
        const double dsq = dx * dx + dy * dy;
        if (dsq >= max_dist_sq) {
            max_dist_sq = dsq;
            split_pt = i;
        }
    }
}

struct FitScratch {
    double edge_len[4096];
    double u_buf[4096];
    double u_next[4096];
    Vec2 rdp_pts[MAX_CHAIN_VERTS + 4u];
    u8 rdp_keep[MAX_CHAIN_VERTS + 4u];
    u32 rdp_stack[MAX_CHAIN_VERTS * 2u + 8u];
};

inline bool fit_cubic_range(
    const Vec2* pts, u32 first, u32 last,
    Vec2 t1, Vec2 t2, double err_sq,
    u32 depth, FitScratch& sc, PackBuilder& pb
) noexcept {
    if (pb.cubic_count >= MAX_TOTAL_CUBICS) return false;
    const u32 n = last - first + 1u;
    if (n == 2u) {
        const Vec2 p0 = pts[first];
        const Vec2 p3 = pts[last];
        const double dist = sc.edge_len[first] / 3.0;
        pb.cubics[pb.cubic_count++] = {
            p0.x + t1.x * dist, p0.y + t1.y * dist,
            p3.x + t2.x * dist, p3.y + t2.y * dist,
            p3.x, p3.y,
        };
        return true;
    }
    if (n > 4096u) return false;

    // Chord-length parameterization reusing precomputed chain edge lengths
    double* cur_u = sc.u_buf;
    double* nxt_u = sc.u_next;
    cur_u[0] = 0.0;
    for (u32 i = first + 1u; i <= last; ++i) {
        cur_u[i - first] = cur_u[i - first - 1u] + sc.edge_len[i - 1u];
    }
    const double total = cur_u[n - 1u];
    if (total > 1e-9) {
        const double inv = 1.0 / total;
        for (u32 i = 1u; i < n; ++i) cur_u[i] *= inv;
    } else {
        const double inv = 1.0 / static_cast<double>(n - 1u);
        for (u32 i = 1u; i < n; ++i) cur_u[i] = static_cast<double>(i) * inv;
    }

    Vec2 bez[4];
    generate_bezier(pts, first, last, cur_u, t1, t2, bez);
    double max_dsq = 0.0;
    u32 split = first + 1u;
    max_error_cubic(pts, first, last, bez, cur_u, max_dsq, split);

    if (max_dsq < err_sq || depth >= 10u) {
        pb.cubics[pb.cubic_count++] = {bez[1].x, bez[1].y, bez[2].x, bez[2].y, bez[3].x, bez[3].y};
        return true;
    }

    if (max_dsq < err_sq * 4.0) {
        for (u32 iter = 0; iter < 4u; ++iter) {
            nxt_u[0] = 0.0;
            nxt_u[n - 1u] = 1.0;
            const double d10x = bez[1].x - bez[0].x, d10y = bez[1].y - bez[0].y;
            const double d21x = bez[2].x - bez[1].x, d21y = bez[2].y - bez[1].y;
            const double d32x = bez[3].x - bez[2].x, d32y = bez[3].y - bez[2].y;
            const double dd0x = (bez[2].x - 2.0 * bez[1].x) + bez[0].x;
            const double dd0y = (bez[2].y - 2.0 * bez[1].y) + bez[0].y;
            const double dd1x = (bez[3].x - 2.0 * bez[2].x) + bez[1].x;
            const double dd1y = (bez[3].y - 2.0 * bez[2].y) + bez[1].y;
            u32 i = first + 1u;
#if defined(__wasm_simd128__)
            if (i + 1u < last) {
                const v128_t vzero = wasm_f64x2_splat(0.0);
                const v128_t vone = wasm_f64x2_splat(1.0);
                const v128_t vthree = wasm_f64x2_splat(3.0);
                const v128_t vsix = wasm_f64x2_splat(6.0);
                const v128_t veps = wasm_f64x2_splat(1e-12);
                const v128_t vp0x = wasm_f64x2_splat(bez[0].x), vp0y = wasm_f64x2_splat(bez[0].y);
                const v128_t vp1x = wasm_f64x2_splat(bez[1].x), vp1y = wasm_f64x2_splat(bez[1].y);
                const v128_t vp2x = wasm_f64x2_splat(bez[2].x), vp2y = wasm_f64x2_splat(bez[2].y);
                const v128_t vp3x = wasm_f64x2_splat(bez[3].x), vp3y = wasm_f64x2_splat(bez[3].y);
                const v128_t vd10x = wasm_f64x2_splat(d10x), vd10y = wasm_f64x2_splat(d10y);
                const v128_t vd21x = wasm_f64x2_splat(d21x), vd21y = wasm_f64x2_splat(d21y);
                const v128_t vd32x = wasm_f64x2_splat(d32x), vd32y = wasm_f64x2_splat(d32y);
                const v128_t vdd0x = wasm_f64x2_splat(dd0x), vdd0y = wasm_f64x2_splat(dd0y);
                const v128_t vdd1x = wasm_f64x2_splat(dd1x), vdd1y = wasm_f64x2_splat(dd1y);
                for (; i + 1u < last; i += 2u) {
                    const v128_t ui = wasm_v128_load(cur_u + (i - first));
                    const v128_t m = wasm_f64x2_sub(vone, ui);
                    const v128_t m2 = wasm_f64x2_mul(m, m);
                    const v128_t u2 = wasm_f64x2_mul(ui, ui);
                    const v128_t b0 = wasm_f64x2_mul(m2, m);
                    const v128_t b1 = wasm_f64x2_mul(wasm_f64x2_mul(vthree, m2), ui);
                    const v128_t b2 = wasm_f64x2_mul(wasm_f64x2_mul(vthree, m), u2);
                    const v128_t b3 = wasm_f64x2_mul(u2, ui);
                    const v128_t qx = wasm_f64x2_add(
                        wasm_f64x2_add(wasm_f64x2_add(wasm_f64x2_mul(b0, vp0x), wasm_f64x2_mul(b1, vp1x)), wasm_f64x2_mul(b2, vp2x)),
                        wasm_f64x2_mul(b3, vp3x));
                    const v128_t qy = wasm_f64x2_add(
                        wasm_f64x2_add(wasm_f64x2_add(wasm_f64x2_mul(b0, vp0y), wasm_f64x2_mul(b1, vp1y)), wasm_f64x2_mul(b2, vp2y)),
                        wasm_f64x2_mul(b3, vp3y));
                    const v128_t c3m2 = wasm_f64x2_mul(wasm_f64x2_mul(vthree, m), m);
                    const v128_t c6mu = wasm_f64x2_mul(wasm_f64x2_mul(vsix, m), ui);
                    const v128_t c3u2 = wasm_f64x2_mul(wasm_f64x2_mul(vthree, ui), ui);
                    const v128_t q1x = wasm_f64x2_add(wasm_f64x2_add(wasm_f64x2_mul(c3m2, vd10x), wasm_f64x2_mul(c6mu, vd21x)), wasm_f64x2_mul(c3u2, vd32x));
                    const v128_t q1y = wasm_f64x2_add(wasm_f64x2_add(wasm_f64x2_mul(c3m2, vd10y), wasm_f64x2_mul(c6mu, vd21y)), wasm_f64x2_mul(c3u2, vd32y));
                    const v128_t c6m = wasm_f64x2_mul(vsix, m);
                    const v128_t c6u = wasm_f64x2_mul(vsix, ui);
                    const v128_t q2x = wasm_f64x2_add(wasm_f64x2_mul(c6m, vdd0x), wasm_f64x2_mul(c6u, vdd1x));
                    const v128_t q2y = wasm_f64x2_add(wasm_f64x2_mul(c6m, vdd0y), wasm_f64x2_mul(c6u, vdd1y));
                    const v128_t pa = wasm_v128_load(&pts[i]);
                    const v128_t pb = wasm_v128_load(&pts[i + 1u]);
                    const v128_t dx = wasm_f64x2_sub(qx, wasm_i64x2_shuffle(pa, pb, 0, 2));
                    const v128_t dy = wasm_f64x2_sub(qy, wasm_i64x2_shuffle(pa, pb, 1, 3));
                    const v128_t num = wasm_f64x2_add(wasm_f64x2_mul(dx, q1x), wasm_f64x2_mul(dy, q1y));
                    const v128_t den = wasm_f64x2_add(
                        wasm_f64x2_add(wasm_f64x2_add(wasm_f64x2_mul(q1x, q1x), wasm_f64x2_mul(q1y, q1y)), wasm_f64x2_mul(dx, q2x)),
                        wasm_f64x2_mul(dy, q2y));
                    const v128_t valid = wasm_f64x2_gt(wasm_f64x2_abs(den), veps);
                    const v128_t safe_den = wasm_v128_bitselect(den, vone, valid);
                    const v128_t upd = wasm_f64x2_pmax(vzero, wasm_f64x2_pmin(vone, wasm_f64x2_sub(ui, wasm_f64x2_div(num, safe_den))));
                    wasm_v128_store(nxt_u + (i - first), wasm_v128_bitselect(upd, ui, valid));
                }
            }
#endif
            for (; i < last; ++i) {
                const double ui = cur_u[i - first];
                const double m = 1.0 - ui;
                const double m2 = m * m;
                const double u2 = ui * ui;
                const double qx = m2 * m * bez[0].x + 3.0 * m2 * ui * bez[1].x + 3.0 * m * u2 * bez[2].x + u2 * ui * bez[3].x;
                const double qy = m2 * m * bez[0].y + 3.0 * m2 * ui * bez[1].y + 3.0 * m * u2 * bez[2].y + u2 * ui * bez[3].y;
                const double c3m2 = 3.0 * m * m, c6mu = 6.0 * m * ui, c3u2 = 3.0 * ui * ui;
                const double q1x = c3m2 * d10x + c6mu * d21x + c3u2 * d32x;
                const double q1y = c3m2 * d10y + c6mu * d21y + c3u2 * d32y;
                const double c6m = 6.0 * m, c6u = 6.0 * ui;
                const double q2x = c6m * dd0x + c6u * dd1x;
                const double q2y = c6m * dd0y + c6u * dd1y;
                const double dx = qx - pts[i].x;
                const double dy = qy - pts[i].y;
                const double num = dx * q1x + dy * q1y;
                const double den = q1x * q1x + q1y * q1y + dx * q2x + dy * q2y;
                nxt_u[i - first] = k_abs(den) > 1e-12 ? k_clamp(ui - num / den, 0.0, 1.0) : ui;
            }
            double* tmp = cur_u;
            cur_u = nxt_u;
            nxt_u = tmp;
            generate_bezier(pts, first, last, cur_u, t1, t2, bez);
            max_error_cubic(pts, first, last, bez, cur_u, max_dsq, split);
            if (max_dsq < err_sq) {
                pb.cubics[pb.cubic_count++] = {bez[1].x, bez[1].y, bez[2].x, bez[2].y, bez[3].x, bez[3].y};
                return true;
            }
        }
    }

    if (split <= first) split = first + 1u;
    if (split >= last) split = last - 1u;
    const Vec2 tc = center_tangent(pts, split);
    if (!fit_cubic_range(pts, first, split, t1, tc, err_sq, depth + 1u, sc, pb)) return false;
    return fit_cubic_range(pts, split, last, {-tc.x, -tc.y}, t2, err_sq, depth + 1u, sc, pb);
}

inline bool fit_smooth_chain(const Vec2* pts, u32 count, double tol, FitScratch& sc, PackBuilder& pb) noexcept {
    if (count < 2u) return true;
    if (count > 4096u) return false;
    for (u32 i = 0u; i + 1u < count; ++i) {
        const double dx = pts[i + 1u].x - pts[i].x;
        const double dy = pts[i + 1u].y - pts[i].y;
        sc.edge_len[i] = k_sqrt(dx * dx + dy * dy);
    }
    const Vec2 t1 = left_tangent(pts, 0u, count - 1u);
    const Vec2 t2 = right_tangent(pts, 0u, count - 1u);
    return fit_cubic_range(pts, 0u, count - 1u, t1, t2, tol * tol, 0u, sc, pb);
}

inline u32 simplify_span_rdp(const Vec2* pts, u32 n, double eps, FitScratch& sc) noexcept {
    if (n <= 2u || eps <= 0.0 || n > MAX_CHAIN_VERTS + 2u) {
        const u32 lim = n < MAX_CHAIN_VERTS + 2u ? n : (MAX_CHAIN_VERTS + 2u);
        for (u32 i = 0; i < lim; ++i) sc.rdp_pts[i] = pts[i];
        return lim;
    }
    const double eps_sq = eps * eps;
    for (u32 i = 0; i < n; ++i) sc.rdp_keep[i] = 0u;
    sc.rdp_keep[0] = 1u;
    sc.rdp_keep[n - 1u] = 1u;
    u32 sp = 0;
    sc.rdp_stack[sp++] = 0u;
    sc.rdp_stack[sp++] = n - 1u;
    while (sp >= 2u) {
        const u32 end = sc.rdp_stack[--sp];
        const u32 start = sc.rdp_stack[--sp];
        if (end <= start + 1u) continue;
        const double ax = pts[start].x;
        const double ay = pts[start].y;
        const double abx = pts[end].x - ax;
        const double aby = pts[end].y - ay;
        const double ab_len_sq = abx * abx + aby * aby;
        double max_dsq = 0.0;
        u32 split = 0u;
        bool found = false;
        if (ab_len_sq <= 1e-9) {
            for (u32 i = start + 1u; i < end; ++i) {
                const double pax = pts[i].x - ax;
                const double pay = pts[i].y - ay;
                const double dsq = pax * pax + pay * pay;
                if (dsq > max_dsq) {
                    max_dsq = dsq;
                    split = i;
                    found = true;
                }
            }
        } else {
            double max_csq = 0.0;
            for (u32 i = start + 1u; i < end; ++i) {
                const double pax = pts[i].x - ax;
                const double pay = pts[i].y - ay;
                const double cross = pax * aby - pay * abx;
                const double csq = cross * cross;
                if (csq > max_csq) {
                    max_csq = csq;
                    split = i;
                    found = true;
                }
            }
            if (found) max_dsq = max_csq / ab_len_sq;
        }
        if (found && max_dsq > eps_sq && sp + 4u <= MAX_CHAIN_VERTS * 2u + 8u) {
            sc.rdp_keep[split] = 1u;
            sc.rdp_stack[sp++] = start;
            sc.rdp_stack[sp++] = split;
            sc.rdp_stack[sp++] = split;
            sc.rdp_stack[sp++] = end;
        }
    }
    u32 out_n = 0;
    for (u32 i = 0; i < n; ++i) {
        if (sc.rdp_keep[i]) sc.rdp_pts[out_n++] = pts[i];
    }
    return out_n;
}

// =============================================================================
// 4. Non-Destructive Sculpt Studio Engine (Zero-GC Flat Mesh Pools)
// =============================================================================

struct SculptVert {
    float x;
    float y;
    u32 corner; // 0 = smooth, 1 = sharp C^0 corner
};

struct SculptChainDesc {
    u32 vert_offset;
    u32 vert_count;
};

struct SculptBeamDesc {
    float opacity_weight;
    u32 chain_offset;
    u32 chain_count;
};

struct SculptMesh {
    SculptBeamDesc beams[MAX_SCULPT_BEAMS];
    u32 beam_count = 0;
    SculptChainDesc chains[MAX_SCULPT_CHAINS];
    u32 chain_count = 0;
    SculptVert verts[MAX_SCULPT_VERTS];
    u32 vert_count = 0;

    void copy_from(const SculptMesh& src) noexcept {
        beam_count = src.beam_count;
        chain_count = src.chain_count;
        vert_count = src.vert_count;
        if (beam_count > 0u) __builtin_memcpy(beams, src.beams, beam_count * sizeof(SculptBeamDesc));
        if (chain_count > 0u) __builtin_memcpy(chains, src.chains, chain_count * sizeof(SculptChainDesc));
        if (vert_count > 0u) __builtin_memcpy(verts, src.verts, vert_count * sizeof(SculptVert));
    }
};

struct SculptOpData {
    u8 kind;     // 0=push, 1=pinch, 2=fold, 3=slice, 4=ripple, 5=void
    u8 mirror;
    u16 pt_count;
    double p0, p1, p2, p3, p4, p5, p6, p7;
    Vec2 pts[MAX_SCULPT_STROKE_PTS];
};

struct SculptDocHeader {
    u8 skeleton; // 0=dual-vertical, 1=dual-arc, 2=right-wing, 3=diagonal-rain
    u8 lines_per_wing;
    u8 spacing;  // 0=even, 1=inner-dense, 2=outer-dense, 3=center-dense
    u8 fade;     // 0=center-solid, 1=inner-fade, 2=outer-fade, 3=uniform
    u8 tone;
    u8 mirror_default;
    u16 op_count;
    double wing_width;
    double wing_margin;
    double intensity;
    double tolerance;
    u16 mvx, mvy, mvw, mvh;
};

inline double clamp_x(double x) noexcept { return k_clamp(x, SAFE_X_MIN, SAFE_X_MAX); }
inline double clamp_y(double y) noexcept { return k_clamp(y, SAFE_Y_MIN, SAFE_Y_MAX); }

inline double quintic_falloff_inv(double dist, double inv_r) noexcept {
    const double q = 1.0 - dist * inv_r;
    if (q <= 0.0) return 0.0;
    return q * q * q * (q * (q * 6.0 - 15.0) + 10.0);
}

inline double remap_spacing(double w, u8 spacing) noexcept {
    const double c = k_clamp(w, 0.0, 1.0);
    switch (spacing) {
        case 1u: return k_pow(c, 1.65);
        case 2u: return 1.0 - k_pow(1.0 - c, 1.65);
        case 3u: {
            const double s = 2.0 * c - 1.0;
            return 0.5 + 0.5 * k_sign(s) * k_pow(k_abs(s), 1.65);
        }
        default: return c;
    }
}

inline double compute_fade_weight(double w, u8 fade) noexcept {
    const double c = k_clamp(w, 0.0, 1.0);
    switch (fade) {
        case 1u: return 0.24 + 0.76 * c;
        case 2u: return 0.24 + 0.76 * (1.0 - c);
        case 3u: return 0.85;
        default: return 0.34 + 0.66 * (1.0 - k_abs(2.0 * c - 1.0));
    }
}

struct Aabb {
    double min_x, max_x, min_y, max_y;
};

inline Aabb pts_aabb(const Vec2* pts, u32 n, double pad) noexcept {
    Aabb b{1e30, -1e30, 1e30, -1e30};
    for (u32 i = 0; i < n; ++i) {
        if (pts[i].x < b.min_x) b.min_x = pts[i].x;
        if (pts[i].x > b.max_x) b.max_x = pts[i].x;
        if (pts[i].y < b.min_y) b.min_y = pts[i].y;
        if (pts[i].y > b.max_y) b.max_y = pts[i].y;
    }
    b.min_x -= pad; b.max_x += pad; b.min_y -= pad; b.max_y += pad;
    return b;
}

inline bool chain_hits_aabb(const SculptVert* v, u32 n, const Aabb& box) noexcept {
    if (n == 0u) return false;
    float lx = 1e30f, hx = -1e30f, ly = 1e30f, hy = -1e30f;
    u32 i = 0;
#if defined(__wasm_simd128__)
    if (n >= 2u) {
        v128_t vmin = wasm_f32x4_splat(1e30f);
        v128_t vmax = wasm_f32x4_splat(-1e30f);
        for (; i + 1u < n; i += 2u) {
            const v128_t cur = wasm_f32x4_make(v[i].x, v[i].y, v[i + 1u].x, v[i + 1u].y);
            vmin = wasm_f32x4_pmin(vmin, cur);
            vmax = wasm_f32x4_pmax(vmax, cur);
        }
        const float min_x0 = wasm_f32x4_extract_lane(vmin, 0);
        const float min_y0 = wasm_f32x4_extract_lane(vmin, 1);
        const float min_x1 = wasm_f32x4_extract_lane(vmin, 2);
        const float min_y1 = wasm_f32x4_extract_lane(vmin, 3);
        const float max_x0 = wasm_f32x4_extract_lane(vmax, 0);
        const float max_y0 = wasm_f32x4_extract_lane(vmax, 1);
        const float max_x1 = wasm_f32x4_extract_lane(vmax, 2);
        const float max_y1 = wasm_f32x4_extract_lane(vmax, 3);
        lx = min_x0 < min_x1 ? min_x0 : min_x1;
        ly = min_y0 < min_y1 ? min_y0 : min_y1;
        hx = max_x0 > max_x1 ? max_x0 : max_x1;
        hy = max_y0 > max_y1 ? max_y0 : max_y1;
    }
#endif
    for (; i < n; ++i) {
        const float x = v[i].x, y = v[i].y;
        if (x < lx) lx = x;
        if (x > hx) hx = x;
        if (y < ly) ly = y;
        if (y > hy) hy = y;
    }
    return static_cast<double>(hx) >= box.min_x
        && static_cast<double>(lx) <= box.max_x
        && static_cast<double>(hy) >= box.min_y
        && static_cast<double>(ly) <= box.max_y;
}

struct PolySegSoA {
    double ax[MAX_SCULPT_STROKE_PTS];
    double ay[MAX_SCULPT_STROKE_PTS];
    double abx[MAX_SCULPT_STROKE_PTS];
    double aby[MAX_SCULPT_STROKE_PTS];
    double inv_len_sq[MAX_SCULPT_STROKE_PTS];
};

inline u32 precompute_segs(const Vec2* pts, u32 n, PolySegSoA& out) noexcept {
    if (n < 2u) return 0u;
    const u32 m = n - 1u;
    for (u32 i = 0; i < m; ++i) {
        const double ax = pts[i].x, ay = pts[i].y;
        const double abx = pts[i + 1u].x - ax;
        const double aby = pts[i + 1u].y - ay;
        const double lsq = abx * abx + aby * aby;
        out.ax[i] = ax;
        out.ay[i] = ay;
        out.abx[i] = abx;
        out.aby[i] = aby;
        out.inv_len_sq[i] = lsq > 1e-9 ? (1.0 / lsq) : 0.0;
    }
    return m;
}

inline double dist_sq_poly(double px, double py, const Vec2* pts, u32 n, const PolySegSoA& segs, u32 n_segs) noexcept {
    if (n_segs == 0u) {
        if (n == 0u) return 1e30;
        const double dx = px - pts[0].x, dy = py - pts[0].y;
        return dx * dx + dy * dy;
    }
    double best = 1e30;
    u32 i = 0;
#if defined(__wasm_simd128__)
    if (n_segs >= 2u) {
        const v128_t vpx = wasm_f64x2_splat(px);
        const v128_t vpy = wasm_f64x2_splat(py);
        const v128_t vzero = wasm_f64x2_splat(0.0);
        const v128_t vone = wasm_f64x2_splat(1.0);
        v128_t vbest = wasm_f64x2_splat(1e30);
        for (; i + 1u < n_segs; i += 2u) {
            const v128_t pax = wasm_f64x2_sub(vpx, wasm_v128_load(segs.ax + i));
            const v128_t pay = wasm_f64x2_sub(vpy, wasm_v128_load(segs.ay + i));
            const v128_t abx = wasm_v128_load(segs.abx + i);
            const v128_t aby = wasm_v128_load(segs.aby + i);
            const v128_t inv = wasm_v128_load(segs.inv_len_sq + i);
            const v128_t dot = wasm_f64x2_add(wasm_f64x2_mul(pax, abx), wasm_f64x2_mul(pay, aby));
            const v128_t t = wasm_f64x2_pmax(vzero, wasm_f64x2_pmin(vone, wasm_f64x2_mul(dot, inv)));
            const v128_t dx = wasm_f64x2_sub(pax, wasm_f64x2_mul(abx, t));
            const v128_t dy = wasm_f64x2_sub(pay, wasm_f64x2_mul(aby, t));
            const v128_t dsq = wasm_f64x2_add(wasm_f64x2_mul(dx, dx), wasm_f64x2_mul(dy, dy));
            vbest = wasm_f64x2_pmin(vbest, dsq);
        }
        const double b0 = wasm_f64x2_extract_lane(vbest, 0);
        const double b1 = wasm_f64x2_extract_lane(vbest, 1);
        best = b0 < b1 ? b0 : b1;
    }
#endif
    for (; i < n_segs; ++i) {
        const double pax = px - segs.ax[i], pay = py - segs.ay[i];
        const double abx = segs.abx[i], aby = segs.aby[i];
        const double inv = segs.inv_len_sq[i];
        double dx, dy;
        if (inv == 0.0) {
            dx = pax; dy = pay;
        } else {
            double t = (pax * abx + pay * aby) * inv;
            if (t < 0.0) t = 0.0;
            else if (t > 1.0) t = 1.0;
            dx = pax - abx * t;
            dy = pay - aby * t;
        }
        const double dsq = dx * dx + dy * dy;
        if (dsq < best) best = dsq;
    }
    return best;
}

inline void generate_base_mesh(const SculptDocHeader& hdr, SculptMesh& mesh) noexcept {
    mesh.beam_count = 0;
    mesh.chain_count = 0;
    mesh.vert_count = 0;
    const u32 count = static_cast<u32>(k_clamp(static_cast<double>(hdr.lines_per_wing), 3.0, 24.0));
    const double wing_w = k_clamp(hdr.wing_width, 60.0, 320.0);
    const double wing_m = k_clamp(hdr.wing_margin, 30.0, 260.0);
    const double left_cx = k_clamp(wing_m + wing_w * 0.5, 50.0, 385.0);
    const double right_cx = LOGICAL_WIDTH - left_cx;

    struct Wing { double side; double cx; };
    Wing wings[2];
    u32 wing_n = 0;
    if (hdr.skeleton == 2u) {
        wings[wing_n++] = {1.0, right_cx};
    } else {
        wings[wing_n++] = {-1.0, left_cx};
        wings[wing_n++] = {1.0, right_cx};
    }

    for (u32 wi = 0; wi < wing_n; ++wi) {
        const double side = wings[wi].side;
        const double cx = wings[wi].cx;
        for (u32 i = 0; i < count; ++i) {
            if (mesh.beam_count >= MAX_SCULPT_BEAMS || mesh.chain_count >= MAX_SCULPT_CHAINS) break;
            if (mesh.vert_count + BASE_SCULPT_SAMPLES + 1u > MAX_SCULPT_VERTS) break;
            const double raw_w = count > 1u ? static_cast<double>(i) / static_cast<double>(count - 1u) : 0.5;
            const double w = remap_spacing(raw_w, hdr.spacing);
            const double op_w = compute_fade_weight(raw_w, hdr.fade);
            const double base_x = cx + side * (w - 0.5) * wing_w;

            const u32 v_off = mesh.vert_count;
            for (u32 k = 0; k <= BASE_SCULPT_SAMPLES; ++k) {
                const double t = static_cast<double>(k) / static_cast<double>(BASE_SCULPT_SAMPLES);
                const double y = 16.0 + t * (LOGICAL_HEIGHT - 32.0);
                double x = base_x;
                if (hdr.skeleton == 1u) {
                    const double bow = k_sin(t * K_PI) * (46.0 + 34.0 * w);
                    x = base_x + side * bow - side * 24.0;
                } else if (hdr.skeleton == 3u) {
                    const double slant = (t - 0.5) * (135.0 + 30.0 * w);
                    x = base_x + side * slant;
                }
                mesh.verts[mesh.vert_count++] = {static_cast<float>(clamp_x(x)), static_cast<float>(clamp_y(y)), 0u};
            }
            const u32 c_idx = mesh.chain_count++;
            mesh.chains[c_idx] = {v_off, BASE_SCULPT_SAMPLES + 1u};
            mesh.beams[mesh.beam_count++] = {static_cast<float>(op_w), c_idx, 1u};
        }
    }
}

inline SculptOpData mirror_sculpt_op(const SculptOpData& op) noexcept {
    SculptOpData m = op;
    m.mirror = 0u;
    if (op.kind == 2u || op.kind == 3u) {
        m.p0 = LOGICAL_WIDTH - op.p0; // x1
        m.p2 = LOGICAL_WIDTH - op.p2; // x2
        m.p4 = -op.p4;                // shiftX
    } else {
        for (u32 i = 0; i < op.pt_count; ++i) {
            m.pts[i].x = LOGICAL_WIDTH - op.pts[i].x;
        }
    }
    return m;
}

inline void apply_push(SculptMesh& mesh, const SculptOpData& op) noexcept {
    if (op.pt_count < 2u) return;
    const double r = k_clamp(op.p0, 30.0, 360.0);
    const double r_sq = r * r;
    const double inv_r = 1.0 / r;
    const double strength = k_clamp(op.p1, 0.1, 1.5);
    const Aabb box = pts_aabb(op.pts, op.pt_count, r + 48.0);

    double scx[640], scy[640], sdx[640], sdy[640];
    u32 n_steps = 0;
    const double max_step = k_max(10.0, r * 0.24);
    for (u32 i = 0; i + 1u < op.pt_count; ++i) {
        const double dx = op.pts[i + 1u].x - op.pts[i].x;
        const double dy = op.pts[i + 1u].y - op.pts[i].y;
        const double dist = k_sqrt(dx * dx + dy * dy);
        if (dist < 0.5) continue;
        u32 n_sub = static_cast<u32>(k_ceil(dist / max_step));
        if (n_sub < 1u) n_sub = 1u;
        if (n_sub > 10u) n_sub = 10u;
        const double scale = (strength * 0.72) / static_cast<double>(n_sub);
        const double dxs = dx * scale;
        const double dys = dy * scale;
        for (u32 s = 0; s < n_sub && n_steps < 640u; ++s) {
            const double f = (static_cast<double>(s) + 0.5) / static_cast<double>(n_sub);
            scx[n_steps] = op.pts[i].x + dx * f;
            scy[n_steps] = op.pts[i].y + dy * f;
            sdx[n_steps] = dxs;
            sdy[n_steps] = dys;
            ++n_steps;
        }
    }
    if (n_steps == 0u) return;

    for (u32 ci = 0; ci < mesh.chain_count; ++ci) {
        auto* v = mesh.verts + mesh.chains[ci].vert_offset;
        const u32 n = mesh.chains[ci].vert_count;
        if (!chain_hits_aabb(v, n, box)) continue;
#if defined(__wasm_simd128__)
        u32 hit_idx[MAX_CHAIN_VERTS];
        double hx[MAX_CHAIN_VERTS], hy[MAX_CHAIN_VERTS];
        u32 nh = 0;
        for (u32 i = 0; i < n; ++i) {
            const double x = v[i].x, y = v[i].y;
            if (x < box.min_x || x > box.max_x || y < box.min_y || y > box.max_y) continue;
            hit_idx[nh] = i;
            hx[nh] = x;
            hy[nh] = y;
            ++nh;
        }
        const v128_t vr_sq = wasm_f64x2_splat(r_sq);
        const v128_t vinv_r = wasm_f64x2_splat(inv_r);
        const v128_t vzero = wasm_f64x2_splat(0.0);
        const v128_t vone = wasm_f64x2_splat(1.0);
        const v128_t vsix = wasm_f64x2_splat(6.0);
        const v128_t vfifteen = wasm_f64x2_splat(15.0);
        const v128_t vten = wasm_f64x2_splat(10.0);
        const v128_t vxmin = wasm_f64x2_splat(SAFE_X_MIN);
        const v128_t vxmax = wasm_f64x2_splat(SAFE_X_MAX);
        const v128_t vymin = wasm_f64x2_splat(SAFE_Y_MIN);
        const v128_t vymax = wasm_f64x2_splat(SAFE_Y_MAX);
        u32 j = 0;
        for (; j + 3u < nh; j += 4u) {
            v128_t vx0 = wasm_v128_load(hx + j);
            v128_t vy0 = wasm_v128_load(hy + j);
            v128_t vx1 = wasm_v128_load(hx + j + 2u);
            v128_t vy1 = wasm_v128_load(hy + j + 2u);
            for (u32 s = 0; s < n_steps; ++s) {
                const v128_t vcx = wasm_f64x2_splat(scx[s]);
                const v128_t vcy = wasm_f64x2_splat(scy[s]);
                const v128_t rx0 = wasm_f64x2_sub(vx0, vcx);
                const v128_t ry0 = wasm_f64x2_sub(vy0, vcy);
                const v128_t dsq0 = wasm_f64x2_add(wasm_f64x2_mul(rx0, rx0), wasm_f64x2_mul(ry0, ry0));
                const v128_t m0 = wasm_f64x2_lt(dsq0, vr_sq);
                const v128_t rx1 = wasm_f64x2_sub(vx1, vcx);
                const v128_t ry1 = wasm_f64x2_sub(vy1, vcy);
                const v128_t dsq1 = wasm_f64x2_add(wasm_f64x2_mul(rx1, rx1), wasm_f64x2_mul(ry1, ry1));
                const v128_t m1 = wasm_f64x2_lt(dsq1, vr_sq);
                if (!wasm_v128_any_true(wasm_v128_or(m0, m1))) continue;
                const v128_t vdx = wasm_f64x2_splat(sdx[s]);
                const v128_t vdy = wasm_f64x2_splat(sdy[s]);
                if (wasm_v128_any_true(m0)) {
                    const v128_t q = wasm_f64x2_sub(vone, wasm_f64x2_mul(wasm_f64x2_sqrt(dsq0), vinv_r));
                    const v128_t act = wasm_v128_and(m0, wasm_f64x2_gt(q, vzero));
                    if (wasm_v128_any_true(act)) {
                        const v128_t q2 = wasm_f64x2_mul(q, q);
                        const v128_t w = wasm_f64x2_mul(
                            wasm_f64x2_mul(q2, q),
                            wasm_f64x2_add(wasm_f64x2_mul(q, wasm_f64x2_sub(wasm_f64x2_mul(q, vsix), vfifteen)), vten));
                        const v128_t act2 = wasm_v128_and(act, wasm_f64x2_gt(w, vzero));
                        vx0 = wasm_v128_bitselect(wasm_f64x2_add(vx0, wasm_f64x2_mul(vdx, w)), vx0, act2);
                        vy0 = wasm_v128_bitselect(wasm_f64x2_add(vy0, wasm_f64x2_mul(vdy, w)), vy0, act2);
                    }
                }
                if (wasm_v128_any_true(m1)) {
                    const v128_t q = wasm_f64x2_sub(vone, wasm_f64x2_mul(wasm_f64x2_sqrt(dsq1), vinv_r));
                    const v128_t act = wasm_v128_and(m1, wasm_f64x2_gt(q, vzero));
                    if (wasm_v128_any_true(act)) {
                        const v128_t q2 = wasm_f64x2_mul(q, q);
                        const v128_t w = wasm_f64x2_mul(
                            wasm_f64x2_mul(q2, q),
                            wasm_f64x2_add(wasm_f64x2_mul(q, wasm_f64x2_sub(wasm_f64x2_mul(q, vsix), vfifteen)), vten));
                        const v128_t act2 = wasm_v128_and(act, wasm_f64x2_gt(w, vzero));
                        vx1 = wasm_v128_bitselect(wasm_f64x2_add(vx1, wasm_f64x2_mul(vdx, w)), vx1, act2);
                        vy1 = wasm_v128_bitselect(wasm_f64x2_add(vy1, wasm_f64x2_mul(vdy, w)), vy1, act2);
                    }
                }
            }
            vx0 = wasm_f64x2_pmax(vxmin, wasm_f64x2_pmin(vxmax, vx0));
            vy0 = wasm_f64x2_pmax(vymin, wasm_f64x2_pmin(vymax, vy0));
            vx1 = wasm_f64x2_pmax(vxmin, wasm_f64x2_pmin(vxmax, vx1));
            vy1 = wasm_f64x2_pmax(vymin, wasm_f64x2_pmin(vymax, vy1));
            v[hit_idx[j]].x = static_cast<float>(wasm_f64x2_extract_lane(vx0, 0));
            v[hit_idx[j]].y = static_cast<float>(wasm_f64x2_extract_lane(vy0, 0));
            v[hit_idx[j + 1u]].x = static_cast<float>(wasm_f64x2_extract_lane(vx0, 1));
            v[hit_idx[j + 1u]].y = static_cast<float>(wasm_f64x2_extract_lane(vy0, 1));
            v[hit_idx[j + 2u]].x = static_cast<float>(wasm_f64x2_extract_lane(vx1, 0));
            v[hit_idx[j + 2u]].y = static_cast<float>(wasm_f64x2_extract_lane(vy1, 0));
            v[hit_idx[j + 3u]].x = static_cast<float>(wasm_f64x2_extract_lane(vx1, 1));
            v[hit_idx[j + 3u]].y = static_cast<float>(wasm_f64x2_extract_lane(vy1, 1));
        }
        for (; j + 1u < nh; j += 2u) {
            v128_t vx0 = wasm_v128_load(hx + j);
            v128_t vy0 = wasm_v128_load(hy + j);
            for (u32 s = 0; s < n_steps; ++s) {
                const v128_t rx0 = wasm_f64x2_sub(vx0, wasm_f64x2_splat(scx[s]));
                const v128_t ry0 = wasm_f64x2_sub(vy0, wasm_f64x2_splat(scy[s]));
                const v128_t dsq0 = wasm_f64x2_add(wasm_f64x2_mul(rx0, rx0), wasm_f64x2_mul(ry0, ry0));
                const v128_t m0 = wasm_f64x2_lt(dsq0, vr_sq);
                if (!wasm_v128_any_true(m0)) continue;
                const v128_t q = wasm_f64x2_sub(vone, wasm_f64x2_mul(wasm_f64x2_sqrt(dsq0), vinv_r));
                const v128_t act = wasm_v128_and(m0, wasm_f64x2_gt(q, vzero));
                if (wasm_v128_any_true(act)) {
                    const v128_t q2 = wasm_f64x2_mul(q, q);
                    const v128_t w = wasm_f64x2_mul(
                        wasm_f64x2_mul(q2, q),
                        wasm_f64x2_add(wasm_f64x2_mul(q, wasm_f64x2_sub(wasm_f64x2_mul(q, vsix), vfifteen)), vten));
                    const v128_t act2 = wasm_v128_and(act, wasm_f64x2_gt(w, vzero));
                    vx0 = wasm_v128_bitselect(wasm_f64x2_add(vx0, wasm_f64x2_mul(wasm_f64x2_splat(sdx[s]), w)), vx0, act2);
                    vy0 = wasm_v128_bitselect(wasm_f64x2_add(vy0, wasm_f64x2_mul(wasm_f64x2_splat(sdy[s]), w)), vy0, act2);
                }
            }
            vx0 = wasm_f64x2_pmax(vxmin, wasm_f64x2_pmin(vxmax, vx0));
            vy0 = wasm_f64x2_pmax(vymin, wasm_f64x2_pmin(vymax, vy0));
            v[hit_idx[j]].x = static_cast<float>(wasm_f64x2_extract_lane(vx0, 0));
            v[hit_idx[j]].y = static_cast<float>(wasm_f64x2_extract_lane(vy0, 0));
            v[hit_idx[j + 1u]].x = static_cast<float>(wasm_f64x2_extract_lane(vx0, 1));
            v[hit_idx[j + 1u]].y = static_cast<float>(wasm_f64x2_extract_lane(vy0, 1));
        }
        for (; j < nh; ++j) {
            double x = hx[j], y = hy[j];
            for (u32 s = 0; s < n_steps; ++s) {
                const double rx = x - scx[s];
                if (rx > r || rx < -r) continue;
                const double ry = y - scy[s];
                if (ry > r || ry < -r) continue;
                const double dsq = rx * rx + ry * ry;
                if (dsq >= r_sq) continue;
                const double w = quintic_falloff_inv(k_sqrt(dsq), inv_r);
                if (w > 0.0) {
                    x += sdx[s] * w;
                    y += sdy[s] * w;
                }
            }
            v[hit_idx[j]].x = static_cast<float>(clamp_x(x));
            v[hit_idx[j]].y = static_cast<float>(clamp_y(y));
        }
#else
        for (u32 i = 0; i < n; ++i) {
            double x = v[i].x, y = v[i].y;
            if (x < box.min_x || x > box.max_x || y < box.min_y || y > box.max_y) continue;
            for (u32 s = 0; s < n_steps; ++s) {
                const double rx = x - scx[s];
                if (rx > r || rx < -r) continue;
                const double ry = y - scy[s];
                if (ry > r || ry < -r) continue;
                const double dsq = rx * rx + ry * ry;
                if (dsq >= r_sq) continue;
                const double w = quintic_falloff_inv(k_sqrt(dsq), inv_r);
                if (w > 0.0) {
                    x += sdx[s] * w;
                    y += sdy[s] * w;
                }
            }
            v[i].x = static_cast<float>(clamp_x(x));
            v[i].y = static_cast<float>(clamp_y(y));
        }
#endif
    }
}

inline void apply_pinch(SculptMesh& mesh, const SculptOpData& op) noexcept {
    if (op.pt_count == 0u) return;
    const double r = k_clamp(op.p0, 30.0, 360.0);
    const double r_sq = r * r;
    const double inv_r = 1.0 / r;
    const double strength = k_clamp(op.p1, -1.2, 1.2);
    if (k_abs(strength) < 1e-4) return;
    const Aabb box = pts_aabb(op.pts, op.pt_count, r + 24.0);
    const double per_scale = op.pt_count == 1u ? 1.0 : k_clamp(2.4 / k_sqrt(static_cast<double>(op.pt_count)), 0.22, 0.85);
    const double factor = strength * 0.42 * per_scale;
    const bool is_pull = factor > 0.0;
    const double neg_factor = -factor;

    for (u32 ci = 0; ci < mesh.chain_count; ++ci) {
        auto* v = mesh.verts + mesh.chains[ci].vert_offset;
        const u32 n = mesh.chains[ci].vert_count;
        if (!chain_hits_aabb(v, n, box)) continue;
#if defined(__wasm_simd128__)
        u32 hit_idx[MAX_CHAIN_VERTS];
        double hx[MAX_CHAIN_VERTS], hy[MAX_CHAIN_VERTS];
        u32 nh = 0;
        for (u32 i = 0; i < n; ++i) {
            const double x = v[i].x, y = v[i].y;
            if (x < box.min_x || x > box.max_x || y < box.min_y || y > box.max_y) continue;
            hit_idx[nh] = i;
            hx[nh] = x;
            hy[nh] = y;
            ++nh;
        }
        const v128_t vr = wasm_f64x2_splat(r);
        const v128_t vr_sq = wasm_f64x2_splat(r_sq);
        const v128_t veps = wasm_f64x2_splat(1e-8);
        const v128_t vinv_r = wasm_f64x2_splat(inv_r);
        const v128_t vzero = wasm_f64x2_splat(0.0);
        const v128_t vone = wasm_f64x2_splat(1.0);
        const v128_t vsix = wasm_f64x2_splat(6.0);
        const v128_t vfifteen = wasm_f64x2_splat(15.0);
        const v128_t vten = wasm_f64x2_splat(10.0);
        const v128_t v045 = wasm_f64x2_splat(0.45);
        const v128_t vxmin = wasm_f64x2_splat(SAFE_X_MIN);
        const v128_t vxmax = wasm_f64x2_splat(SAFE_X_MAX);
        const v128_t vymin = wasm_f64x2_splat(SAFE_Y_MIN);
        const v128_t vymax = wasm_f64x2_splat(SAFE_Y_MAX);
        if (is_pull) {
            const v128_t vfac = wasm_f64x2_splat(factor);
            const v128_t vmax_pull = wasm_f64x2_splat(0.52);
            u32 j = 0;
            for (; j + 3u < nh; j += 4u) {
                v128_t vx0 = wasm_v128_load(hx + j);
                v128_t vy0 = wasm_v128_load(hy + j);
                v128_t vx1 = wasm_v128_load(hx + j + 2u);
                v128_t vy1 = wasm_v128_load(hy + j + 2u);
                for (u32 k = 0; k < op.pt_count; ++k) {
                    const v128_t vpx = wasm_f64x2_splat(op.pts[k].x);
                    const v128_t vpy = wasm_f64x2_splat(op.pts[k].y);
                    const v128_t dx0 = wasm_f64x2_sub(vpx, vx0);
                    const v128_t dy0 = wasm_f64x2_sub(vpy, vy0);
                    const v128_t dsq0 = wasm_f64x2_add(wasm_f64x2_mul(dx0, dx0), wasm_f64x2_mul(dy0, dy0));
                    const v128_t m0 = wasm_v128_and(wasm_f64x2_lt(dsq0, vr_sq), wasm_f64x2_ge(dsq0, veps));
                    const v128_t dx1 = wasm_f64x2_sub(vpx, vx1);
                    const v128_t dy1 = wasm_f64x2_sub(vpy, vy1);
                    const v128_t dsq1 = wasm_f64x2_add(wasm_f64x2_mul(dx1, dx1), wasm_f64x2_mul(dy1, dy1));
                    const v128_t m1 = wasm_v128_and(wasm_f64x2_lt(dsq1, vr_sq), wasm_f64x2_ge(dsq1, veps));
                    if (!wasm_v128_any_true(wasm_v128_or(m0, m1))) continue;
                    if (wasm_v128_any_true(m0)) {
                        const v128_t q = wasm_f64x2_sub(vone, wasm_f64x2_mul(wasm_f64x2_sqrt(dsq0), vinv_r));
                        const v128_t q2 = wasm_f64x2_mul(q, q);
                        const v128_t w = wasm_v128_and(
                            wasm_f64x2_mul(wasm_f64x2_mul(q2, q),
                                wasm_f64x2_add(wasm_f64x2_mul(q, wasm_f64x2_sub(wasm_f64x2_mul(q, vsix), vfifteen)), vten)),
                            wasm_f64x2_gt(q, vzero));
                        const v128_t pull = wasm_f64x2_pmax(vzero, wasm_f64x2_pmin(vmax_pull, wasm_f64x2_mul(vfac, w)));
                        vx0 = wasm_v128_bitselect(wasm_f64x2_add(vx0, wasm_f64x2_mul(dx0, pull)), vx0, m0);
                        vy0 = wasm_v128_bitselect(wasm_f64x2_add(vy0, wasm_f64x2_mul(wasm_f64x2_mul(dy0, pull), v045)), vy0, m0);
                    }
                    if (wasm_v128_any_true(m1)) {
                        const v128_t q = wasm_f64x2_sub(vone, wasm_f64x2_mul(wasm_f64x2_sqrt(dsq1), vinv_r));
                        const v128_t q2 = wasm_f64x2_mul(q, q);
                        const v128_t w = wasm_v128_and(
                            wasm_f64x2_mul(wasm_f64x2_mul(q2, q),
                                wasm_f64x2_add(wasm_f64x2_mul(q, wasm_f64x2_sub(wasm_f64x2_mul(q, vsix), vfifteen)), vten)),
                            wasm_f64x2_gt(q, vzero));
                        const v128_t pull = wasm_f64x2_pmax(vzero, wasm_f64x2_pmin(vmax_pull, wasm_f64x2_mul(vfac, w)));
                        vx1 = wasm_v128_bitselect(wasm_f64x2_add(vx1, wasm_f64x2_mul(dx1, pull)), vx1, m1);
                        vy1 = wasm_v128_bitselect(wasm_f64x2_add(vy1, wasm_f64x2_mul(wasm_f64x2_mul(dy1, pull), v045)), vy1, m1);
                    }
                }
                vx0 = wasm_f64x2_pmax(vxmin, wasm_f64x2_pmin(vxmax, vx0));
                vy0 = wasm_f64x2_pmax(vymin, wasm_f64x2_pmin(vymax, vy0));
                vx1 = wasm_f64x2_pmax(vxmin, wasm_f64x2_pmin(vxmax, vx1));
                vy1 = wasm_f64x2_pmax(vymin, wasm_f64x2_pmin(vymax, vy1));
                v[hit_idx[j]].x = static_cast<float>(wasm_f64x2_extract_lane(vx0, 0));
                v[hit_idx[j]].y = static_cast<float>(wasm_f64x2_extract_lane(vy0, 0));
                v[hit_idx[j + 1u]].x = static_cast<float>(wasm_f64x2_extract_lane(vx0, 1));
                v[hit_idx[j + 1u]].y = static_cast<float>(wasm_f64x2_extract_lane(vy0, 1));
                v[hit_idx[j + 2u]].x = static_cast<float>(wasm_f64x2_extract_lane(vx1, 0));
                v[hit_idx[j + 2u]].y = static_cast<float>(wasm_f64x2_extract_lane(vy1, 0));
                v[hit_idx[j + 3u]].x = static_cast<float>(wasm_f64x2_extract_lane(vx1, 1));
                v[hit_idx[j + 3u]].y = static_cast<float>(wasm_f64x2_extract_lane(vy1, 1));
            }
            for (; j < nh; ++j) {
                double x = hx[j], y = hy[j];
                for (u32 k = 0; k < op.pt_count; ++k) {
                    const double dx = op.pts[k].x - x;
                    if (dx > r || dx < -r) continue;
                    const double dy = op.pts[k].y - y;
                    if (dy > r || dy < -r) continue;
                    const double dsq = dx * dx + dy * dy;
                    if (dsq >= r_sq || dsq < 1e-8) continue;
                    const double w = quintic_falloff_inv(k_sqrt(dsq), inv_r);
                    const double pull = k_clamp(factor * w, 0.0, 0.52);
                    x += dx * pull;
                    y += dy * pull * 0.45;
                }
                v[hit_idx[j]].x = static_cast<float>(clamp_x(x));
                v[hit_idx[j]].y = static_cast<float>(clamp_y(y));
            }
        } else {
            const v128_t vnfac = wasm_f64x2_splat(neg_factor);
            const v128_t v062 = wasm_f64x2_splat(0.62);
            u32 j = 0;
            for (; j + 3u < nh; j += 4u) {
                v128_t vx0 = wasm_v128_load(hx + j);
                v128_t vy0 = wasm_v128_load(hy + j);
                v128_t vx1 = wasm_v128_load(hx + j + 2u);
                v128_t vy1 = wasm_v128_load(hy + j + 2u);
                for (u32 k = 0; k < op.pt_count; ++k) {
                    const v128_t vpx = wasm_f64x2_splat(op.pts[k].x);
                    const v128_t vpy = wasm_f64x2_splat(op.pts[k].y);
                    const v128_t dx0 = wasm_f64x2_sub(vpx, vx0);
                    const v128_t dy0 = wasm_f64x2_sub(vpy, vy0);
                    const v128_t dsq0 = wasm_f64x2_add(wasm_f64x2_mul(dx0, dx0), wasm_f64x2_mul(dy0, dy0));
                    const v128_t m0 = wasm_v128_and(wasm_f64x2_lt(dsq0, vr_sq), wasm_f64x2_ge(dsq0, veps));
                    const v128_t dx1 = wasm_f64x2_sub(vpx, vx1);
                    const v128_t dy1 = wasm_f64x2_sub(vpy, vy1);
                    const v128_t dsq1 = wasm_f64x2_add(wasm_f64x2_mul(dx1, dx1), wasm_f64x2_mul(dy1, dy1));
                    const v128_t m1 = wasm_v128_and(wasm_f64x2_lt(dsq1, vr_sq), wasm_f64x2_ge(dsq1, veps));
                    if (!wasm_v128_any_true(wasm_v128_or(m0, m1))) continue;
                    if (wasm_v128_any_true(m0)) {
                        const v128_t dist = wasm_f64x2_sqrt(dsq0);
                        const v128_t q = wasm_f64x2_sub(vone, wasm_f64x2_mul(dist, vinv_r));
                        const v128_t q2 = wasm_f64x2_mul(q, q);
                        const v128_t w = wasm_v128_and(
                            wasm_f64x2_mul(wasm_f64x2_mul(q2, q),
                                wasm_f64x2_add(wasm_f64x2_mul(q, wasm_f64x2_sub(wasm_f64x2_mul(q, vsix), vfifteen)), vten)),
                            wasm_f64x2_gt(q, vzero));
                        const v128_t push_d = wasm_f64x2_mul(wasm_f64x2_mul(wasm_f64x2_mul(vnfac, w), wasm_f64x2_sub(vr, dist)), v062);
                        const v128_t inv_d = wasm_f64x2_div(vone, wasm_v128_bitselect(dist, vone, m0));
                        vx0 = wasm_v128_bitselect(wasm_f64x2_sub(vx0, wasm_f64x2_mul(wasm_f64x2_mul(dx0, inv_d), push_d)), vx0, m0);
                        vy0 = wasm_v128_bitselect(wasm_f64x2_sub(vy0, wasm_f64x2_mul(wasm_f64x2_mul(wasm_f64x2_mul(dy0, inv_d), push_d), v045)), vy0, m0);
                    }
                    if (wasm_v128_any_true(m1)) {
                        const v128_t dist = wasm_f64x2_sqrt(dsq1);
                        const v128_t q = wasm_f64x2_sub(vone, wasm_f64x2_mul(dist, vinv_r));
                        const v128_t q2 = wasm_f64x2_mul(q, q);
                        const v128_t w = wasm_v128_and(
                            wasm_f64x2_mul(wasm_f64x2_mul(q2, q),
                                wasm_f64x2_add(wasm_f64x2_mul(q, wasm_f64x2_sub(wasm_f64x2_mul(q, vsix), vfifteen)), vten)),
                            wasm_f64x2_gt(q, vzero));
                        const v128_t push_d = wasm_f64x2_mul(wasm_f64x2_mul(wasm_f64x2_mul(vnfac, w), wasm_f64x2_sub(vr, dist)), v062);
                        const v128_t inv_d = wasm_f64x2_div(vone, wasm_v128_bitselect(dist, vone, m1));
                        vx1 = wasm_v128_bitselect(wasm_f64x2_sub(vx1, wasm_f64x2_mul(wasm_f64x2_mul(dx1, inv_d), push_d)), vx1, m1);
                        vy1 = wasm_v128_bitselect(wasm_f64x2_sub(vy1, wasm_f64x2_mul(wasm_f64x2_mul(wasm_f64x2_mul(dy1, inv_d), push_d), v045)), vy1, m1);
                    }
                }
                vx0 = wasm_f64x2_pmax(vxmin, wasm_f64x2_pmin(vxmax, vx0));
                vy0 = wasm_f64x2_pmax(vymin, wasm_f64x2_pmin(vymax, vy0));
                vx1 = wasm_f64x2_pmax(vxmin, wasm_f64x2_pmin(vxmax, vx1));
                vy1 = wasm_f64x2_pmax(vymin, wasm_f64x2_pmin(vymax, vy1));
                v[hit_idx[j]].x = static_cast<float>(wasm_f64x2_extract_lane(vx0, 0));
                v[hit_idx[j]].y = static_cast<float>(wasm_f64x2_extract_lane(vy0, 0));
                v[hit_idx[j + 1u]].x = static_cast<float>(wasm_f64x2_extract_lane(vx0, 1));
                v[hit_idx[j + 1u]].y = static_cast<float>(wasm_f64x2_extract_lane(vy0, 1));
                v[hit_idx[j + 2u]].x = static_cast<float>(wasm_f64x2_extract_lane(vx1, 0));
                v[hit_idx[j + 2u]].y = static_cast<float>(wasm_f64x2_extract_lane(vy1, 0));
                v[hit_idx[j + 3u]].x = static_cast<float>(wasm_f64x2_extract_lane(vx1, 1));
                v[hit_idx[j + 3u]].y = static_cast<float>(wasm_f64x2_extract_lane(vy1, 1));
            }
            for (; j < nh; ++j) {
                double x = hx[j], y = hy[j];
                for (u32 k = 0; k < op.pt_count; ++k) {
                    const double dx = op.pts[k].x - x;
                    if (dx > r || dx < -r) continue;
                    const double dy = op.pts[k].y - y;
                    if (dy > r || dy < -r) continue;
                    const double dsq = dx * dx + dy * dy;
                    if (dsq >= r_sq || dsq < 1e-8) continue;
                    const double dist = k_sqrt(dsq);
                    const double w = quintic_falloff_inv(dist, inv_r);
                    const double push_d = neg_factor * w * (r - dist) * 0.62;
                    const double inv_d = 1.0 / dist;
                    x -= dx * inv_d * push_d;
                    y -= dy * inv_d * push_d * 0.45;
                }
                v[hit_idx[j]].x = static_cast<float>(clamp_x(x));
                v[hit_idx[j]].y = static_cast<float>(clamp_y(y));
            }
        }
#else
        if (is_pull) {
            for (u32 i = 0; i < n; ++i) {
                double x = v[i].x, y = v[i].y;
                if (x < box.min_x || x > box.max_x || y < box.min_y || y > box.max_y) continue;
                for (u32 k = 0; k < op.pt_count; ++k) {
                    const double dx = op.pts[k].x - x;
                    if (dx > r || dx < -r) continue;
                    const double dy = op.pts[k].y - y;
                    if (dy > r || dy < -r) continue;
                    const double dsq = dx * dx + dy * dy;
                    if (dsq >= r_sq || dsq < 1e-8) continue;
                    const double w = quintic_falloff_inv(k_sqrt(dsq), inv_r);
                    const double pull = k_clamp(factor * w, 0.0, 0.52);
                    x += dx * pull;
                    y += dy * pull * 0.45;
                }
                v[i].x = static_cast<float>(clamp_x(x));
                v[i].y = static_cast<float>(clamp_y(y));
            }
        } else {
            for (u32 i = 0; i < n; ++i) {
                double x = v[i].x, y = v[i].y;
                if (x < box.min_x || x > box.max_x || y < box.min_y || y > box.max_y) continue;
                for (u32 k = 0; k < op.pt_count; ++k) {
                    const double dx = op.pts[k].x - x;
                    if (dx > r || dx < -r) continue;
                    const double dy = op.pts[k].y - y;
                    if (dy > r || dy < -r) continue;
                    const double dsq = dx * dx + dy * dy;
                    if (dsq >= r_sq || dsq < 1e-8) continue;
                    const double dist = k_sqrt(dsq);
                    const double w = quintic_falloff_inv(dist, inv_r);
                    const double push_d = neg_factor * w * (r - dist) * 0.62;
                    const double inv_d = 1.0 / dist;
                    x -= dx * inv_d * push_d;
                    y -= dy * inv_d * push_d * 0.45;
                }
                v[i].x = static_cast<float>(clamp_x(x));
                v[i].y = static_cast<float>(clamp_y(y));
            }
        }
#endif
    }
}

struct CutFrame {
    double x1, y1, ux, uy, nx, ny, len;
    i32 wing_side;
};

inline bool make_cut_frame(double x1, double y1, double x2, double y2, CutFrame& f) noexcept {
    const double dx = x2 - x1, dy = y2 - y1;
    const double len = k_sqrt(dx * dx + dy * dy);
    if (len < 6.0) return false;
    const double inv = 1.0 / len;
    f.x1 = x1; f.y1 = y1; f.ux = dx * inv; f.uy = dy * inv; f.len = len;
    f.nx = -f.uy; f.ny = f.ux;
    if (f.ny < -1e-6 || (k_abs(f.ny) <= 1e-6 && f.nx < 0.0)) {
        f.nx = -f.nx; f.ny = -f.ny;
    }
    const double mid_x = LOGICAL_WIDTH * 0.5;
    f.wing_side = 0;
    if (k_max(x1, x2) < mid_x - 20.0) f.wing_side = -1;
    else if (k_min(x1, x2) > mid_x + 20.0) f.wing_side = 1;
    return true;
}

inline bool wing_ok(double x, i32 side) noexcept {
    if (side == 0) return true;
    const double mid = LOGICAL_WIDTH * 0.5;
    return side < 0 ? (x <= mid) : (x >= mid);
}

inline double lat_weight(double proj, double len, double inv_reach) noexcept {
    if (proj >= 0.0 && proj <= len) return 1.0;
    return quintic_falloff_inv(proj < 0.0 ? -proj : (proj - len), inv_reach);
}

// Rebuilds mesh into dst_mesh for topology-changing ops (fold/slice/void/refine).
// Returns true if dst was populated (caller swaps pointers zero-copy), false on no-op.
inline bool apply_fold(const SculptMesh& src, SculptMesh& dst, const SculptOpData& op) noexcept {
    CutFrame f{};
    if (!make_cut_frame(op.p0, op.p1, op.p2, op.p3, f)) {
        return false;
    }
    const double shift_x = op.p4, shift_y = op.p5;
    const double inv_span = 1.0 / k_clamp(op.p6, 50.0, 420.0);
    const double inv_reach = 1.0 / k_clamp(op.p7, 40.0, 460.0);

    dst.beam_count = 0;
    dst.chain_count = 0;
    dst.vert_count = 0;

    for (u32 bi = 0; bi < src.beam_count; ++bi) {
        const auto& sb = src.beams[bi];
        const u32 c_start = dst.chain_count;
        for (u32 ci = 0; ci < sb.chain_count; ++ci) {
            const auto& sc = src.chains[sb.chain_offset + ci];
            if (sc.vert_count < 2u || dst.chain_count >= MAX_SCULPT_CHAINS) continue;
            const SculptVert* sv = src.verts + sc.vert_offset;
            const u32 v_start = dst.vert_count;
            auto push_v = [&](SculptVert v) {
                if (dst.vert_count < MAX_SCULPT_VERTS && (dst.vert_count - v_start) < MAX_CHAIN_VERTS) {
                    dst.verts[dst.vert_count++] = v;
                }
            };
            push_v(sv[0]);
            for (u32 i = 0; i + 1u < sc.vert_count; ++i) {
                const auto a = sv[i], b = sv[i + 1u];
                const double sa = (a.x - f.x1) * f.nx + (a.y - f.y1) * f.ny;
                const double sb_d = (b.x - f.x1) * f.nx + (b.y - f.y1) * f.ny;
                if ((sa < -1e-4 && sb_d > 1e-4) || (sa > 1e-4 && sb_d < -1e-4)) {
                    const double frac = -sa / (sb_d - sa);
                    const double ix = a.x + (b.x - a.x) * frac;
                    const double iy = a.y + (b.y - a.y) * frac;
                    const double proj = (ix - f.x1) * f.ux + (iy - f.y1) * f.uy;
                    if (wing_ok(ix, f.wing_side) && lat_weight(proj, f.len, inv_reach) > 0.05) {
                        push_v({static_cast<float>(ix), static_cast<float>(iy), 1u});
                    }
                }
                push_v(b);
            }
            const u32 vn = dst.vert_count - v_start;
            for (u32 i = 0; i < vn; ++i) {
                auto& pt = dst.verts[v_start + i];
                if (!wing_ok(pt.x, f.wing_side)) continue;
                const double s = (pt.x - f.x1) * f.nx + (pt.y - f.y1) * f.ny;
                if (s <= 1e-4) continue;
                const double proj = (pt.x - f.x1) * f.ux + (pt.y - f.y1) * f.uy;
                const double hw = lat_weight(proj, f.len, inv_reach);
                if (hw <= 0.0) continue;
                const double r = s * inv_span;
                const double ramp = (r >= 1.0 ? 1.0 : k_sin(K_HALF_PI * r)) * hw;
                pt.x = static_cast<float>(clamp_x(pt.x + shift_x * ramp));
                pt.y = static_cast<float>(clamp_y(pt.y + shift_y * ramp));
            }
            if (vn >= 2u) dst.chains[dst.chain_count++] = {v_start, vn};
            else dst.vert_count = v_start;
        }
        if (dst.chain_count > c_start) {
            dst.beams[dst.beam_count++] = {sb.opacity_weight, c_start, dst.chain_count - c_start};
        }
    }
    return true;
}

inline bool apply_slice(const SculptMesh& src, SculptMesh& dst, const SculptOpData& op) noexcept {
    CutFrame f{};
    if (!make_cut_frame(op.p0, op.p1, op.p2, op.p3, f)) {
        return false;
    }
    const double reach = k_clamp(op.p7, 40.0, 460.0);
    const double gap = k_clamp(op.p6, 0.0, 48.0);
    const double off_x = op.p4 + f.nx * gap;
    const double off_y = op.p5 + f.ny * gap;
    const double min_p = -reach * 0.55;
    const double max_p = f.len + reach * 0.55;

    auto in_span = [&](double x, double y) noexcept {
        if (!wing_ok(x, f.wing_side)) return false;
        const double p = (x - f.x1) * f.ux + (y - f.y1) * f.uy;
        return p >= min_p && p <= max_p;
    };

    dst.beam_count = 0;
    dst.chain_count = 0;
    dst.vert_count = 0;

    for (u32 bi = 0; bi < src.beam_count; ++bi) {
        const auto& sb = src.beams[bi];
        const u32 c_start = dst.chain_count;
        for (u32 ci = 0; ci < sb.chain_count; ++ci) {
            const auto& sc = src.chains[sb.chain_offset + ci];
            if (sc.vert_count < 2u) continue;
            const SculptVert* sv = src.verts + sc.vert_offset;
            u32 cur_start = dst.vert_count;

            auto push_pt = [&](SculptVert v, bool shifted) {
                if (dst.vert_count >= MAX_SCULPT_VERTS || (dst.vert_count - cur_start) >= MAX_CHAIN_VERTS) return;
                if (shifted) {
                    dst.verts[dst.vert_count++] = {
                        static_cast<float>(clamp_x(v.x + off_x)),
                        static_cast<float>(clamp_y(v.y + off_y)),
                        v.corner,
                    };
                } else {
                    dst.verts[dst.vert_count++] = v;
                }
            };
            auto flush_c = [&]() {
                const u32 vn = dst.vert_count - cur_start;
                if (vn >= 2u && dst.chain_count < MAX_SCULPT_CHAINS) {
                    dst.chains[dst.chain_count++] = {cur_start, vn};
                } else {
                    dst.vert_count = cur_start;
                }
                cur_start = dst.vert_count;
            };

            const double s0 = (sv[0].x - f.x1) * f.nx + (sv[0].y - f.y1) * f.ny;
            push_pt(sv[0], in_span(sv[0].x, sv[0].y) && s0 > 0.0);

            for (u32 i = 0; i + 1u < sc.vert_count; ++i) {
                const auto a = sv[i], b = sv[i + 1u];
                const double sa = (a.x - f.x1) * f.nx + (a.y - f.y1) * f.ny;
                const double sb_d = (b.x - f.x1) * f.nx + (b.y - f.y1) * f.ny;
                const bool crosses = (sa <= 0.0 && sb_d > 0.0) || (sa > 0.0 && sb_d <= 0.0);
                if (crosses && k_abs(sb_d - sa) > 1e-6) {
                    const double frac = k_clamp(-sa / (sb_d - sa), 0.0, 1.0);
                    const double ix = a.x + (b.x - a.x) * frac;
                    const double iy = a.y + (b.y - a.y) * frac;
                    if (in_span(ix, iy)) {
                        const bool going_lower = sa <= 0.0;
                        const SculptVert iv{static_cast<float>(ix), static_cast<float>(iy), 0u};
                        push_pt(iv, !going_lower);
                        flush_c();
                        push_pt(iv, going_lower);
                        push_pt(b, going_lower);
                        continue;
                    }
                }
                push_pt(b, in_span(b.x, b.y) && sb_d > 0.0);
            }
            flush_c();
        }
        if (dst.chain_count > c_start) {
            dst.beams[dst.beam_count++] = {sb.opacity_weight, c_start, dst.chain_count - c_start};
        }
    }
    return true;
}

inline void apply_ripple(SculptMesh& mesh, const SculptOpData& op) noexcept {
    if (op.pt_count == 0u) return;
    const double r = k_clamp(op.p0, 35.0, 340.0);
    const double r_sq = r * r;
    const double inv_r = 1.0 / r;
    const double amp = k_clamp(op.p1, 4.0, 80.0);
    const double k_freq = K_TAU / k_clamp(op.p2, 36.0, 260.0);
    const Aabb box = pts_aabb(op.pts, op.pt_count, r + 16.0);
    PolySegSoA segs{};
    const u32 n_segs = precompute_segs(op.pts, op.pt_count, segs);

    for (u32 bi = 0; bi < mesh.beam_count; ++bi) {
        const double phase_off = static_cast<double>(bi) * 0.42;
        const auto& b = mesh.beams[bi];
        for (u32 ci = 0; ci < b.chain_count; ++ci) {
            auto* v = mesh.verts + mesh.chains[b.chain_offset + ci].vert_offset;
            const u32 n = mesh.chains[b.chain_offset + ci].vert_count;
            if (!chain_hits_aabb(v, n, box)) continue;
            for (u32 i = 0; i < n; ++i) {
                const double x = v[i].x, y = v[i].y;
                if (x < box.min_x || x > box.max_x || y < box.min_y || y > box.max_y) continue;
                const double dsq = dist_sq_poly(x, y, op.pts, op.pt_count, segs, n_segs);
                if (dsq >= r_sq) continue;
                const double w = quintic_falloff_inv(k_sqrt(dsq), inv_r);
                if (w <= 0.0) continue;
                const double phase = y * k_freq + phase_off;
                double s1, c1;
                k_sincos(phase, s1, c1);
                const double wave = s1 + 0.16 * k_sin(phase * 2.0 + 0.7);
                v[i].x = static_cast<float>(clamp_x(x + wave * amp * 0.9 * w));
                v[i].y = static_cast<float>(clamp_y(y + c1 * amp * 0.12 * w));
            }
        }
    }
}

inline double sculpt_chain_len(const SculptVert* v, u32 n) noexcept {
    double sum = 0.0;
    for (u32 i = 1u; i < n; ++i) {
        const double dx = v[i].x - v[i - 1u].x, dy = v[i].y - v[i - 1u].y;
        sum += k_sqrt(dx * dx + dy * dy);
    }
    return sum;
}

inline bool apply_void(const SculptMesh& src, SculptMesh& dst, const SculptOpData& op) noexcept {
    if (op.pt_count == 0u) return false;
    const double r = k_clamp(op.p0, 20.0, 240.0);
    const double r_sq = r * r;
    const Aabb box = pts_aabb(op.pts, op.pt_count, r + 10.0);
    PolySegSoA segs{};
    const u32 n_segs = precompute_segs(op.pts, op.pt_count, segs);

    auto inside = [&](double x, double y) noexcept -> bool {
        if (x < box.min_x || x > box.max_x || y < box.min_y || y > box.max_y) return false;
        return dist_sq_poly(x, y, op.pts, op.pt_count, segs, n_segs) <= r_sq;
    };

    auto crossing = [&](SculptVert a, SculptVert b, bool a_in) noexcept -> SculptVert {
        double lo = 0.0, hi = 1.0;
        for (u32 iter = 0; iter < 6u; ++iter) {
            const double mid = (lo + hi) * 0.5;
            const double mx = a.x + (b.x - a.x) * mid;
            const double my = a.y + (b.y - a.y) * mid;
            if ((dist_sq_poly(mx, my, op.pts, op.pt_count, segs, n_segs) <= r_sq) == a_in) lo = mid;
            else hi = mid;
        }
        const double f = (lo + hi) * 0.5;
        return {static_cast<float>(a.x + (b.x - a.x) * f), static_cast<float>(a.y + (b.y - a.y) * f), 0u};
    };

    dst.beam_count = 0;
    dst.chain_count = 0;
    dst.vert_count = 0;

    for (u32 bi = 0; bi < src.beam_count; ++bi) {
        const auto& sb = src.beams[bi];
        const u32 c_start = dst.chain_count;
        for (u32 ci = 0; ci < sb.chain_count; ++ci) {
            const auto& sc = src.chains[sb.chain_offset + ci];
            if (sc.vert_count < 2u) continue;
            const SculptVert* sv = src.verts + sc.vert_offset;
            if (!chain_hits_aabb(sv, sc.vert_count, box)) {
                if (dst.chain_count < MAX_SCULPT_CHAINS && dst.vert_count + sc.vert_count <= MAX_SCULPT_VERTS) {
                    const u32 vo = dst.vert_count;
                    __builtin_memcpy(dst.verts + vo, sv, sc.vert_count * sizeof(SculptVert));
                    dst.vert_count += sc.vert_count;
                    dst.chains[dst.chain_count++] = {vo, sc.vert_count};
                }
                continue;
            }
            u32 cur_start = dst.vert_count;
            auto push_v = [&](SculptVert v) {
                if (dst.vert_count < MAX_SCULPT_VERTS && (dst.vert_count - cur_start) < MAX_CHAIN_VERTS) {
                    dst.verts[dst.vert_count++] = v;
                }
            };
            auto flush_c = [&]() {
                const u32 vn = dst.vert_count - cur_start;
                if (vn >= 2u && dst.chain_count < MAX_SCULPT_CHAINS && sculpt_chain_len(dst.verts + cur_start, vn) >= 6.0) {
                    dst.chains[dst.chain_count++] = {cur_start, vn};
                } else {
                    dst.vert_count = cur_start;
                }
                cur_start = dst.vert_count;
            };
            SculptVert prev = sv[0];
            bool prev_in = inside(prev.x, prev.y);
            if (!prev_in) push_v(prev);
            for (u32 i = 1u; i < sc.vert_count; ++i) {
                const SculptVert cur = sv[i];
                const bool cur_in = inside(cur.x, cur.y);
                if (!prev_in && !cur_in) {
                    push_v(cur);
                } else if (!prev_in && cur_in) {
                    push_v(crossing(prev, cur, false));
                    flush_c();
                } else if (prev_in && !cur_in) {
                    push_v(crossing(prev, cur, true));
                    push_v(cur);
                }
                prev = cur;
                prev_in = cur_in;
            }
            flush_c();
        }
        if (dst.chain_count > c_start) {
            dst.beams[dst.beam_count++] = {sb.opacity_weight, c_start, dst.chain_count - c_start};
        }
    }
    return true;
}

inline void refine_mesh(const SculptMesh& src, SculptMesh& dst) noexcept {
    constexpr double SUB_SQ = 18.0 * 18.0;
    dst.beam_count = 0;
    dst.chain_count = 0;
    dst.vert_count = 0;
    double tx[MAX_CHAIN_VERTS], ty[MAX_CHAIN_VERTS];

    for (u32 bi = 0; bi < src.beam_count; ++bi) {
        const auto& sb = src.beams[bi];
        const u32 c_start = dst.chain_count;
        for (u32 ci = 0; ci < sb.chain_count; ++ci) {
            const auto& sc = src.chains[sb.chain_offset + ci];
            const u32 n = sc.vert_count;
            if (n < 2u || dst.chain_count >= MAX_SCULPT_CHAINS) continue;
            const SculptVert* sv = src.verts + sc.vert_offset;
            const u32 v_start = dst.vert_count;

            bool needs_sub = false;
            for (u32 i = 0; i + 1u < n; ++i) {
                const double dx = sv[i + 1u].x - sv[i].x, dy = sv[i + 1u].y - sv[i].y;
                if (dx * dx + dy * dy > SUB_SQ) { needs_sub = true; break; }
            }

            if (needs_sub && n < MAX_CHAIN_VERTS) {
                if (dst.vert_count < MAX_SCULPT_VERTS) dst.verts[dst.vert_count++] = sv[0];
                for (u32 i = 0; i + 1u < n; ++i) {
                    const auto p1 = sv[i], p2 = sv[i + 1u];
                    const double dx = p2.x - p1.x, dy = p2.y - p1.y;
                    if (dx * dx + dy * dy > SUB_SQ && (dst.vert_count - v_start) + 2u < MAX_CHAIN_VERTS && dst.vert_count + 2u < MAX_SCULPT_VERTS) {
                        const auto p0 = (i > 0u && !p1.corner) ? sv[i - 1u] : p1;
                        const auto p3 = (i + 2u < n && !p2.corner) ? sv[i + 2u] : p2;
                        const double mx = 0.5 * (p1.x + p2.x) + 0.0625 * (p1.x - p0.x + p2.x - p3.x);
                        const double my = 0.5 * (p1.y + p2.y) + 0.0625 * (p1.y - p0.y + p2.y - p3.y);
                        dst.verts[dst.vert_count++] = {static_cast<float>(clamp_x(mx)), static_cast<float>(clamp_y(my)), 0u};
                    }
                    if ((dst.vert_count - v_start) < MAX_CHAIN_VERTS && dst.vert_count < MAX_SCULPT_VERTS) {
                        dst.verts[dst.vert_count++] = p2;
                    }
                }
            } else {
                const u32 copy_n = n < MAX_CHAIN_VERTS ? n : MAX_CHAIN_VERTS;
                if (dst.vert_count + copy_n <= MAX_SCULPT_VERTS) {
                    __builtin_memcpy(dst.verts + v_start, sv, copy_n * sizeof(SculptVert));
                    dst.vert_count += copy_n;
                }
            }

            const u32 m = dst.vert_count - v_start;
            if (m >= 4u) {
                SculptVert* dv = dst.verts + v_start;
                for (u32 i = 1u; i + 1u < m; ++i) {
                    if (dv[i].corner) {
                        tx[i] = dv[i].x; ty[i] = dv[i].y;
                    } else {
                        tx[i] = dv[i].x * 0.84 + (dv[i - 1u].x + dv[i + 1u].x) * 0.08;
                        ty[i] = dv[i].y * 0.84 + (dv[i - 1u].y + dv[i + 1u].y) * 0.08;
                    }
                }
                for (u32 i = 1u; i + 1u < m; ++i) {
                    dv[i].x = static_cast<float>(clamp_x(tx[i]));
                    dv[i].y = static_cast<float>(clamp_y(ty[i]));
                }
            }
            if (m >= 2u) dst.chains[dst.chain_count++] = {v_start, m};
            else dst.vert_count = v_start;
        }
        if (dst.chain_count > c_start) {
            dst.beams[dst.beam_count++] = {sb.opacity_weight, c_start, dst.chain_count - c_start};
        }
    }
}

inline void swap_mesh_ptrs(SculptMesh*& a, SculptMesh*& b) noexcept {
    SculptMesh* tmp = a;
    a = b;
    b = tmp;
}

inline void apply_op_dispatch(SculptMesh*& cur, SculptMesh*& scratch, const SculptOpData& op) noexcept {
    switch (op.kind) {
        case 0u: apply_push(*cur, op); break;
        case 1u: apply_pinch(*cur, op); break;
        case 2u: if (apply_fold(*cur, *scratch, op)) swap_mesh_ptrs(cur, scratch); break;
        case 3u: if (apply_slice(*cur, *scratch, op)) swap_mesh_ptrs(cur, scratch); break;
        case 4u: apply_ripple(*cur, op); break;
        case 5u: if (apply_void(*cur, *scratch, op)) swap_mesh_ptrs(cur, scratch); break;
        default: break;
    }
}

inline bool parse_sculpt_op(const u8* buf, u32 len, u32& pos, SculptOpData& op) noexcept {
    if (pos + 4u > len) return false;
    op.kind = buf[pos];
    op.mirror = buf[pos + 1u];
    op.pt_count = rd_u16(buf + pos + 2u);
    pos += 4u;
    op.p0 = op.p1 = op.p2 = op.p3 = op.p4 = op.p5 = op.p6 = op.p7 = 0.0;
    switch (op.kind) {
        case 0u: // push: radius, strength, pts
        case 1u: // pinch: radius, strength, pts
            if (pos + 8u > len || op.pt_count > MAX_SCULPT_STROKE_PTS) return false;
            op.p0 = rd_f32(buf + pos); op.p1 = rd_f32(buf + pos + 4u);
            pos += 8u;
            break;
        case 2u: // fold: x1,y1,x2,y2,shiftX,shiftY,span,reach
        case 3u: // slice: x1,y1,x2,y2,shiftX,shiftY,gap,reach
            if (pos + 32u > len) return false;
            op.p0 = rd_f32(buf + pos + 0u);  op.p1 = rd_f32(buf + pos + 4u);
            op.p2 = rd_f32(buf + pos + 8u);  op.p3 = rd_f32(buf + pos + 12u);
            op.p4 = rd_f32(buf + pos + 16u); op.p5 = rd_f32(buf + pos + 20u);
            op.p6 = rd_f32(buf + pos + 24u); op.p7 = rd_f32(buf + pos + 28u);
            pos += 32u;
            op.pt_count = 0u;
            return true;
        case 4u: // ripple: radius, amplitude, wavelength, pts
            if (pos + 12u > len || op.pt_count > MAX_SCULPT_STROKE_PTS) return false;
            op.p0 = rd_f32(buf + pos); op.p1 = rd_f32(buf + pos + 4u); op.p2 = rd_f32(buf + pos + 8u);
            pos += 12u;
            break;
        case 5u: // void: radius, pts
            if (pos + 4u > len || op.pt_count > MAX_SCULPT_STROKE_PTS) return false;
            op.p0 = rd_f32(buf + pos);
            pos += 4u;
            break;
        default:
            return false;
    }
    if (pos + static_cast<u32>(op.pt_count) * 8u > len) return false;
    for (u32 i = 0; i < op.pt_count; ++i) {
        op.pts[i] = {rd_f32(buf + pos), rd_f32(buf + pos + 4u)};
        pos += 8u;
    }
    return true;
}

inline bool parse_sculpt_header(const u8* buf, u32 len, u32& pos, SculptDocHeader& hdr) noexcept {
    if (len < 36u || rd_u32(buf) != BSC1_MAGIC) return false;
    hdr.skeleton = buf[4];
    hdr.lines_per_wing = buf[5];
    hdr.spacing = buf[6];
    hdr.fade = buf[7];
    hdr.tone = buf[8];
    hdr.mirror_default = buf[9];
    hdr.op_count = rd_u16(buf + 10);
    if (hdr.op_count > MAX_SCULPT_OPS) return false;
    hdr.wing_width = rd_f32(buf + 12);
    hdr.wing_margin = rd_f32(buf + 16);
    hdr.intensity = rd_f32(buf + 20);
    hdr.tolerance = rd_f32(buf + 24);
    hdr.mvx = rd_u16(buf + 28);
    hdr.mvy = rd_u16(buf + 30);
    hdr.mvw = rd_u16(buf + 32);
    hdr.mvh = rd_u16(buf + 34);
    pos = 36u;
    return true;
}

// Formats finite float to 1 decimal place ASCII (e.g. "-12.3", "840.0") directly into out_buf.
inline void append_fixed1(u8* out_buf, u32& pos, double v) noexcept {
    i32 t = static_cast<i32>(k_round_js(v * 10.0));
    if (t < 0) {
        out_buf[pos++] = '-';
        t = -t;
    }
    const u32 ut = static_cast<u32>(t);
    const u32 ip = ut / 10u;
    const u32 fp = ut - ip * 10u;
    if (ip < 10u) {
        out_buf[pos++] = static_cast<u8>('0' + ip);
    } else if (ip < 100u) {
        const u32 d1 = ip / 10u;
        out_buf[pos++] = static_cast<u8>('0' + d1);
        out_buf[pos++] = static_cast<u8>('0' + (ip - d1 * 10u));
    } else if (ip < 1000u) {
        const u32 d2 = ip / 100u;
        const u32 rem = ip - d2 * 100u;
        const u32 d1 = rem / 10u;
        out_buf[pos++] = static_cast<u8>('0' + d2);
        out_buf[pos++] = static_cast<u8>('0' + d1);
        out_buf[pos++] = static_cast<u8>('0' + (rem - d1 * 10u));
    } else if (ip < 10000u) {
        const u32 d3 = ip / 1000u;
        const u32 r2 = ip - d3 * 1000u;
        const u32 d2 = r2 / 100u;
        const u32 r1 = r2 - d2 * 100u;
        const u32 d1 = r1 / 10u;
        out_buf[pos++] = static_cast<u8>('0' + d3);
        out_buf[pos++] = static_cast<u8>('0' + d2);
        out_buf[pos++] = static_cast<u8>('0' + d1);
        out_buf[pos++] = static_cast<u8>('0' + (r1 - d1 * 10u));
    } else {
        u8 digits[12];
        u32 dn = 0;
        u32 x = ip;
        do {
            digits[dn++] = static_cast<u8>('0' + (x % 10u));
            x /= 10u;
        } while (x > 0u);
        while (dn > 0u) out_buf[pos++] = digits[--dn];
    }
    out_buf[pos++] = '.';
    out_buf[pos++] = static_cast<u8>('0' + fp);
}

// Writes BSP2 pre-formatted ASCII SVG preview buffer:
//   [0..3]  BSP2_MAGIC ("BSP2" LE)
//   [4..7]  non_empty_beam_count (u32)
//   [8 .. 8 + beam_count*12 - 1] table of { opacity_milli (u32), d_off (u32), d_len (u32) }
//   [8 + beam_count*12 ..]       contiguous ASCII SVG path d payloads
inline i32 write_bsp2_svg_preview(const SculptMesh& mesh, u8* out_buf, u32 out_cap, u32& out_len) noexcept {
    const u32 max_table_end = 8u + mesh.beam_count * 12u;
    if (max_table_end > out_cap) return STATUS_BUDGET_EXCEEDED;

    u32 pos = max_table_end;
    u32 emitted_beams = 0;

    for (u32 bi = 0; bi < mesh.beam_count; ++bi) {
        const auto& b = mesh.beams[bi];
        const u32 d_start = pos;
        bool wrote_chain = false;
        for (u32 ci = 0; ci < b.chain_count; ++ci) {
            const auto& c = mesh.chains[b.chain_offset + ci];
            const u32 n = c.vert_count;
            if (n < 2u) continue;
            // Worst-case ~36 bytes per vertex + 16 bytes overhead
            if (pos + n * 36u + 16u > out_cap) return STATUS_BUDGET_EXCEEDED;
            if (wrote_chain) out_buf[pos++] = ' ';
            wrote_chain = true;

            const SculptVert* sv = mesh.verts + c.vert_offset;
            out_buf[pos++] = 'M';
            append_fixed1(out_buf, pos, sv[0].x);
            out_buf[pos++] = ' ';
            append_fixed1(out_buf, pos, sv[0].y);

            if (n == 2u) {
                out_buf[pos++] = 'L';
                append_fixed1(out_buf, pos, sv[1].x);
                out_buf[pos++] = ' ';
                append_fixed1(out_buf, pos, sv[1].y);
            } else {
                for (u32 i = 1u; i + 1u < n; ++i) {
                    const double cx = sv[i].x, cy = sv[i].y;
                    if (sv[i].corner != 0u) {
                        out_buf[pos++] = 'L';
                        append_fixed1(out_buf, pos, cx);
                        out_buf[pos++] = ' ';
                        append_fixed1(out_buf, pos, cy);
                    } else if (sv[i + 1u].corner != 0u) {
                        out_buf[pos++] = 'Q';
                        append_fixed1(out_buf, pos, cx);
                        out_buf[pos++] = ' ';
                        append_fixed1(out_buf, pos, cy);
                        out_buf[pos++] = ' ';
                        append_fixed1(out_buf, pos, sv[i + 1u].x);
                        out_buf[pos++] = ' ';
                        append_fixed1(out_buf, pos, sv[i + 1u].y);
                    } else {
                        out_buf[pos++] = 'Q';
                        append_fixed1(out_buf, pos, cx);
                        out_buf[pos++] = ' ';
                        append_fixed1(out_buf, pos, cy);
                        out_buf[pos++] = ' ';
                        append_fixed1(out_buf, pos, (cx + sv[i + 1u].x) * 0.5);
                        out_buf[pos++] = ' ';
                        append_fixed1(out_buf, pos, (cy + sv[i + 1u].y) * 0.5);
                    }
                }
                out_buf[pos++] = 'L';
                append_fixed1(out_buf, pos, sv[n - 1u].x);
                out_buf[pos++] = ' ';
                append_fixed1(out_buf, pos, sv[n - 1u].y);
            }
        }
        if (wrote_chain) {
            const u32 tbl_off = 8u + emitted_beams * 12u;
            const u32 op_milli = static_cast<u32>(k_round_js(k_clamp(b.opacity_weight, 0.0, 1.0) * 1000.0));
            wr_u32(out_buf + tbl_off + 0u, op_milli);
            wr_u32(out_buf + tbl_off + 4u, d_start);
            wr_u32(out_buf + tbl_off + 8u, pos - d_start);
            ++emitted_beams;
        }
    }
    wr_u32(out_buf + 0u, BSP2_MAGIC);
    wr_u32(out_buf + 4u, emitted_beams);
    out_len = pos;
    return STATUS_OK;
}

// =============================================================================
// 5. Safe Formula AST Parser, 2D Gradient Noise, Hermite Spine & Piecewise Engine
// =============================================================================

inline i32 hash2i(i32 ix, i32 iy) noexcept {
    u32 h = static_cast<u32>(ix) * 374761393u + static_cast<u32>(iy) * 668265263u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    return static_cast<i32>((h ^ (h >> 16u)) & 7u);
}

inline double k_noise2d(double x, double y) noexcept {
    static constexpr double GX[8] = {1, -1, 1, -1, 1, -1, 0, 0};
    static constexpr double GY[8] = {1, 1, -1, -1, 0, 0, 1, -1};
    const double fix = k_floor(x);
    const double fiy = k_floor(y);
    const i32 ix = static_cast<i32>(fix);
    const i32 iy = static_cast<i32>(fiy);
    const double fx = x - fix;
    const double fy = y - fiy;
    const double u = quintic_smoothstep(fx);
    const double v = quintic_smoothstep(fy);
    const i32 g00 = hash2i(ix, iy);
    const i32 g10 = hash2i(ix + 1, iy);
    const i32 g01 = hash2i(ix, iy + 1);
    const i32 g11 = hash2i(ix + 1, iy + 1);
    const double n00 = GX[g00] * fx + GY[g00] * fy;
    const double n10 = GX[g10] * (fx - 1.0) + GY[g10] * fy;
    const double n01 = GX[g01] * fx + GY[g01] * (fy - 1.0);
    const double n11 = GX[g11] * (fx - 1.0) + GY[g11] * (fy - 1.0);
    const double nx0 = n00 + u * (n10 - n00);
    const double nx1 = n01 + u * (n11 - n01);
    return nx0 + v * (nx1 - nx0);
}

#if defined(__wasm_simd128__)
inline v128_t k_noise2d_x2(v128_t x, v128_t y) noexcept {
    static constexpr double GX[8] = {1, -1, 1, -1, 1, -1, 0, 0};
    static constexpr double GY[8] = {1, 1, -1, -1, 0, 0, 1, -1};
    const v128_t fix = wasm_f64x2_floor(x);
    const v128_t fiy = wasm_f64x2_floor(y);
    const i32 ix0 = static_cast<i32>(wasm_f64x2_extract_lane(fix, 0));
    const i32 ix1 = static_cast<i32>(wasm_f64x2_extract_lane(fix, 1));
    const i32 iy0 = static_cast<i32>(wasm_f64x2_extract_lane(fiy, 0));
    const i32 iy1 = static_cast<i32>(wasm_f64x2_extract_lane(fiy, 1));
    const v128_t fx = wasm_f64x2_sub(x, fix);
    const v128_t fy = wasm_f64x2_sub(y, fiy);
    const v128_t u = k_quintic_smoothstep_x2(fx);
    const v128_t v = k_quintic_smoothstep_x2(fy);
    const v128_t fxm1 = wasm_f64x2_sub(fx, wasm_f64x2_splat(1.0));
    const v128_t fym1 = wasm_f64x2_sub(fy, wasm_f64x2_splat(1.0));
    const v128_t kc1 = wasm_i32x4_splat(static_cast<i32>(374761393u));
    const v128_t kc2 = wasm_i32x4_splat(static_cast<i32>(668265263u));
    const v128_t kc3 = wasm_i32x4_splat(static_cast<i32>(1274126177u));
    const v128_t km7 = wasm_i32x4_splat(7);
    v128_t h0 = wasm_i32x4_add(wasm_i32x4_mul(wasm_i32x4_make(ix0, ix0 + 1, ix0, ix0 + 1), kc1),
                               wasm_i32x4_mul(wasm_i32x4_make(iy0, iy0, iy0 + 1, iy0 + 1), kc2));
    h0 = wasm_i32x4_mul(wasm_v128_xor(h0, wasm_u32x4_shr(h0, 13u)), kc3);
    h0 = wasm_v128_and(wasm_v128_xor(h0, wasm_u32x4_shr(h0, 16u)), km7);
    v128_t h1 = wasm_i32x4_add(wasm_i32x4_mul(wasm_i32x4_make(ix1, ix1 + 1, ix1, ix1 + 1), kc1),
                               wasm_i32x4_mul(wasm_i32x4_make(iy1, iy1, iy1 + 1, iy1 + 1), kc2));
    h1 = wasm_i32x4_mul(wasm_v128_xor(h1, wasm_u32x4_shr(h1, 13u)), kc3);
    h1 = wasm_v128_and(wasm_v128_xor(h1, wasm_u32x4_shr(h1, 16u)), km7);
    const i32 a00 = wasm_i32x4_extract_lane(h0, 0), a10 = wasm_i32x4_extract_lane(h0, 1);
    const i32 a01 = wasm_i32x4_extract_lane(h0, 2), a11 = wasm_i32x4_extract_lane(h0, 3);
    const i32 b00 = wasm_i32x4_extract_lane(h1, 0), b10 = wasm_i32x4_extract_lane(h1, 1);
    const i32 b01 = wasm_i32x4_extract_lane(h1, 2), b11 = wasm_i32x4_extract_lane(h1, 3);
    const v128_t n00 = wasm_f64x2_add(wasm_f64x2_mul(wasm_f64x2_make(GX[a00], GX[b00]), fx),
                                      wasm_f64x2_mul(wasm_f64x2_make(GY[a00], GY[b00]), fy));
    const v128_t n10 = wasm_f64x2_add(wasm_f64x2_mul(wasm_f64x2_make(GX[a10], GX[b10]), fxm1),
                                      wasm_f64x2_mul(wasm_f64x2_make(GY[a10], GY[b10]), fy));
    const v128_t n01 = wasm_f64x2_add(wasm_f64x2_mul(wasm_f64x2_make(GX[a01], GX[b01]), fx),
                                      wasm_f64x2_mul(wasm_f64x2_make(GY[a01], GY[b01]), fym1));
    const v128_t n11 = wasm_f64x2_add(wasm_f64x2_mul(wasm_f64x2_make(GX[a11], GX[b11]), fxm1),
                                      wasm_f64x2_mul(wasm_f64x2_make(GY[a11], GY[b11]), fym1));
    const v128_t nx0 = wasm_f64x2_add(n00, wasm_f64x2_mul(u, wasm_f64x2_sub(n10, n00)));
    const v128_t nx1 = wasm_f64x2_add(n01, wasm_f64x2_mul(u, wasm_f64x2_sub(n11, n01)));
    return wasm_f64x2_add(nx0, wasm_f64x2_mul(v, wasm_f64x2_sub(nx1, nx0)));
}
#endif

inline double k_fbm2d(double x, double y, double oct_in) noexcept {
    i32 count = static_cast<i32>(k_round_js(oct_in));
    if (count < 1) count = 1;
    if (count > 6) count = 6;
    double sum = 0.0, amp = 0.5, freq = 1.0, norm = 0.0;
    for (i32 o = 0; o < count; ++o) {
        sum += amp * k_noise2d(x * freq, y * freq);
        norm += amp;
        amp *= 0.5;
        freq *= 2.02;
    }
    return norm > 0.0 ? sum / norm : 0.0;
}

struct SpineSample {
    double x, y, tx, ty, nx, ny;
};

struct GuideSpine {
    Vec2 pts[MAX_ANCHORS];
    double cum_t[MAX_ANCHORS];
    Vec2 tangents[MAX_ANCHORS];
    u32 count = 0;

    void build(const Vec2* anchors, u32 n) noexcept {
        if (n < 2u) {
            pts[0] = {220.0, 40.0};
            pts[1] = {220.0, 960.0};
            count = 2u;
        } else {
            count = n > MAX_ANCHORS ? MAX_ANCHORS : n;
            for (u32 i = 0; i < count; ++i) pts[i] = anchors[i];
        }
        cum_t[0] = 0.0;
        double total = 0.0;
        for (u32 i = 0; i + 1u < count; ++i) {
            const double dx = pts[i + 1u].x - pts[i].x, dy = pts[i + 1u].y - pts[i].y;
            total += k_max(1e-4, k_sqrt(dx * dx + dy * dy));
            cum_t[i + 1u] = total;
        }
        for (u32 i = 0; i < count; ++i) cum_t[i] /= total;
        for (u32 i = 0; i < count; ++i) {
            if (i == 0u) {
                const double dt = k_max(1e-6, cum_t[1] - cum_t[0]);
                tangents[0] = {(pts[1].x - pts[0].x) / dt, (pts[1].y - pts[0].y) / dt};
            } else if (i + 1u == count) {
                const double dt = k_max(1e-6, cum_t[i] - cum_t[i - 1u]);
                tangents[i] = {(pts[i].x - pts[i - 1u].x) / dt, (pts[i].y - pts[i - 1u].y) / dt};
            } else {
                const double dt1 = k_max(1e-6, cum_t[i] - cum_t[i - 1u]);
                const double dt2 = k_max(1e-6, cum_t[i + 1u] - cum_t[i]);
                const double sx1 = (pts[i].x - pts[i - 1u].x) / dt1;
                const double sy1 = (pts[i].y - pts[i - 1u].y) / dt1;
                const double sx2 = (pts[i + 1u].x - pts[i].x) / dt2;
                const double sy2 = (pts[i + 1u].y - pts[i].y) / dt2;
                const double w1 = dt2 / (dt1 + dt2);
                const double w2 = dt1 / (dt1 + dt2);
                tangents[i] = {sx1 * w1 + sx2 * w2, sy1 * w1 + sy2 * w2};
            }
        }
    }

    SpineSample sample(double raw_t) const noexcept {
        const double t = k_clamp(raw_t, 0.0, 1.0);
        u32 idx = 0;
        while (idx + 2u < count && t > cum_t[idx + 1u]) ++idx;
        const double t0 = cum_t[idx], t1 = cum_t[idx + 1u];
        const double h = k_max(1e-6, t1 - t0);
        const double u = k_clamp((t - t0) / h, 0.0, 1.0);
        const double u2 = u * u, u3 = u2 * u;
        const double h00 = 2.0 * u3 - 3.0 * u2 + 1.0;
        const double h10 = u3 - 2.0 * u2 + u;
        const double h01 = -2.0 * u3 + 3.0 * u2;
        const double h11 = u3 - u2;
        const Vec2 p0 = pts[idx], p1 = pts[idx + 1u];
        const Vec2 m0 = tangents[idx], m1 = tangents[idx + 1u];
        const double x = h00 * p0.x + h10 * h * m0.x + h01 * p1.x + h11 * h * m1.x;
        const double y = h00 * p0.y + h10 * h * m0.y + h01 * p1.y + h11 * h * m1.y;
        const double dh00 = 6.0 * u2 - 6.0 * u;
        const double dh10 = 3.0 * u2 - 4.0 * u + 1.0;
        const double dh01 = -6.0 * u2 + 6.0 * u;
        const double dh11 = 3.0 * u2 - 2.0 * u;
        const double dx = (dh00 * p0.x + dh01 * p1.x) / h + dh10 * m0.x + dh11 * m1.x;
        const double dy = (dh00 * p0.y + dh01 * p1.y) / h + dh10 * m0.y + dh11 * m1.y;
        const Vec2 tan = norm_vec(dx, dy, 0.0, 1.0);
        return {x, y, tan.x, tan.y, tan.y, -tan.x};
    }
};

enum AstKind : u8 {
    AST_NUM = 0,
    AST_VAR = 1,
    AST_UNARY = 2,
    AST_BIN = 3,
    AST_TERNARY = 4,
    AST_CALL = 5,
};

enum VarId : u8 { VAR_T = 0, VAR_S = 1, VAR_I = 2, VAR_N = 3, VAR_U = 4, VAR_V = 5 };

enum OpId : u8 {
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_POW,
    OP_LT, OP_LE, OP_GT, OP_GE, OP_EQ, OP_NE, OP_AND, OP_OR,
    OP_UPLUS, OP_UNEG, OP_UNOT,
};

enum FnId : u8 {
    FN_SIN, FN_COS, FN_TAN, FN_ASIN, FN_ACOS, FN_ATAN, FN_ATAN2,
    FN_SINH, FN_COSH, FN_TANH, FN_EXP, FN_LOG, FN_LOG2, FN_LOG10,
    FN_SQRT, FN_CBRT, FN_POW, FN_HYPOT, FN_ABS, FN_SIGN,
    FN_FLOOR, FN_CEIL, FN_ROUND, FN_FRACT, FN_MOD,
    FN_MIN, FN_MAX, FN_CLAMP, FN_LERP, FN_STEP, FN_SMOOTHSTEP, FN_SMOOTHERSTEP,
    FN_NOISE2D, FN_FBM2D,
    FN_SX, FN_SY, FN_TX, FN_TY, FN_NX, FN_NY, FN_AX, FN_AY,
};

struct AstNode {
    AstKind kind;
    u8 sub;
    u16 col;
    double val;
    u16 a, b, c, d;
    u8 arg_count;
};

inline constexpr u32 MAX_BC_POOL = 32768u;
inline constexpr u32 MAX_CONST_POOL = 16384u;

enum BcOp : u8 {
    BC_NUM = 0,
    BC_VAR_T, BC_VAR_S, BC_VAR_I, BC_VAR_N, BC_VAR_U, BC_VAR_V,
    BC_UPLUS, BC_UNEG, BC_UNOT,
    BC_ADD, BC_SUB, BC_MUL, BC_DIV, BC_MOD, BC_POW,
    BC_LT, BC_LE, BC_GT, BC_GE, BC_EQ, BC_NE,
    BC_JZ, BC_JMP, BC_AND_SC, BC_OR_SC, BC_BOOL,
    BC_FN_BASE,
};

struct BcInstr {
    u8 op;
    u8 arg;
    u16 col;
    u16 imm;
    u16 pad;
};

struct BcPool {
    BcInstr ops[MAX_BC_POOL];
    double consts[MAX_CONST_POOL];
    u32 op_count = 0;
    u32 const_count = 0;

    void reset() noexcept {
        op_count = 0;
        const_count = 0;
    }
};

struct CompiledExpr {
    u32 bc_off = 0;
    u32 bc_len = 0;
    u32 const_off = 0;
    bool is_const = false;
    bool can_vec2 = false;
    bool uses_beam_var = false;
    double const_val = 0.0;
};

struct ExprErr {
    i32 code = STATUS_OK;
    i32 col = 0;
};

inline bool str_eq(const char* s, u32 len, const char* lit) noexcept {
    u32 i = 0;
    while (lit[i] != '\0') {
        if (i >= len || s[i] != lit[i]) return false;
        ++i;
    }
    return i == len;
}

inline bool lookup_func(const char* s, u32 len, FnId& id, u8& min_a, u8& max_a) noexcept {
    struct Entry { const char* name; FnId id; u8 lo; u8 hi; };
    static constexpr Entry TABLE[] = {
        {"sin", FN_SIN, 1, 1}, {"cos", FN_COS, 1, 1}, {"tan", FN_TAN, 1, 1},
        {"asin", FN_ASIN, 1, 1}, {"acos", FN_ACOS, 1, 1}, {"atan", FN_ATAN, 1, 1}, {"atan2", FN_ATAN2, 2, 2},
        {"sinh", FN_SINH, 1, 1}, {"cosh", FN_COSH, 1, 1}, {"tanh", FN_TANH, 1, 1},
        {"exp", FN_EXP, 1, 1}, {"log", FN_LOG, 1, 1}, {"log2", FN_LOG2, 1, 1}, {"log10", FN_LOG10, 1, 1},
        {"sqrt", FN_SQRT, 1, 1}, {"cbrt", FN_CBRT, 1, 1}, {"pow", FN_POW, 2, 2}, {"hypot", FN_HYPOT, 2, 2},
        {"abs", FN_ABS, 1, 1}, {"sign", FN_SIGN, 1, 1}, {"floor", FN_FLOOR, 1, 1}, {"ceil", FN_CEIL, 1, 1},
        {"round", FN_ROUND, 1, 1}, {"fract", FN_FRACT, 1, 1}, {"mod", FN_MOD, 2, 2},
        {"min", FN_MIN, 2, 4}, {"max", FN_MAX, 2, 4}, {"clamp", FN_CLAMP, 3, 3}, {"lerp", FN_LERP, 3, 3},
        {"step", FN_STEP, 2, 2}, {"smoothstep", FN_SMOOTHSTEP, 3, 3}, {"smootherstep", FN_SMOOTHERSTEP, 3, 3},
        {"noise2d", FN_NOISE2D, 2, 2}, {"fbm2d", FN_FBM2D, 2, 3},
        {"sx", FN_SX, 1, 1}, {"sy", FN_SY, 1, 1}, {"tx", FN_TX, 1, 1}, {"ty", FN_TY, 1, 1},
        {"nx", FN_NX, 1, 1}, {"ny", FN_NY, 1, 1}, {"ax", FN_AX, 1, 1}, {"ay", FN_AY, 1, 1},
    };
    for (const auto& e : TABLE) {
        if (str_eq(s, len, e.name)) { id = e.id; min_a = e.lo; max_a = e.hi; return true; }
    }
    return false;
}

enum TokKind : u8 { TK_EOF, TK_NUM, TK_IDENT, TK_OP, TK_LP, TK_RP, TK_COMMA, TK_Q, TK_COLON };

struct Tok {
    TokKind kind;
    OpId op;
    u16 start;
    u16 len;
    double num;
};

struct ExprParser {
    const char* src = nullptr;
    u32 src_len = 0;
    Tok toks[512];
    u32 tok_count = 0;
    u32 pos = 0;
    AstNode ast_nodes[MAX_AST_NODES];
    u16 ast_count = 0;
    ExprErr err{};

    bool fail(i32 code, u32 col) noexcept {
        if (err.code == STATUS_OK) { err.code = code; err.col = static_cast<i32>(col); }
        return false;
    }

    bool tokenize() noexcept {
        if (src_len > MAX_EXPR_LEN) return fail(STATUS_EXPR_TOO_COMPLEX, 0u);
        u32 i = 0;
        tok_count = 0;
        while (i < src_len) {
            const char c = src[i];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') { ++i; continue; }
            if (tok_count >= 510u) return fail(STATUS_EXPR_TOO_COMPLEX, i);
            const u16 col = static_cast<u16>(i);
            if ((c >= '0' && c <= '9') || (c == '.' && i + 1u < src_len && src[i + 1u] >= '0' && src[i + 1u] <= '9')) {
                double val = 0.0;
                while (i < src_len && src[i] >= '0' && src[i] <= '9') { val = val * 10.0 + (src[i] - '0'); ++i; }
                if (i < src_len && src[i] == '.') {
                    ++i;
                    double frac = 0.1;
                    while (i < src_len && src[i] >= '0' && src[i] <= '9') { val += (src[i] - '0') * frac; frac *= 0.1; ++i; }
                }
                if (i < src_len && (src[i] == 'e' || src[i] == 'E')) {
                    ++i;
                    bool eneg = false;
                    if (i < src_len && (src[i] == '+' || src[i] == '-')) { eneg = (src[i] == '-'); ++i; }
                    const u32 es = i;
                    i32 exp = 0;
                    while (i < src_len && src[i] >= '0' && src[i] <= '9') {
                        if (exp < 400) exp = exp * 10 + (src[i] - '0');
                        ++i;
                    }
                    if (i == es) return fail(STATUS_SYNTAX_ERROR, col);
                    val *= k_pow(10.0, static_cast<double>(eneg ? -exp : exp));
                    if (!k_isfinite(val)) return fail(STATUS_NON_FINITE_VALUE, col);
                }
                toks[tok_count++] = {TK_NUM, OP_ADD, col, static_cast<u16>(i - col), val};
                continue;
            }
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                u32 j = i;
                while (j < src_len && ((src[j] >= 'a' && src[j] <= 'z') || (src[j] >= 'A' && src[j] <= 'Z')
                    || (src[j] >= '0' && src[j] <= '9') || src[j] == '_')) ++j;
                toks[tok_count++] = {TK_IDENT, OP_ADD, col, static_cast<u16>(j - i), 0.0};
                i = j;
                continue;
            }
            if (c == '(') { toks[tok_count++] = {TK_LP, OP_ADD, col, 1u, 0.0}; ++i; continue; }
            if (c == ')') { toks[tok_count++] = {TK_RP, OP_ADD, col, 1u, 0.0}; ++i; continue; }
            if (c == ',') { toks[tok_count++] = {TK_COMMA, OP_ADD, col, 1u, 0.0}; ++i; continue; }
            if (c == '?') { toks[tok_count++] = {TK_Q, OP_ADD, col, 1u, 0.0}; ++i; continue; }
            if (c == ':') { toks[tok_count++] = {TK_COLON, OP_ADD, col, 1u, 0.0}; ++i; continue; }
            if (i + 1u < src_len) {
                const char n = src[i + 1u];
                if (c == '<' && n == '=') { toks[tok_count++] = {TK_OP, OP_LE, col, 2u, 0.0}; i += 2u; continue; }
                if (c == '>' && n == '=') { toks[tok_count++] = {TK_OP, OP_GE, col, 2u, 0.0}; i += 2u; continue; }
                if (c == '=' && n == '=') { toks[tok_count++] = {TK_OP, OP_EQ, col, 2u, 0.0}; i += 2u; continue; }
                if (c == '!' && n == '=') { toks[tok_count++] = {TK_OP, OP_NE, col, 2u, 0.0}; i += 2u; continue; }
                if (c == '&' && n == '&') { toks[tok_count++] = {TK_OP, OP_AND, col, 2u, 0.0}; i += 2u; continue; }
                if (c == '|' && n == '|') { toks[tok_count++] = {TK_OP, OP_OR, col, 2u, 0.0}; i += 2u; continue; }
            }
            OpId op;
            switch (c) {
                case '+': op = OP_ADD; break;
                case '-': op = OP_SUB; break;
                case '*': op = OP_MUL; break;
                case '/': op = OP_DIV; break;
                case '%': op = OP_MOD; break;
                case '^': op = OP_POW; break;
                case '<': op = OP_LT; break;
                case '>': op = OP_GT; break;
                case '!': op = OP_UNOT; break;
                default: return fail(STATUS_SYNTAX_ERROR, col);
            }
            toks[tok_count++] = {TK_OP, op, col, 1u, 0.0};
            ++i;
        }
        toks[tok_count++] = {TK_EOF, OP_ADD, static_cast<u16>(src_len), 0u, 0.0};
        return true;
    }

    const Tok& peek() const noexcept { return toks[pos]; }
    const Tok& next() noexcept { return toks[pos < tok_count - 1u ? pos++ : pos]; }

    u16 add_node(const AstNode& node) noexcept {
        if (ast_count >= MAX_AST_NODES) { fail(STATUS_EXPR_TOO_COMPLEX, node.col); return 0u; }
        const u16 idx = ast_count++;
        ast_nodes[idx] = node;
        return idx;
    }

    u16 parse_ternary(u32 d) noexcept {
        if (d > MAX_AST_DEPTH) { fail(STATUS_EXPR_TOO_COMPLEX, peek().start); return 0u; }
        u16 cond = parse_or(d + 1u);
        if (err.code != STATUS_OK) return 0u;
        if (peek().kind == TK_Q) {
            const u16 col = next().start;
            u16 tb = parse_ternary(d + 1u);
            if (err.code != STATUS_OK) return 0u;
            if (peek().kind != TK_COLON) { fail(STATUS_SYNTAX_ERROR, peek().start); return 0u; }
            next();
            u16 eb = parse_ternary(d + 1u);
            if (err.code != STATUS_OK) return 0u;
            return add_node({AST_TERNARY, 0u, col, 0.0, cond, tb, eb, 0u, 0u});
        }
        return cond;
    }

    u16 parse_or(u32 d) noexcept {
        u16 left = parse_and(d);
        while (err.code == STATUS_OK && peek().kind == TK_OP && peek().op == OP_OR) {
            const u16 col = next().start;
            u16 right = parse_and(d);
            left = add_node({AST_BIN, OP_OR, col, 0.0, left, right, 0u, 0u, 0u});
        }
        return left;
    }

    u16 parse_and(u32 d) noexcept {
        u16 left = parse_eq(d);
        while (err.code == STATUS_OK && peek().kind == TK_OP && peek().op == OP_AND) {
            const u16 col = next().start;
            u16 right = parse_eq(d);
            left = add_node({AST_BIN, OP_AND, col, 0.0, left, right, 0u, 0u, 0u});
        }
        return left;
    }

    u16 parse_eq(u32 d) noexcept {
        u16 left = parse_rel(d);
        while (err.code == STATUS_OK && peek().kind == TK_OP && (peek().op == OP_EQ || peek().op == OP_NE)) {
            const Tok tk = next();
            u16 right = parse_rel(d);
            left = add_node({AST_BIN, tk.op, tk.start, 0.0, left, right, 0u, 0u, 0u});
        }
        return left;
    }

    u16 parse_rel(u32 d) noexcept {
        u16 left = parse_add(d);
        while (err.code == STATUS_OK && peek().kind == TK_OP
            && (peek().op == OP_LT || peek().op == OP_LE || peek().op == OP_GT || peek().op == OP_GE)) {
            const Tok tk = next();
            u16 right = parse_add(d);
            left = add_node({AST_BIN, tk.op, tk.start, 0.0, left, right, 0u, 0u, 0u});
        }
        return left;
    }

    u16 parse_add(u32 d) noexcept {
        u16 left = parse_mul(d);
        while (err.code == STATUS_OK && peek().kind == TK_OP && (peek().op == OP_ADD || peek().op == OP_SUB)) {
            const Tok tk = next();
            u16 right = parse_mul(d);
            left = add_node({AST_BIN, tk.op, tk.start, 0.0, left, right, 0u, 0u, 0u});
        }
        return left;
    }

    u16 parse_mul(u32 d) noexcept {
        u16 left = parse_pow(d);
        while (err.code == STATUS_OK && peek().kind == TK_OP
            && (peek().op == OP_MUL || peek().op == OP_DIV || peek().op == OP_MOD)) {
            const Tok tk = next();
            u16 right = parse_pow(d);
            left = add_node({AST_BIN, tk.op, tk.start, 0.0, left, right, 0u, 0u, 0u});
        }
        return left;
    }

    u16 parse_pow(u32 d) noexcept {
        u16 left = parse_unary(d);
        if (err.code == STATUS_OK && peek().kind == TK_OP && peek().op == OP_POW) {
            const u16 col = next().start;
            u16 right = parse_pow(d + 1u);
            return add_node({AST_BIN, OP_POW, col, 0.0, left, right, 0u, 0u, 0u});
        }
        return left;
    }

    u16 parse_unary(u32 d) noexcept {
        if (d > MAX_AST_DEPTH) { fail(STATUS_EXPR_TOO_COMPLEX, peek().start); return 0u; }
        if (peek().kind == TK_OP && (peek().op == OP_ADD || peek().op == OP_SUB || peek().op == OP_UNOT)) {
            const Tok tk = next();
            const OpId uop = tk.op == OP_ADD ? OP_UPLUS : (tk.op == OP_SUB ? OP_UNEG : OP_UNOT);
            u16 arg = parse_unary(d + 1u);
            return add_node({AST_UNARY, uop, tk.start, 0.0, arg, 0u, 0u, 0u, 0u});
        }
        return parse_primary(d);
    }

    u16 parse_primary(u32 d) noexcept {
        if (d > MAX_AST_DEPTH) { fail(STATUS_EXPR_TOO_COMPLEX, peek().start); return 0u; }
        const Tok tk = peek();
        if (tk.kind == TK_NUM) {
            next();
            return add_node({AST_NUM, 0u, tk.start, tk.num, 0u, 0u, 0u, 0u, 0u});
        }
        if (tk.kind == TK_LP) {
            next();
            u16 inner = parse_ternary(d + 1u);
            if (err.code != STATUS_OK) return 0u;
            if (peek().kind != TK_RP) { fail(STATUS_SYNTAX_ERROR, peek().start); return 0u; }
            next();
            return inner;
        }
        if (tk.kind == TK_IDENT) {
            next();
            const char* id = src + tk.start;
            const u32 id_len = tk.len;
            if (peek().kind == TK_LP) {
                next();
                FnId fn_id = FN_SIN;
                u8 min_a = 0, max_a = 0;
                if (!lookup_func(id, id_len, fn_id, min_a, max_a)) {
                    fail(STATUS_UNKNOWN_FUNC, tk.start);
                    return 0u;
                }
                u16 args[4] = {0, 0, 0, 0};
                u8 argc = 0;
                if (peek().kind != TK_RP) {
                    while (true) {
                        if (argc >= 4u) { fail(STATUS_BAD_ARITY, tk.start); return 0u; }
                        args[argc++] = parse_ternary(d + 1u);
                        if (err.code != STATUS_OK) return 0u;
                        if (peek().kind == TK_COMMA) { next(); continue; }
                        break;
                    }
                }
                if (peek().kind != TK_RP) { fail(STATUS_SYNTAX_ERROR, peek().start); return 0u; }
                next();
                if (argc < min_a || argc > max_a) { fail(STATUS_BAD_ARITY, tk.start); return 0u; }
                return add_node({AST_CALL, fn_id, tk.start, 0.0, args[0], args[1], args[2], args[3], argc});
            }
            if (str_eq(id, id_len, "pi") || str_eq(id, id_len, "PI")) return add_node({AST_NUM, 0u, tk.start, K_PI, 0, 0, 0, 0, 0});
            if (str_eq(id, id_len, "tau") || str_eq(id, id_len, "TAU")) return add_node({AST_NUM, 0u, tk.start, K_TAU, 0, 0, 0, 0, 0});
            if (str_eq(id, id_len, "e") || str_eq(id, id_len, "E")) return add_node({AST_NUM, 0u, tk.start, K_E, 0, 0, 0, 0, 0});
            if (str_eq(id, id_len, "phi") || str_eq(id, id_len, "PHI")) return add_node({AST_NUM, 0u, tk.start, K_PHI, 0, 0, 0, 0, 0});
            if (str_eq(id, id_len, "t")) return add_node({AST_VAR, VAR_T, tk.start, 0.0, 0, 0, 0, 0, 0});
            if (str_eq(id, id_len, "s")) return add_node({AST_VAR, VAR_S, tk.start, 0.0, 0, 0, 0, 0, 0});
            if (str_eq(id, id_len, "i")) return add_node({AST_VAR, VAR_I, tk.start, 0.0, 0, 0, 0, 0, 0});
            if (str_eq(id, id_len, "n")) return add_node({AST_VAR, VAR_N, tk.start, 0.0, 0, 0, 0, 0, 0});
            if (str_eq(id, id_len, "u")) return add_node({AST_VAR, VAR_U, tk.start, 0.0, 0, 0, 0, 0, 0});
            if (str_eq(id, id_len, "v")) return add_node({AST_VAR, VAR_V, tk.start, 0.0, 0, 0, 0, 0, 0});
            fail(STATUS_UNKNOWN_IDENT, tk.start);
            return 0u;
        }
        fail(STATUS_SYNTAX_ERROR, tk.start);
        return 0u;
    }

    bool emit_ins(BcPool& pool, u8 op, u8 arg, u16 col, u16 imm, u32& out_idx) noexcept {
        if (pool.op_count >= MAX_BC_POOL) return fail(STATUS_EXPR_TOO_COMPLEX, col);
        out_idx = pool.op_count++;
        pool.ops[out_idx] = {op, arg, col, imm, 0u};
        return true;
    }

    bool emit_bc(u16 idx, BcPool& pool, u32 bc_base, u32 const_base) noexcept {
        const AstNode& nd = ast_nodes[idx];
        u32 ins_idx = 0;
        switch (nd.kind) {
            case AST_NUM: {
                if (pool.const_count >= MAX_CONST_POOL) return fail(STATUS_EXPR_TOO_COMPLEX, nd.col);
                const u16 cidx = static_cast<u16>(pool.const_count - const_base);
                pool.consts[pool.const_count++] = nd.val;
                return emit_ins(pool, BC_NUM, 0u, nd.col, cidx, ins_idx);
            }
            case AST_VAR: {
                const u8 vop = static_cast<u8>(BC_VAR_T + (nd.sub <= VAR_V ? nd.sub : VAR_V));
                return emit_ins(pool, vop, 0u, nd.col, 0u, ins_idx);
            }
            case AST_UNARY: {
                if (!emit_bc(nd.a, pool, bc_base, const_base)) return false;
                const u8 uop = nd.sub == OP_UPLUS ? BC_UPLUS : (nd.sub == OP_UNEG ? BC_UNEG : BC_UNOT);
                return emit_ins(pool, uop, 0u, nd.col, 0u, ins_idx);
            }
            case AST_TERNARY: {
                if (!emit_bc(nd.a, pool, bc_base, const_base)) return false;
                u32 jz_idx = 0;
                if (!emit_ins(pool, BC_JZ, 0u, nd.col, 0u, jz_idx)) return false;
                if (!emit_bc(nd.b, pool, bc_base, const_base)) return false;
                u32 jmp_idx = 0;
                if (!emit_ins(pool, BC_JMP, 0u, nd.col, 0u, jmp_idx)) return false;
                pool.ops[jz_idx].imm = static_cast<u16>(pool.op_count - bc_base);
                if (!emit_bc(nd.c, pool, bc_base, const_base)) return false;
                pool.ops[jmp_idx].imm = static_cast<u16>(pool.op_count - bc_base);
                return true;
            }
            case AST_BIN: {
                if (nd.sub == OP_AND || nd.sub == OP_OR) {
                    if (!emit_bc(nd.a, pool, bc_base, const_base)) return false;
                    u32 sc_idx = 0;
                    const u8 sc_op = nd.sub == OP_AND ? BC_AND_SC : BC_OR_SC;
                    if (!emit_ins(pool, sc_op, 0u, nd.col, 0u, sc_idx)) return false;
                    if (!emit_bc(nd.b, pool, bc_base, const_base)) return false;
                    if (!emit_ins(pool, BC_BOOL, 0u, nd.col, 0u, ins_idx)) return false;
                    pool.ops[sc_idx].imm = static_cast<u16>(pool.op_count - bc_base);
                    return true;
                }
                if (!emit_bc(nd.a, pool, bc_base, const_base)) return false;
                if (!emit_bc(nd.b, pool, bc_base, const_base)) return false;
                u8 bop = BC_NE;
                switch (nd.sub) {
                    case OP_ADD: bop = BC_ADD; break;
                    case OP_SUB: bop = BC_SUB; break;
                    case OP_MUL: bop = BC_MUL; break;
                    case OP_DIV: bop = BC_DIV; break;
                    case OP_MOD: bop = BC_MOD; break;
                    case OP_POW: bop = BC_POW; break;
                    case OP_LT:  bop = BC_LT; break;
                    case OP_LE:  bop = BC_LE; break;
                    case OP_GT:  bop = BC_GT; break;
                    case OP_GE:  bop = BC_GE; break;
                    case OP_EQ:  bop = BC_EQ; break;
                    default:     bop = BC_NE; break;
                }
                return emit_ins(pool, bop, 0u, nd.col, 0u, ins_idx);
            }
            case AST_CALL: {
                const u16 idxs[4] = {nd.a, nd.b, nd.c, nd.d};
                for (u8 k = 0; k < nd.arg_count; ++k) {
                    if (!emit_bc(idxs[k], pool, bc_base, const_base)) return false;
                }
                return emit_ins(pool, static_cast<u8>(BC_FN_BASE + nd.sub), nd.arg_count, nd.col, 0u, ins_idx);
            }
        }
        return false;
    }

    bool try_fold_node(u16 idx, double& out) noexcept {
        const AstNode& nd = ast_nodes[idx];
        switch (nd.kind) {
            case AST_NUM:
                out = nd.val;
                return true;
            case AST_VAR:
                return false;
            case AST_UNARY: {
                double a = 0.0;
                if (!try_fold_node(nd.a, a)) return false;
                double r = a;
                if (nd.sub == OP_UNEG) r = -a;
                else if (nd.sub == OP_UNOT) r = (a == 0.0) ? 1.0 : 0.0;
                if (!k_isfinite(r)) return false;
                ast_nodes[idx] = {AST_NUM, 0u, nd.col, r, 0u, 0u, 0u, 0u, 0u};
                out = r;
                return true;
            }
            case AST_BIN: {
                if (nd.sub == OP_AND || nd.sub == OP_OR) {
                    double a = 0.0;
                    if (try_fold_node(nd.a, a)) {
                        if (nd.sub == OP_AND && a == 0.0) {
                            ast_nodes[idx] = {AST_NUM, 0u, nd.col, 0.0, 0u, 0u, 0u, 0u, 0u};
                            out = 0.0;
                            return true;
                        }
                        if (nd.sub == OP_OR && a != 0.0) {
                            ast_nodes[idx] = {AST_NUM, 0u, nd.col, 1.0, 0u, 0u, 0u, 0u, 0u};
                            out = 1.0;
                            return true;
                        }
                        double b = 0.0;
                        if (try_fold_node(nd.b, b)) {
                            const double r = (b != 0.0) ? 1.0 : 0.0;
                            ast_nodes[idx] = {AST_NUM, 0u, nd.col, r, 0u, 0u, 0u, 0u, 0u};
                            out = r;
                            return true;
                        }
                    } else {
                        double dummy = 0.0;
                        (void)try_fold_node(nd.b, dummy);
                    }
                    return false;
                }
                double a = 0.0, b = 0.0;
                const bool ca = try_fold_node(nd.a, a);
                const bool cb = try_fold_node(nd.b, b);
                if (!ca || !cb) return false;
                double r = 0.0;
                switch (nd.sub) {
                    case OP_ADD: r = a + b; break;
                    case OP_SUB: r = a - b; break;
                    case OP_MUL: r = a * b; break;
                    case OP_DIV: if (b == 0.0) return false; r = a / b; break;
                    case OP_MOD: if (b == 0.0) return false; r = k_fmod(a, b); break;
                    case OP_POW: r = k_pow(a, b); break;
                    case OP_LT:  r = a < b ? 1.0 : 0.0; break;
                    case OP_LE:  r = a <= b ? 1.0 : 0.0; break;
                    case OP_GT:  r = a > b ? 1.0 : 0.0; break;
                    case OP_GE:  r = a >= b ? 1.0 : 0.0; break;
                    case OP_EQ:  r = a == b ? 1.0 : 0.0; break;
                    default:     r = a != b ? 1.0 : 0.0; break;
                }
                if (!k_isfinite(r)) return false;
                ast_nodes[idx] = {AST_NUM, 0u, nd.col, r, 0u, 0u, 0u, 0u, 0u};
                out = r;
                return true;
            }
            case AST_TERNARY: {
                double c = 0.0;
                if (try_fold_node(nd.a, c)) {
                    const u16 chosen = (c != 0.0) ? nd.b : nd.c;
                    double r = 0.0;
                    if (try_fold_node(chosen, r)) {
                        ast_nodes[idx] = {AST_NUM, 0u, nd.col, r, 0u, 0u, 0u, 0u, 0u};
                        out = r;
                        return true;
                    }
                    ast_nodes[idx] = ast_nodes[chosen];
                    return false;
                }
                double d1 = 0.0, d2 = 0.0;
                (void)try_fold_node(nd.b, d1);
                (void)try_fold_node(nd.c, d2);
                return false;
            }
            case AST_CALL: {
                const u16 idxs[4] = {nd.a, nd.b, nd.c, nd.d};
                double args[4] = {0.0, 0.0, 0.0, 0.0};
                bool all_const = true;
                for (u8 k = 0; k < nd.arg_count; ++k) {
                    if (!try_fold_node(idxs[k], args[k])) all_const = false;
                }
                if (!all_const) return false;
                const FnId fn = static_cast<FnId>(nd.sub);
                if (fn >= FN_SX) return false;
                double r = 0.0;
                switch (fn) {
                    case FN_SIN: r = k_sin(args[0]); break;
                    case FN_COS: r = k_cos(args[0]); break;
                    case FN_TAN: r = k_tan(args[0]); break;
                    case FN_ASIN: r = k_asin(args[0]); break;
                    case FN_ACOS: r = k_acos(args[0]); break;
                    case FN_ATAN: r = k_atan(args[0]); break;
                    case FN_ATAN2: r = k_atan2(args[0], args[1]); break;
                    case FN_SINH: r = k_sinh(args[0]); break;
                    case FN_COSH: r = k_cosh(args[0]); break;
                    case FN_TANH: r = k_tanh(args[0]); break;
                    case FN_EXP: r = k_exp(args[0]); break;
                    case FN_LOG: r = k_log(args[0]); break;
                    case FN_LOG2: r = k_log2(args[0]); break;
                    case FN_LOG10: r = k_log10(args[0]); break;
                    case FN_SQRT: r = k_sqrt(args[0]); break;
                    case FN_CBRT: r = k_cbrt(args[0]); break;
                    case FN_POW: r = k_pow(args[0], args[1]); break;
                    case FN_HYPOT: r = k_hypot(args[0], args[1]); break;
                    case FN_ABS: r = k_abs(args[0]); break;
                    case FN_SIGN: r = k_sign(args[0]); break;
                    case FN_FLOOR: r = k_floor(args[0]); break;
                    case FN_CEIL: r = k_ceil(args[0]); break;
                    case FN_ROUND: r = k_round_js(args[0]); break;
                    case FN_FRACT: r = args[0] - k_floor(args[0]); break;
                    case FN_MOD: {
                        if (args[1] == 0.0) return false;
                        const double rem = k_fmod(args[0], args[1]);
                        r = k_fmod(rem + args[1], args[1]);
                        break;
                    }
                    case FN_MIN: {
                        double m = args[0];
                        for (u8 k = 1u; k < nd.arg_count; ++k) if (args[k] < m) m = args[k];
                        r = m;
                        break;
                    }
                    case FN_MAX: {
                        double m = args[0];
                        for (u8 k = 1u; k < nd.arg_count; ++k) if (args[k] > m) m = args[k];
                        r = m;
                        break;
                    }
                    case FN_CLAMP: {
                        const double lo = k_min(args[1], args[2]), hi = k_max(args[1], args[2]);
                        r = k_clamp(args[0], lo, hi);
                        break;
                    }
                    case FN_LERP: r = args[0] + (args[1] - args[0]) * args[2]; break;
                    case FN_STEP: r = args[1] < args[0] ? 0.0 : 1.0; break;
                    case FN_SMOOTHSTEP: {
                        if (args[0] == args[1]) return false;
                        const double q = k_clamp((args[2] - args[0]) / (args[1] - args[0]), 0.0, 1.0);
                        r = q * q * (3.0 - 2.0 * q);
                        break;
                    }
                    case FN_SMOOTHERSTEP: {
                        if (args[0] == args[1]) return false;
                        r = quintic_smoothstep((args[2] - args[0]) / (args[1] - args[0]));
                        break;
                    }
                    case FN_NOISE2D: r = k_noise2d(args[0], args[1]); break;
                    case FN_FBM2D: r = k_fbm2d(args[0], args[1], nd.arg_count >= 3u ? args[2] : 3.0); break;
                    default: return false;
                }
                if (!k_isfinite(r)) return false;
                ast_nodes[idx] = {AST_NUM, 0u, nd.col, r, 0u, 0u, 0u, 0u, 0u};
                out = r;
                return true;
            }
        }
        return false;
    }

    bool compile(const char* s, u32 len, BcPool& pool, CompiledExpr& target) noexcept {
        src = s; src_len = len; pos = 0; ast_count = 0; err = {STATUS_OK, 0};
        if (!tokenize()) return false;
        if (peek().kind == TK_EOF) return fail(STATUS_SYNTAX_ERROR, 0u);
        const u16 root = parse_ternary(0u);
        if (err.code != STATUS_OK) return false;
        if (peek().kind != TK_EOF) return fail(STATUS_SYNTAX_ERROR, peek().start);
        double folded = 0.0;
        const bool is_const = try_fold_node(root, folded);
        const u32 bc_base = pool.op_count;
        const u32 const_base = pool.const_count;
        if (!emit_bc(root, pool, bc_base, const_base)) return false;
        target.bc_off = bc_base;
        target.bc_len = pool.op_count - bc_base;
        target.const_off = const_base;
        target.is_const = is_const;
        target.const_val = folded;
        bool can_vec2 = !is_const && target.bc_len <= 128u;
        bool uses_beam = false;
        for (u32 k = 0; k < target.bc_len; ++k) {
            const u8 op = pool.ops[bc_base + k].op;
            if (op == BC_VAR_I || op == BC_VAR_N || op == BC_VAR_U || op == BC_VAR_V) uses_beam = true;
            if (op == BC_JZ || op == BC_JMP || op == BC_AND_SC || op == BC_OR_SC || op == BC_MOD || op == BC_POW) {
                can_vec2 = false;
            } else if (op >= BC_FN_BASE) {
                const FnId fn = static_cast<FnId>(op - BC_FN_BASE);
                if (fn != FN_SIN && fn != FN_COS && fn != FN_ABS && fn != FN_SQRT && fn != FN_FLOOR
                    && fn != FN_CEIL && fn != FN_ROUND && fn != FN_FRACT && fn != FN_MIN && fn != FN_MAX
                    && fn != FN_CLAMP && fn != FN_LERP && fn != FN_NOISE2D && fn != FN_FBM2D) {
                    can_vec2 = false;
                }
            }
        }
        target.can_vec2 = can_vec2;
        target.uses_beam_var = uses_beam;
        return true;
    }
};

struct EvalEnv {
    double t, s, i, n, u, v;
    const GuideSpine* spine;
    const SpineSample* spine_cache_ptr = nullptr;
    u64 spine_cache_t_bits = 0;
    SpineSample spine_cache{};

    const SpineSample& sample_spine(double raw_t) noexcept {
        const u64 tb = f64_to_bits(raw_t);
        if (spine_cache_ptr != nullptr && spine_cache_t_bits == tb) return *spine_cache_ptr;
        spine_cache = spine->sample(raw_t);
        spine_cache_t_bits = tb;
        spine_cache_ptr = &spine_cache;
        return spine_cache;
    }
};

inline double eval_bc(const BcPool& pool, const CompiledExpr& expr, EvalEnv& env, ExprErr& err) noexcept {
    if (expr.is_const) return expr.const_val;
    const BcInstr* ops = pool.ops + expr.bc_off;
    const double* consts = pool.consts + expr.const_off;
    const u32 len = expr.bc_len;
    double stk[128];
    u32 sp = 0;
    u32 pc = 0;

    while (pc < len) {
        const BcInstr ins = ops[pc++];
        const u8 op = ins.op;
        auto chk = [&](double val) noexcept -> double {
            if (!k_isfinite(val)) {
                err = {STATUS_NON_FINITE_VALUE, ins.col};
                return 0.0;
            }
            return val;
        };

        switch (op) {
            case BC_NUM:   stk[sp++] = consts[ins.imm]; break;
            case BC_VAR_T: stk[sp++] = env.t; break;
            case BC_VAR_S: stk[sp++] = env.s; break;
            case BC_VAR_I: stk[sp++] = env.i; break;
            case BC_VAR_N: stk[sp++] = env.n; break;
            case BC_VAR_U: stk[sp++] = env.u; break;
            case BC_VAR_V: stk[sp++] = env.v; break;

            case BC_UPLUS: break;
            case BC_UNEG:  stk[sp - 1u] = -stk[sp - 1u]; break;
            case BC_UNOT:  stk[sp - 1u] = stk[sp - 1u] == 0.0 ? 1.0 : 0.0; break;

            case BC_JZ: {
                const double c = stk[--sp];
                if (c == 0.0) pc = ins.imm;
                break;
            }
            case BC_JMP: pc = ins.imm; break;
            case BC_AND_SC: {
                if (stk[sp - 1u] == 0.0) {
                    stk[sp - 1u] = 0.0;
                    pc = ins.imm;
                } else {
                    --sp;
                }
                break;
            }
            case BC_OR_SC: {
                if (stk[sp - 1u] != 0.0) {
                    stk[sp - 1u] = 1.0;
                    pc = ins.imm;
                } else {
                    --sp;
                }
                break;
            }
            case BC_BOOL:
                stk[sp - 1u] = stk[sp - 1u] != 0.0 ? 1.0 : 0.0;
                break;

            case BC_ADD: {
                const double r = stk[--sp];
                const double v = stk[sp - 1u] + r;
                if (__builtin_expect(!k_isfinite(v), 0)) { err = {STATUS_NON_FINITE_VALUE, ins.col}; return 0.0; }
                stk[sp - 1u] = v;
                break;
            }
            case BC_SUB: {
                const double r = stk[--sp];
                const double v = stk[sp - 1u] - r;
                if (__builtin_expect(!k_isfinite(v), 0)) { err = {STATUS_NON_FINITE_VALUE, ins.col}; return 0.0; }
                stk[sp - 1u] = v;
                break;
            }
            case BC_MUL: {
                const double r = stk[--sp];
                const double v = stk[sp - 1u] * r;
                if (__builtin_expect(!k_isfinite(v), 0)) { err = {STATUS_NON_FINITE_VALUE, ins.col}; return 0.0; }
                stk[sp - 1u] = v;
                break;
            }
            case BC_DIV: {
                const double r = stk[--sp];
                if (__builtin_expect(r == 0.0, 0)) { err = {STATUS_DIV_BY_ZERO, ins.col}; return 0.0; }
                const double v = stk[sp - 1u] / r;
                if (__builtin_expect(!k_isfinite(v), 0)) { err = {STATUS_NON_FINITE_VALUE, ins.col}; return 0.0; }
                stk[sp - 1u] = v;
                break;
            }
            case BC_MOD: {
                const double r = stk[--sp];
                if (__builtin_expect(r == 0.0, 0)) { err = {STATUS_DIV_BY_ZERO, ins.col}; return 0.0; }
                const double v = k_fmod(stk[sp - 1u], r);
                if (__builtin_expect(!k_isfinite(v), 0)) { err = {STATUS_NON_FINITE_VALUE, ins.col}; return 0.0; }
                stk[sp - 1u] = v;
                break;
            }
            case BC_POW: {
                const double r = stk[--sp];
                const double v = k_pow(stk[sp - 1u], r);
                if (__builtin_expect(!k_isfinite(v), 0)) { err = {STATUS_NON_FINITE_VALUE, ins.col}; return 0.0; }
                stk[sp - 1u] = v;
                break;
            }
            case BC_LT:  { const double r = stk[--sp]; stk[sp - 1u] = stk[sp - 1u] < r ? 1.0 : 0.0; break; }
            case BC_LE:  { const double r = stk[--sp]; stk[sp - 1u] = stk[sp - 1u] <= r ? 1.0 : 0.0; break; }
            case BC_GT:  { const double r = stk[--sp]; stk[sp - 1u] = stk[sp - 1u] > r ? 1.0 : 0.0; break; }
            case BC_GE:  { const double r = stk[--sp]; stk[sp - 1u] = stk[sp - 1u] >= r ? 1.0 : 0.0; break; }
            case BC_EQ:  { const double r = stk[--sp]; stk[sp - 1u] = stk[sp - 1u] == r ? 1.0 : 0.0; break; }
            case BC_NE:  { const double r = stk[--sp]; stk[sp - 1u] = stk[sp - 1u] != r ? 1.0 : 0.0; break; }

            default: {
                const u8 argc = ins.arg;
                sp -= argc;
                const double* a = stk + sp;
                double res = 0.0;
                switch (static_cast<FnId>(op - BC_FN_BASE)) {
                    case FN_SIN: res = k_sin(a[0]); break;
                    case FN_COS: res = k_cos(a[0]); break;
                    case FN_TAN: res = chk(k_tan(a[0])); break;
                    case FN_ASIN: res = chk(k_asin(a[0])); break;
                    case FN_ACOS: res = chk(k_acos(a[0])); break;
                    case FN_ATAN: res = k_atan(a[0]); break;
                    case FN_ATAN2: res = k_atan2(a[0], a[1]); break;
                    case FN_SINH: res = chk(k_sinh(a[0])); break;
                    case FN_COSH: res = chk(k_cosh(a[0])); break;
                    case FN_TANH: res = k_tanh(a[0]); break;
                    case FN_EXP: res = chk(k_exp(a[0])); break;
                    case FN_LOG: res = chk(k_log(a[0])); break;
                    case FN_LOG2: res = chk(k_log2(a[0])); break;
                    case FN_LOG10: res = chk(k_log10(a[0])); break;
                    case FN_SQRT: res = chk(k_sqrt(a[0])); break;
                    case FN_CBRT: res = k_cbrt(a[0]); break;
                    case FN_POW: res = chk(k_pow(a[0], a[1])); break;
                    case FN_HYPOT: res = chk(k_hypot(a[0], a[1])); break;
                    case FN_ABS: res = k_abs(a[0]); break;
                    case FN_SIGN: res = k_sign(a[0]); break;
                    case FN_FLOOR: res = k_floor(a[0]); break;
                    case FN_CEIL: res = k_ceil(a[0]); break;
                    case FN_ROUND: res = k_round_js(a[0]); break;
                    case FN_FRACT: res = a[0] - k_floor(a[0]); break;
                    case FN_MOD: {
                        if (a[1] == 0.0) { err = {STATUS_DIV_BY_ZERO, ins.col}; return 0.0; }
                        const double rem = k_fmod(a[0], a[1]);
                        res = chk(k_fmod(rem + a[1], a[1]));
                        break;
                    }
                    case FN_MIN: {
                        double m = a[0];
                        for (u8 k = 1u; k < argc; ++k) if (a[k] < m) m = a[k];
                        res = m;
                        break;
                    }
                    case FN_MAX: {
                        double m = a[0];
                        for (u8 k = 1u; k < argc; ++k) if (a[k] > m) m = a[k];
                        res = m;
                        break;
                    }
                    case FN_CLAMP: {
                        const double lo = k_min(a[1], a[2]), hi = k_max(a[1], a[2]);
                        res = k_clamp(a[0], lo, hi);
                        break;
                    }
                    case FN_LERP: res = chk(a[0] + (a[1] - a[0]) * a[2]); break;
                    case FN_STEP: res = a[1] < a[0] ? 0.0 : 1.0; break;
                    case FN_SMOOTHSTEP: {
                        if (a[0] == a[1]) { err = {STATUS_DIV_BY_ZERO, ins.col}; return 0.0; }
                        const double r = k_clamp((a[2] - a[0]) / (a[1] - a[0]), 0.0, 1.0);
                        res = r * r * (3.0 - 2.0 * r);
                        break;
                    }
                    case FN_SMOOTHERSTEP: {
                        if (a[0] == a[1]) { err = {STATUS_DIV_BY_ZERO, ins.col}; return 0.0; }
                        res = quintic_smoothstep((a[2] - a[0]) / (a[1] - a[0]));
                        break;
                    }
                    case FN_NOISE2D: res = k_noise2d(a[0], a[1]); break;
                    case FN_FBM2D: res = k_fbm2d(a[0], a[1], argc >= 3u ? a[2] : 3.0); break;
                    case FN_SX: res = env.sample_spine(a[0]).x; break;
                    case FN_SY: res = env.sample_spine(a[0]).y; break;
                    case FN_TX: res = env.sample_spine(a[0]).tx; break;
                    case FN_TY: res = env.sample_spine(a[0]).ty; break;
                    case FN_NX: res = env.sample_spine(a[0]).nx; break;
                    case FN_NY: res = env.sample_spine(a[0]).ny; break;
                    case FN_AX:
                    case FN_AY: {
                        i32 k = static_cast<i32>(k_round_js(a[0]));
                        if (k < 0) k = 0;
                        if (k >= static_cast<i32>(env.spine->count)) k = static_cast<i32>(env.spine->count) - 1;
                        res = (static_cast<FnId>(op - BC_FN_BASE) == FN_AX) ? env.spine->pts[k].x : env.spine->pts[k].y;
                        break;
                    }
                }
                if (err.code != STATUS_OK) return 0.0;
                stk[sp++] = res;
                break;
            }
        }
    }
    return sp > 0u ? stk[sp - 1u] : 0.0;
}

#if defined(__wasm_simd128__)
// Vertical 2-sample SIMD128 evaluator for branchless expressions.
// Returns true iff both lanes succeeded finitely; returns false so caller re-evaluates via scalar for exact error/col.
inline bool eval_bc_x2(
    const BcPool& pool, const CompiledExpr& expr,
    v128_t vt, v128_t vs, double bi_d, double n_d, double u_d, double v_d,
    v128_t& out_res
) noexcept {
    if (expr.is_const) { out_res = wasm_f64x2_splat(expr.const_val); return true; }
    const BcInstr* ops = pool.ops + expr.bc_off;
    const double* consts = pool.consts + expr.const_off;
    const u32 len = expr.bc_len;
    const v128_t vi = wasm_f64x2_splat(bi_d);
    const v128_t vn = wasm_f64x2_splat(n_d);
    const v128_t vu = wasm_f64x2_splat(u_d);
    const v128_t vv = wasm_f64x2_splat(v_d);
    const v128_t vinf = wasm_f64x2_splat(k_inf());
    const v128_t vzero = wasm_f64x2_splat(0.0);
    const v128_t vone = wasm_f64x2_splat(1.0);
    v128_t stk[128];
    u32 sp = 0;

    auto all_finite = [&](v128_t x) noexcept -> bool {
        return wasm_i64x2_all_true(wasm_f64x2_lt(wasm_f64x2_abs(x), vinf));
    };

    for (u32 pc = 0; pc < len; ++pc) {
        const BcInstr ins = ops[pc];
        const u8 op = ins.op;
        switch (op) {
            case BC_NUM:   stk[sp++] = wasm_f64x2_splat(consts[ins.imm]); break;
            case BC_VAR_T: stk[sp++] = vt; break;
            case BC_VAR_S: stk[sp++] = vs; break;
            case BC_VAR_I: stk[sp++] = vi; break;
            case BC_VAR_N: stk[sp++] = vn; break;
            case BC_VAR_U: stk[sp++] = vu; break;
            case BC_VAR_V: stk[sp++] = vv; break;
            case BC_UPLUS: break;
            case BC_UNEG:  stk[sp - 1u] = wasm_f64x2_neg(stk[sp - 1u]); break;
            case BC_UNOT:  stk[sp - 1u] = wasm_v128_bitselect(vone, vzero, wasm_f64x2_eq(stk[sp - 1u], vzero)); break;
            case BC_BOOL:  stk[sp - 1u] = wasm_v128_bitselect(vone, vzero, wasm_f64x2_ne(stk[sp - 1u], vzero)); break;
            case BC_ADD: {
                const v128_t r = stk[--sp];
                const v128_t v = wasm_f64x2_add(stk[sp - 1u], r);
                if (__builtin_expect(!all_finite(v), 0)) return false;
                stk[sp - 1u] = v;
                break;
            }
            case BC_SUB: {
                const v128_t r = stk[--sp];
                const v128_t v = wasm_f64x2_sub(stk[sp - 1u], r);
                if (__builtin_expect(!all_finite(v), 0)) return false;
                stk[sp - 1u] = v;
                break;
            }
            case BC_MUL: {
                const v128_t r = stk[--sp];
                const v128_t v = wasm_f64x2_mul(stk[sp - 1u], r);
                if (__builtin_expect(!all_finite(v), 0)) return false;
                stk[sp - 1u] = v;
                break;
            }
            case BC_DIV: {
                const v128_t r = stk[--sp];
                if (__builtin_expect(wasm_v128_any_true(wasm_f64x2_eq(r, vzero)), 0)) return false;
                const v128_t v = wasm_f64x2_div(stk[sp - 1u], r);
                if (__builtin_expect(!all_finite(v), 0)) return false;
                stk[sp - 1u] = v;
                break;
            }
            case BC_LT: { const v128_t r = stk[--sp]; stk[sp - 1u] = wasm_v128_bitselect(vone, vzero, wasm_f64x2_lt(stk[sp - 1u], r)); break; }
            case BC_LE: { const v128_t r = stk[--sp]; stk[sp - 1u] = wasm_v128_bitselect(vone, vzero, wasm_f64x2_le(stk[sp - 1u], r)); break; }
            case BC_GT: { const v128_t r = stk[--sp]; stk[sp - 1u] = wasm_v128_bitselect(vone, vzero, wasm_f64x2_gt(stk[sp - 1u], r)); break; }
            case BC_GE: { const v128_t r = stk[--sp]; stk[sp - 1u] = wasm_v128_bitselect(vone, vzero, wasm_f64x2_ge(stk[sp - 1u], r)); break; }
            case BC_EQ: { const v128_t r = stk[--sp]; stk[sp - 1u] = wasm_v128_bitselect(vone, vzero, wasm_f64x2_eq(stk[sp - 1u], r)); break; }
            case BC_NE: { const v128_t r = stk[--sp]; stk[sp - 1u] = wasm_v128_bitselect(vone, vzero, wasm_f64x2_ne(stk[sp - 1u], r)); break; }
            default: {
                const u8 argc = ins.arg;
                sp -= argc;
                const v128_t* a = stk + sp;
                v128_t res = vzero;
                switch (static_cast<FnId>(op - BC_FN_BASE)) {
                    case FN_SIN: res = k_sincos_lane_x2(a[0], false); break;
                    case FN_COS: res = k_sincos_lane_x2(a[0], true); break;
                    case FN_ABS: res = wasm_f64x2_abs(a[0]); break;
                    case FN_SQRT: {
                        if (__builtin_expect(wasm_v128_any_true(wasm_f64x2_lt(a[0], vzero)), 0)) return false;
                        res = wasm_f64x2_sqrt(a[0]);
                        break;
                    }
                    case FN_FLOOR: res = wasm_f64x2_floor(a[0]); break;
                    case FN_CEIL:  res = wasm_f64x2_ceil(a[0]); break;
                    case FN_ROUND: res = wasm_f64x2_floor(wasm_f64x2_add(a[0], wasm_f64x2_splat(0.5))); break;
                    case FN_FRACT: res = wasm_f64x2_sub(a[0], wasm_f64x2_floor(a[0])); break;
                    case FN_MIN: {
                        v128_t m = a[0];
                        for (u8 k = 1u; k < argc; ++k) m = wasm_f64x2_pmin(m, a[k]);
                        res = m;
                        break;
                    }
                    case FN_MAX: {
                        v128_t m = a[0];
                        for (u8 k = 1u; k < argc; ++k) m = wasm_f64x2_pmax(m, a[k]);
                        res = m;
                        break;
                    }
                    case FN_CLAMP: {
                        const v128_t lo = wasm_f64x2_pmin(a[1], a[2]);
                        const v128_t hi = wasm_f64x2_pmax(a[1], a[2]);
                        res = wasm_f64x2_pmax(lo, wasm_f64x2_pmin(hi, a[0]));
                        break;
                    }
                    case FN_LERP: {
                        res = wasm_f64x2_add(a[0], wasm_f64x2_mul(wasm_f64x2_sub(a[1], a[0]), a[2]));
                        if (__builtin_expect(!all_finite(res), 0)) return false;
                        break;
                    }
                    case FN_NOISE2D: res = k_noise2d_x2(a[0], a[1]); break;
                    case FN_FBM2D: {
                        const v128_t octv = argc >= 3u ? a[2] : wasm_f64x2_splat(3.0);
                        i32 c0 = static_cast<i32>(k_round_js(wasm_f64x2_extract_lane(octv, 0)));
                        i32 c1 = static_cast<i32>(k_round_js(wasm_f64x2_extract_lane(octv, 1)));
                        if (c0 < 1) c0 = 1;
                        if (c0 > 6) c0 = 6;
                        if (c1 < 1) c1 = 1;
                        if (c1 > 6) c1 = 6;
                        if (c0 != c1) return false;
                        v128_t sum = vzero;
                        double amp = 0.5, freq = 1.0, norm = 0.0;
                        for (i32 o = 0; o < c0; ++o) {
                            const v128_t vf = wasm_f64x2_splat(freq);
                            sum = wasm_f64x2_add(sum, wasm_f64x2_mul(wasm_f64x2_splat(amp), k_noise2d_x2(wasm_f64x2_mul(a[0], vf), wasm_f64x2_mul(a[1], vf))));
                            norm += amp;
                            amp *= 0.5;
                            freq *= 2.02;
                        }
                        res = wasm_f64x2_div(sum, wasm_f64x2_splat(norm));
                        break;
                    }
                    default: return false;
                }
                stk[sp++] = res;
                break;
            }
        }
    }
    out_res = sp > 0u ? stk[sp - 1u] : vzero;
    return true;
}
#endif

// =============================================================================
// 6. Unified Workspace & Entry Points (Shared by Wasm32 & Native C++23)
// =============================================================================

struct FormulaSegCompiled {
    u8 empty;
    double start_t, end_t;
    u32 samples;
    CompiledExpr dx;
    CompiledExpr dy;
};

struct FormulaGroupCompiled {
    u32 beam_count;
    u8 frame; // 0=screen, 1=spine
    GuideSpine spine;
    CompiledExpr opacity;
    u32 seg_count;
    FormulaSegCompiled segs[MAX_SEGMENTS];
    u8 eff_joins[MAX_SEGMENTS]; // 0=jump, 1=sharp, 2=smooth
    double smooth_deltas[MAX_SEGMENTS];
};

struct BackdropWorkspace {
    SculptMesh meshes[3];
    u32 base_slot = 0; // 0..2, zero-initialized so static g_ws stays 100% in .bss (0 bytes in .wasm)
    PackBuilder pack;
    FitScratch fit;
    ExprParser parser;
    BcPool bc_pool;
    FormulaGroupCompiled groups[MAX_GROUPS];
    SpineSample spine_grid[4096];
    double invar_dx[4096];
    double invar_dy[4096];
    Vec2 chain_pts[4096];
    u32 chain_starts[MAX_SEGMENTS + 2u];
    u32 chain_lens[MAX_SEGMENTS + 2u];
    Vec2 sculpt_span[MAX_CHAIN_VERTS + 2u];
};

inline i32 sculpt_commit_base(
    BackdropWorkspace& ws,
    const u8* in_buf, u32 in_len,
    u8* out_buf, u32 out_cap,
    KernelMeta& meta
) noexcept {
    meta = {STATUS_OK, 0, 0, 0, 0, 0, -1, -1, FIELD_NONE, -1};
    SculptDocHeader hdr{};
    u32 pos = 0;
    if (!parse_sculpt_header(in_buf, in_len, pos, hdr)) {
        meta.status = STATUS_INVALID_SOURCE;
        return meta.status;
    }
    SculptMesh* cur = &ws.meshes[0];
    SculptMesh* scratch = &ws.meshes[1];
    generate_base_mesh(hdr, *cur);
    bool needs_refine = false;
    for (u32 i = 0; i < hdr.op_count; ++i) {
        SculptOpData op{};
        if (!parse_sculpt_op(in_buf, in_len, pos, op)) {
            meta.status = STATUS_INVALID_SOURCE;
            return meta.status;
        }
        apply_op_dispatch(cur, scratch, op);
        if (op.mirror) apply_op_dispatch(cur, scratch, mirror_sculpt_op(op));
        if (op.kind == 0u || op.kind == 1u || op.kind == 4u) needs_refine = true;
    }
    if (needs_refine) {
        refine_mesh(*cur, *scratch);
        swap_mesh_ptrs(cur, scratch);
    }
    ws.base_slot = static_cast<u32>(cur - ws.meshes);
    u32 out_len = 0;
    meta.status = write_bsp2_svg_preview(*cur, out_buf, out_cap, out_len);
    meta.byte_length = out_len;
    meta.path_count = cur->beam_count;
    meta.subpath_count = cur->chain_count;
    meta.sample_count = cur->vert_count;
    return meta.status;
}

inline i32 sculpt_preview_draft(
    BackdropWorkspace& ws,
    const u8* draft_buf, u32 draft_len,
    u8* out_buf, u32 out_cap,
    KernelMeta& meta
) noexcept {
    meta = {STATUS_OK, 0, 0, 0, 0, 0, -1, -1, FIELD_NONE, -1};
    const u32 b_slot = ws.base_slot < 3u ? ws.base_slot : 0u;
    const SculptMesh* base_ptr = &ws.meshes[b_slot];
    const SculptMesh* out_mesh = base_ptr;
    if (draft_len > 0u) {
        u32 pos = 0;
        SculptOpData op{};
        if (!parse_sculpt_op(draft_buf, draft_len, pos, op)) {
            meta.status = STATUS_INVALID_SOURCE;
            return meta.status;
        }
        SculptMesh* cur = &ws.meshes[(b_slot + 1u) % 3u];
        SculptMesh* scratch = &ws.meshes[(b_slot + 2u) % 3u];
        if (op.kind == 2u || op.kind == 3u || op.kind == 5u) {
            bool changed = false;
            if (op.kind == 2u) changed = apply_fold(*base_ptr, *cur, op);
            else if (op.kind == 3u) changed = apply_slice(*base_ptr, *cur, op);
            else changed = apply_void(*base_ptr, *cur, op);
            if (!changed) {
                if (!op.mirror) {
                    u32 out_len = 0;
                    meta.status = write_bsp2_svg_preview(*base_ptr, out_buf, out_cap, out_len);
                    meta.byte_length = out_len;
                    meta.path_count = base_ptr->beam_count;
                    meta.subpath_count = base_ptr->chain_count;
                    meta.sample_count = base_ptr->vert_count;
                    return meta.status;
                }
                const SculptOpData mop = mirror_sculpt_op(op);
                if (mop.kind == 2u) changed = apply_fold(*base_ptr, *cur, mop);
                else if (mop.kind == 3u) changed = apply_slice(*base_ptr, *cur, mop);
                else changed = apply_void(*base_ptr, *cur, mop);
                out_mesh = changed ? cur : base_ptr;
            } else {
                if (op.mirror) apply_op_dispatch(cur, scratch, mirror_sculpt_op(op));
                out_mesh = cur;
            }
        } else {
            cur->copy_from(*base_ptr);
            apply_op_dispatch(cur, scratch, op);
            if (op.mirror) apply_op_dispatch(cur, scratch, mirror_sculpt_op(op));
            if (op.kind == 0u || op.kind == 1u || op.kind == 4u) {
                refine_mesh(*cur, *scratch);
                swap_mesh_ptrs(cur, scratch);
            }
            out_mesh = cur;
        }
    }
    u32 out_len = 0;
    meta.status = write_bsp2_svg_preview(*out_mesh, out_buf, out_cap, out_len);
    meta.byte_length = out_len;
    meta.path_count = out_mesh->beam_count;
    meta.subpath_count = out_mesh->chain_count;
    meta.sample_count = out_mesh->vert_count;
    return meta.status;
}

inline i32 sculpt_bake_fbp1(
    BackdropWorkspace& ws,
    const u8* in_buf, u32 in_len,
    u8* out_buf, u32 out_cap,
    KernelMeta& meta
) noexcept {
    meta = {STATUS_OK, 0, 0, 0, 0, 0, -1, -1, FIELD_NONE, -1};
    SculptDocHeader hdr{};
    u32 pos = 0;
    if (!parse_sculpt_header(in_buf, in_len, pos, hdr)) {
        meta.status = STATUS_INVALID_SOURCE;
        return meta.status;
    }
    const u32 b_slot = ws.base_slot < 3u ? ws.base_slot : 0u;
    SculptMesh* cur = &ws.meshes[(b_slot + 1u) % 3u];
    SculptMesh* scratch = &ws.meshes[(b_slot + 2u) % 3u];
    generate_base_mesh(hdr, *cur);
    bool needs_refine = false;
    for (u32 i = 0; i < hdr.op_count; ++i) {
        SculptOpData op{};
        if (!parse_sculpt_op(in_buf, in_len, pos, op)) {
            meta.status = STATUS_INVALID_SOURCE;
            return meta.status;
        }
        apply_op_dispatch(cur, scratch, op);
        if (op.mirror) apply_op_dispatch(cur, scratch, mirror_sculpt_op(op));
        if (op.kind == 0u || op.kind == 1u || op.kind == 4u) needs_refine = true;
    }
    if (needs_refine) {
        refine_mesh(*cur, *scratch);
        swap_mesh_ptrs(cur, scratch);
    }
    const SculptMesh& baked_mesh = *cur;
    if (baked_mesh.beam_count == 0u || baked_mesh.vert_count < 2u) {
        meta.status = STATUS_EMPTY_GEOMETRY;
        return meta.status;
    }

    const double base_tol = k_clamp(hdr.tolerance, 0.25, 4.0);
    const double density_scale = baked_mesh.beam_count > 24u ? 1.55 : (baked_mesh.beam_count > 16u ? 1.15 : 1.0);
    const double start_tol = k_min(4.0, base_tol * density_scale);
    struct Pass { double tol; double rdp; };
    const Pass passes[6] = {
        {start_tol, 0.0},
        {k_max(start_tol * 1.75, 1.35), 0.45},
        {2.4, 0.9},
        {4.0, 1.5},
        {6.5, 2.3},
        {10.5, 3.4},
    };

    const u8 intensity_u8 = static_cast<u8>(k_round_js(k_clamp(hdr.intensity, 0.3, 1.0) * 255.0));
    i32 last_err = STATUS_PACK_TOO_LARGE;

    for (u32 pi = 0; pi < 6u; ++pi) {
        ws.pack.reset();
        bool over = false;
        for (u32 bi = 0; bi < baked_mesh.beam_count && !over; ++bi) {
            const auto& b = baked_mesh.beams[bi];
            const u32 sub_start = ws.pack.subpath_count;
            for (u32 ci = 0; ci < b.chain_count && !over; ++ci) {
                const auto& ch = baked_mesh.chains[b.chain_offset + ci];
                if (ch.vert_count < 2u) continue;
                if (ws.pack.subpath_count >= MAX_TOTAL_SUBPATHS) { over = true; last_err = STATUS_BUDGET_EXCEEDED; break; }
                const SculptVert* sv = baked_mesh.verts + ch.vert_offset;
                const u32 c_start = ws.pack.cubic_count;

                // Split smoothly at C^0 corner vertices
                u32 span_len = 0;
                ws.sculpt_span[span_len++] = {sv[0].x, sv[0].y};
                for (u32 vi = 1u; vi < ch.vert_count && !over; ++vi) {
                    const Vec2 pt{sv[vi].x, sv[vi].y};
                    if (span_len < MAX_CHAIN_VERTS + 1u) ws.sculpt_span[span_len++] = pt;
                    if ((sv[vi].corner != 0u && vi + 1u < ch.vert_count) || vi + 1u == ch.vert_count) {
                        if (span_len >= 2u) {
                            const Vec2* fit_pts = ws.sculpt_span;
                            u32 fit_n = span_len;
                            if (passes[pi].rdp > 0.0) {
                                fit_n = simplify_span_rdp(ws.sculpt_span, span_len, passes[pi].rdp, ws.fit);
                                fit_pts = ws.fit.rdp_pts;
                            }
                            if (!fit_smooth_chain(fit_pts, fit_n, passes[pi].tol, ws.fit, ws.pack)) {
                                over = true;
                                last_err = STATUS_BUDGET_EXCEEDED;
                                break;
                            }
                        }
                        span_len = 0;
                        ws.sculpt_span[span_len++] = pt;
                    }
                }
                const u32 c_count = ws.pack.cubic_count - c_start;
                if (!over && c_count > 0u) {
                    if (c_count > MAX_CUBICS_PER_SUBPATH) { over = true; last_err = STATUS_BUDGET_EXCEEDED; break; }
                    ws.pack.subpaths[ws.pack.subpath_count++] = {sv[0].x, sv[0].y, c_start, c_count};
                }
            }
            if (!over && ws.pack.subpath_count > sub_start) {
                const u8 op_w = static_cast<u8>(k_round_js(k_clamp(b.opacity_weight, 0.05, 1.0) * 255.0));
                ws.pack.paths[ws.pack.path_count++] = {op_w, sub_start, ws.pack.subpath_count - sub_start};
            }
        }
        if (over) continue;
        u32 out_len = 0;
        const i32 enc = ws.pack.encode_fbp1(hdr.tone, intensity_u8, hdr.mvx, hdr.mvy, hdr.mvw, hdr.mvh, out_buf, out_cap, out_len);
        if (enc == STATUS_OK) {
            meta.status = STATUS_OK;
            meta.byte_length = out_len;
            meta.path_count = ws.pack.path_count;
            meta.subpath_count = ws.pack.subpath_count;
            meta.cubic_count = ws.pack.cubic_count;
            meta.sample_count = baked_mesh.vert_count;
            return STATUS_OK;
        }
        last_err = enc;
    }

    meta.status = last_err;
    return last_err;
}

inline i32 formula_bake_fbp1(
    BackdropWorkspace& ws,
    const u8* in_buf, u32 in_len,
    u8* out_buf, u32 out_cap,
    KernelMeta& meta
) noexcept {
    meta = {STATUS_OK, 0, 0, 0, 0, 0, -1, -1, FIELD_NONE, -1};
    if (in_len < 24u || rd_u32(in_buf) != BFC1_MAGIC) {
        meta.status = STATUS_INVALID_SOURCE;
        return meta.status;
    }
    const u8 tone = in_buf[4];
    const u8 group_count = in_buf[5];
    const double intensity = k_clamp(rd_f32(in_buf + 8), 0.3, 1.0);
    const double tolerance = k_clamp(rd_f32(in_buf + 12), 0.2, 4.0);
    const u16 mvx = rd_u16(in_buf + 16);
    const u16 mvy = rd_u16(in_buf + 18);
    const u16 mvw = rd_u16(in_buf + 20);
    const u16 mvh = rd_u16(in_buf + 22);
    if (group_count < 1u || group_count > MAX_GROUPS) {
        meta.status = STATUS_INVALID_SOURCE;
        return meta.status;
    }

    ws.bc_pool.reset();
    u32 pos = 24u;
    u32 total_beams = 0;

    for (u32 gi = 0; gi < group_count; ++gi) {
        if (pos + 8u > in_len) { meta.status = STATUS_INVALID_SOURCE; return meta.status; }
        auto& g = ws.groups[gi];
        g.beam_count = rd_u16(in_buf + pos);
        g.frame = in_buf[pos + 2u];
        const u8 anchor_count = in_buf[pos + 3u];
        const u8 seg_count = in_buf[pos + 4u];
        const u16 op_len = rd_u16(in_buf + pos + 6u);
        pos += 8u;
        if (g.beam_count < 1u || g.beam_count > MAX_BEAMS_PER_GROUP || anchor_count < 2u || anchor_count > MAX_ANCHORS
            || seg_count < 1u || seg_count > MAX_SEGMENTS || pos + op_len > in_len) {
            meta.status = STATUS_INVALID_SOURCE;
            return meta.status;
        }
        total_beams += g.beam_count;
        const char* op_str = op_len > 0u ? reinterpret_cast<const char*>(in_buf + pos) : "1";
        const u32 eff_op_len = op_len > 0u ? op_len : 1u;
        pos += op_len;
        if (!ws.parser.compile(op_str, eff_op_len, ws.bc_pool, g.opacity)) {
            meta.status = ws.parser.err.code;
            meta.group_index = static_cast<i32>(gi);
            meta.field_id = FIELD_OPACITY;
            meta.column = ws.parser.err.col;
            return meta.status;
        }

        if (pos + static_cast<u32>(anchor_count) * 8u > in_len) { meta.status = STATUS_INVALID_SOURCE; return meta.status; }
        Vec2 anchors[MAX_ANCHORS];
        for (u32 ai = 0; ai < anchor_count; ++ai) {
            anchors[ai] = {rd_f32(in_buf + pos), rd_f32(in_buf + pos + 4u)};
            pos += 8u;
        }
        g.spine.build(anchors, anchor_count);
        g.seg_count = seg_count;

        double b_t[MAX_SEGMENTS];
        u8 b_join[MAX_SEGMENTS];
        double b_delta[MAX_SEGMENTS];
        const u32 b_count = seg_count - 1u;
        if (pos + b_count * 12u > in_len) { meta.status = STATUS_INVALID_SOURCE; return meta.status; }
        for (u32 bi = 0; bi < b_count; ++bi) {
            b_t[bi] = rd_f32(in_buf + pos);
            b_join[bi] = in_buf[pos + 4u];
            b_delta[bi] = k_clamp(rd_f32(in_buf + pos + 8u), 0.005, 0.25);
            pos += 12u;
        }

        for (u32 si = 0; si < seg_count; ++si) {
            if (pos + 8u > in_len) { meta.status = STATUS_INVALID_SOURCE; return meta.status; }
            auto& seg = g.segs[si];
            seg.empty = in_buf[pos];
            const u16 raw_samples = rd_u16(in_buf + pos + 2u);
            const u16 dx_len = rd_u16(in_buf + pos + 4u);
            const u16 dy_len = rd_u16(in_buf + pos + 6u);
            pos += 8u;
            if (pos + dx_len + dy_len > in_len) { meta.status = STATUS_INVALID_SOURCE; return meta.status; }
            seg.start_t = si == 0u ? 0.0 : b_t[si - 1u];
            seg.end_t = si + 1u == seg_count ? 1.0 : b_t[si];
            const double span = seg.end_t - seg.start_t;
            u32 def_samples = static_cast<u32>(k_round_js(span * 180.0));
            if (def_samples < 16u) def_samples = 16u;
            if (def_samples > 240u) def_samples = 240u;
            seg.samples = raw_samples >= 2u ? static_cast<u32>(raw_samples) : def_samples;

            const char* dx_str = dx_len > 0u ? reinterpret_cast<const char*>(in_buf + pos) : "0";
            const u32 eff_dx = dx_len > 0u ? dx_len : 1u;
            pos += dx_len;
            const char* dy_str = dy_len > 0u ? reinterpret_cast<const char*>(in_buf + pos) : "0";
            const u32 eff_dy = dy_len > 0u ? dy_len : 1u;
            pos += dy_len;

            if (!seg.empty) {
                if (!ws.parser.compile(dx_str, eff_dx, ws.bc_pool, seg.dx)) {
                    meta.status = ws.parser.err.code;
                    meta.group_index = static_cast<i32>(gi);
                    meta.segment_index = static_cast<i32>(si);
                    meta.field_id = FIELD_DX;
                    meta.column = ws.parser.err.col;
                    return meta.status;
                }
                if (!ws.parser.compile(dy_str, eff_dy, ws.bc_pool, seg.dy)) {
                    meta.status = ws.parser.err.code;
                    meta.group_index = static_cast<i32>(gi);
                    meta.segment_index = static_cast<i32>(si);
                    meta.field_id = FIELD_DY;
                    meta.column = ws.parser.err.col;
                    return meta.status;
                }
            }
        }

        // Effective joins & clamped smooth deltas (adjacent empty forces C^-1 jump)
        for (u32 bi = 0; bi < b_count; ++bi) {
            const bool adj_empty = g.segs[bi].empty || g.segs[bi + 1u].empty;
            g.eff_joins[bi] = adj_empty ? 0u : b_join[bi];
            const double left_len = g.segs[bi].end_t - g.segs[bi].start_t;
            const double right_len = g.segs[bi + 1u].end_t - g.segs[bi + 1u].start_t;
            const double max_d = k_max(0.001, k_min(left_len, right_len) * 0.45);
            g.smooth_deltas[bi] = k_min(b_delta[bi], max_d);
        }
    }

    if (total_beams < 1u || total_beams > MAX_TOTAL_BEAMS) {
        meta.status = STATUS_BUDGET_EXCEEDED;
        return meta.status;
    }

    ws.pack.reset();
    u32 total_samples = 0;

    for (u32 gi = 0; gi < group_count; ++gi) {
        const auto& g = ws.groups[gi];
        const u32 n = g.beam_count;

        // Precompute GuideSpine::sample(t) and beam-invariant dx/dy once per (gi, si, k) across all beams in this group.
        u32 seg_grid_off[MAX_SEGMENTS] = {};
        bool seg_invar_dx[MAX_SEGMENTS] = {};
        bool seg_invar_dy[MAX_SEGMENTS] = {};
        u32 grid_used = 0;
        bool use_grid = true;
        for (u32 si = 0; si < g.seg_count; ++si) {
            seg_grid_off[si] = grid_used;
            if (g.segs[si].empty) continue;
            const u32 steps = g.segs[si].samples;
            if (grid_used + steps + 1u > 4096u) {
                use_grid = false;
                break;
            }
            const double st = g.segs[si].start_t;
            const double et = g.segs[si].end_t;
            const double denom = k_max(1e-9, et - st);
            const u32 base = grid_used;
            for (u32 k = 0; k <= steps; ++k) {
                const double t = k == 0u ? st
                    : (k == steps ? et : st + ((et - st) * static_cast<double>(k)) / static_cast<double>(steps));
                ws.spine_grid[grid_used++] = g.spine.sample(t);
            }
            if (!g.segs[si].dx.is_const && !g.segs[si].dx.uses_beam_var && n > 1u) {
                bool ok = true;
                for (u32 k = 0; k <= steps; ++k) {
                    const double t = k == 0u ? st
                        : (k == steps ? et : st + ((et - st) * static_cast<double>(k)) / static_cast<double>(steps));
                    const double s = (t - st) / denom;
                    EvalEnv env{t, s, 0.0, static_cast<double>(n), 0.0, -1.0, &g.spine};
                    env.spine_cache_ptr = &ws.spine_grid[base + k];
                    env.spine_cache_t_bits = f64_to_bits(t);
                    ExprErr e{};
                    ws.invar_dx[base + k] = eval_bc(ws.bc_pool, g.segs[si].dx, env, e);
                    if (e.code != STATUS_OK) { ok = false; break; }
                }
                seg_invar_dx[si] = ok;
            }
            if (!g.segs[si].dy.is_const && !g.segs[si].dy.uses_beam_var && n > 1u) {
                bool ok = true;
                for (u32 k = 0; k <= steps; ++k) {
                    const double t = k == 0u ? st
                        : (k == steps ? et : st + ((et - st) * static_cast<double>(k)) / static_cast<double>(steps));
                    const double s = (t - st) / denom;
                    EvalEnv env{t, s, 0.0, static_cast<double>(n), 0.0, -1.0, &g.spine};
                    env.spine_cache_ptr = &ws.spine_grid[base + k];
                    env.spine_cache_t_bits = f64_to_bits(t);
                    ExprErr e{};
                    ws.invar_dy[base + k] = eval_bc(ws.bc_pool, g.segs[si].dy, env, e);
                    if (e.code != STATUS_OK) { ok = false; break; }
                }
                seg_invar_dy[si] = ok;
            }
        }

        for (u32 bi = 0; bi < n; ++bi) {
            const double u = n > 1u ? static_cast<double>(bi) / static_cast<double>(n - 1u) : 0.5;
            const double v = n > 1u ? (2.0 * u - 1.0) : 0.0;
            ExprErr eerr{};
            EvalEnv op_env{0.5, 0.5, static_cast<double>(bi), static_cast<double>(n), u, v, &g.spine};
            const double raw_alpha = eval_bc(ws.bc_pool, g.opacity, op_env, eerr);
            if (eerr.code != STATUS_OK) {
                meta.status = eerr.code;
                meta.group_index = static_cast<i32>(gi);
                meta.field_id = FIELD_OPACITY;
                meta.column = eerr.col;
                return meta.status;
            }
            const u8 op_w = static_cast<u8>(k_round_js(k_clamp(raw_alpha, 0.05, 1.0) * 255.0));

            auto eval_raw = [&](u32 si, double t, const SpineSample* pre_sp, Vec2& out_pt) noexcept -> bool {
                const auto& seg = g.segs[si];
                const double s = (t - seg.start_t) / k_max(1e-9, seg.end_t - seg.start_t);
                EvalEnv env{t, s, static_cast<double>(bi), static_cast<double>(n), u, v, &g.spine};
                if (pre_sp != nullptr) {
                    env.spine_cache_ptr = pre_sp;
                    env.spine_cache_t_bits = f64_to_bits(t);
                }
                double dx = seg.dx.const_val;
                if (!seg.dx.is_const) {
                    ExprErr err_dx{};
                    dx = eval_bc(ws.bc_pool, seg.dx, env, err_dx);
                    if (err_dx.code != STATUS_OK) {
                        meta.status = err_dx.code; meta.group_index = static_cast<i32>(gi);
                        meta.segment_index = static_cast<i32>(si); meta.field_id = FIELD_DX; meta.column = err_dx.col;
                        return false;
                    }
                }
                double dy = seg.dy.const_val;
                if (!seg.dy.is_const) {
                    ExprErr err_dy{};
                    dy = eval_bc(ws.bc_pool, seg.dy, env, err_dy);
                    if (err_dy.code != STATUS_OK) {
                        meta.status = err_dy.code; meta.group_index = static_cast<i32>(gi);
                        meta.segment_index = static_cast<i32>(si); meta.field_id = FIELD_DY; meta.column = err_dy.col;
                        return false;
                    }
                }
                const SpineSample& sp = pre_sp != nullptr ? *pre_sp : env.sample_spine(t);
                if (g.frame == 1u) {
                    out_pt = {sp.x + dx * sp.nx + dy * sp.tx, sp.y + dx * sp.ny + dy * sp.ty};
                } else {
                    out_pt = {sp.x + dx, sp.y + dy};
                }
                return true;
            };

            double off_x[MAX_SEGMENTS] = {};
            double off_y[MAX_SEGMENTS] = {};
            for (u32 si = 1u; si < g.seg_count; ++si) {
                if (!g.segs[si].empty && g.eff_joins[si - 1u] == 1u) {
                    const SpineSample* b_sp = use_grid ? &ws.spine_grid[seg_grid_off[si]] : nullptr;
                    Vec2 prev_end{}, next_start{};
                    if (!eval_raw(si - 1u, g.segs[si].start_t, b_sp, prev_end)) return meta.status;
                    if (!eval_raw(si, g.segs[si].start_t, b_sp, next_start)) return meta.status;
                    off_x[si] = prev_end.x + off_x[si - 1u] - next_start.x;
                    off_y[si] = prev_end.y + off_y[si - 1u] - next_start.y;
                }
            }

            auto eval_aligned = [&](u32 si, double t, const SpineSample* pre_sp, Vec2& pt) noexcept -> bool {
                if (!eval_raw(si, t, pre_sp, pt)) return false;
                pt.x += off_x[si];
                pt.y += off_y[si];
                return true;
            };

            auto eval_piecewise = [&](u32 si, double t, const SpineSample* pre_sp, Vec2& pt) noexcept -> bool {
                if (si > 0u && g.eff_joins[si - 1u] == 2u) {
                    const double tk = g.segs[si].start_t;
                    const double d = g.smooth_deltas[si - 1u];
                    if (t >= tk - d && t <= tk + d) {
                        const double w = quintic_smoothstep((t - (tk - d)) / (2.0 * d));
                        Vec2 a{}, b{};
                        if (!eval_aligned(si - 1u, t, pre_sp, a) || !eval_aligned(si, t, pre_sp, b)) return false;
                        pt = {a.x + (b.x - a.x) * w, a.y + (b.y - a.y) * w};
                        return true;
                    }
                }
                if (si + 1u < g.seg_count && g.eff_joins[si] == 2u) {
                    const double tk = g.segs[si].end_t;
                    const double d = g.smooth_deltas[si];
                    if (t >= tk - d && t <= tk + d) {
                        const double w = quintic_smoothstep((t - (tk - d)) / (2.0 * d));
                        Vec2 a{}, b{};
                        if (!eval_aligned(si, t, pre_sp, a) || !eval_aligned(si + 1u, t, pre_sp, b)) return false;
                        pt = {a.x + (b.x - a.x) * w, a.y + (b.y - a.y) * w};
                        return true;
                    }
                }
                return eval_aligned(si, t, pre_sp, pt);
            };

            const u32 sub_start = ws.pack.subpath_count;
            u32 pts_used = 0;
            u32 cur_chain_start = 0;
            u32 cur_chain_len = 0;
            u32 n_chains = 0;

            auto commit_chain = [&]() {
                if (cur_chain_len >= 2u && n_chains < MAX_SEGMENTS + 1u) {
                    ws.chain_starts[n_chains] = cur_chain_start;
                    ws.chain_lens[n_chains] = cur_chain_len;
                    ++n_chains;
                }
                cur_chain_start = pts_used;
                cur_chain_len = 0;
            };

            auto flush_subpath = [&]() noexcept -> bool {
                commit_chain();
                if (n_chains == 0u) { pts_used = 0; cur_chain_start = 0; return true; }
                if (ws.pack.subpath_count >= MAX_TOTAL_SUBPATHS) {
                    meta.status = STATUS_BUDGET_EXCEEDED;
                    return false;
                }
                const u32 c_start = ws.pack.cubic_count;
                for (u32 ci = 0; ci < n_chains; ++ci) {
                    if (!fit_smooth_chain(ws.chain_pts + ws.chain_starts[ci], ws.chain_lens[ci], tolerance, ws.fit, ws.pack)) {
                        meta.status = STATUS_BUDGET_EXCEEDED;
                        return false;
                    }
                }
                const u32 c_count = ws.pack.cubic_count - c_start;
                if (c_count > MAX_CUBICS_PER_SUBPATH) {
                    meta.status = STATUS_BUDGET_EXCEEDED;
                    return false;
                }
                if (c_count > 0u) {
                    const Vec2 st = ws.chain_pts[ws.chain_starts[0]];
                    ws.pack.subpaths[ws.pack.subpath_count++] = {st.x, st.y, c_start, c_count};
                }
                n_chains = 0;
                pts_used = 0;
                cur_chain_start = 0;
                cur_chain_len = 0;
                return true;
            };

            for (u32 si = 0; si < g.seg_count; ++si) {
                const auto& seg = g.segs[si];
                if (seg.empty) {
                    if (!flush_subpath()) return meta.status;
                    continue;
                }
                const u8 prev_join = si == 0u ? 0u : g.eff_joins[si - 1u];
                if (si > 0u && prev_join == 0u) {
                    if (!flush_subpath()) return meta.status;
                } else if (si > 0u && prev_join == 1u) {
                    commit_chain();
                }

                const u32 steps = seg.samples;
                total_samples += steps + 1u;
                if (total_samples > MAX_TOTAL_SAMPLES) {
                    meta.status = STATUS_BUDGET_EXCEEDED;
                    meta.group_index = static_cast<i32>(gi);
                    meta.segment_index = static_cast<i32>(si);
                    return meta.status;
                }
                const u32 start_k = (si > 0u && prev_join == 2u && cur_chain_len > 0u) ? 1u : 0u;
                const u32 seg_base = seg_grid_off[si];
                const double seg_span = seg.end_t - seg.start_t;
                const double seg_denom = k_max(1e-9, seg_span);
                const bool has_left_smooth = (si > 0u && g.eff_joins[si - 1u] == 2u);
                const double left_smooth_end = has_left_smooth ? (seg.start_t + g.smooth_deltas[si - 1u]) : -1.0;
                const bool has_right_smooth = (si + 1u < g.seg_count && g.eff_joins[si] == 2u);
                const double right_smooth_start = has_right_smooth ? (seg.end_t - g.smooth_deltas[si]) : 2.0;
                const bool inv_dx = use_grid && seg_invar_dx[si];
                const bool inv_dy = use_grid && seg_invar_dy[si];
                const double ox = off_x[si], oy = off_y[si];
#if defined(__wasm_simd128__)
                const bool vec_ok = use_grid && (seg.dx.is_const || inv_dx || seg.dx.can_vec2)
                                             && (seg.dy.is_const || inv_dy || seg.dy.can_vec2);
                const double bi_d = static_cast<double>(bi);
                const double n_d = static_cast<double>(n);
                for (u32 k = start_k; k <= steps; ) {
                    if (pts_used >= 4096u) { meta.status = STATUS_BUDGET_EXCEEDED; return meta.status; }
                    const double t0 = k == 0u ? seg.start_t
                        : (k == steps ? seg.end_t : seg.start_t + (seg_span * static_cast<double>(k)) / static_cast<double>(steps));
                    if (vec_ok && k + 1u <= steps && pts_used + 1u < 4096u
                        && t0 > left_smooth_end) {
                        const u32 k1 = k + 1u;
                        const double t1 = k1 == steps ? seg.end_t
                            : seg.start_t + (seg_span * static_cast<double>(k1)) / static_cast<double>(steps);
                        if (t1 < right_smooth_start) {
                            const double s0 = (t0 - seg.start_t) / seg_denom;
                            const double s1 = (t1 - seg.start_t) / seg_denom;
                            const v128_t vt = wasm_f64x2_make(t0, t1);
                            const v128_t vs = wasm_f64x2_make(s0, s1);
                            v128_t vdx{}, vdy{};
                            bool ok = true;
                            if (seg.dx.is_const) vdx = wasm_f64x2_splat(seg.dx.const_val);
                            else if (inv_dx) vdx = wasm_v128_load(&ws.invar_dx[seg_base + k]);
                            else ok = eval_bc_x2(ws.bc_pool, seg.dx, vt, vs, bi_d, n_d, u, v, vdx);
                            if (ok) {
                                if (seg.dy.is_const) vdy = wasm_f64x2_splat(seg.dy.const_val);
                                else if (inv_dy) vdy = wasm_v128_load(&ws.invar_dy[seg_base + k]);
                                else ok = eval_bc_x2(ws.bc_pool, seg.dy, vt, vs, bi_d, n_d, u, v, vdy);
                            }
                            if (ok) {
                                const double dx0 = wasm_f64x2_extract_lane(vdx, 0);
                                const double dx1 = wasm_f64x2_extract_lane(vdx, 1);
                                const double dy0 = wasm_f64x2_extract_lane(vdy, 0);
                                const double dy1 = wasm_f64x2_extract_lane(vdy, 1);
                                const SpineSample& sp0 = ws.spine_grid[seg_base + k];
                                const SpineSample& sp1 = ws.spine_grid[seg_base + k1];
                                if (g.frame == 1u) {
                                    ws.chain_pts[pts_used++] = {sp0.x + dx0 * sp0.nx + dy0 * sp0.tx + ox, sp0.y + dx0 * sp0.ny + dy0 * sp0.ty + oy};
                                    ws.chain_pts[pts_used++] = {sp1.x + dx1 * sp1.nx + dy1 * sp1.tx + ox, sp1.y + dx1 * sp1.ny + dy1 * sp1.ty + oy};
                                } else {
                                    ws.chain_pts[pts_used++] = {sp0.x + dx0 + ox, sp0.y + dy0 + oy};
                                    ws.chain_pts[pts_used++] = {sp1.x + dx1 + ox, sp1.y + dy1 + oy};
                                }
                                cur_chain_len += 2u;
                                k += 2u;
                                continue;
                            }
                        }
                    }
                    const SpineSample* pre_sp = use_grid ? &ws.spine_grid[seg_base + k] : nullptr;
                    Vec2 pt{};
                    if (!eval_piecewise(si, t0, pre_sp, pt)) return meta.status;
                    ws.chain_pts[pts_used++] = pt;
                    ++cur_chain_len;
                    ++k;
                }
#else
                for (u32 k = start_k; k <= steps; ++k) {
                    if (pts_used >= 4096u) { meta.status = STATUS_BUDGET_EXCEEDED; return meta.status; }
                    const double t = k == 0u ? seg.start_t
                        : (k == steps ? seg.end_t : seg.start_t + (seg_span * static_cast<double>(k)) / static_cast<double>(steps));
                    if (use_grid && (inv_dx || inv_dy) && t > left_smooth_end && t < right_smooth_start) {
                        const SpineSample& sp = ws.spine_grid[seg_base + k];
                        const double s = (t - seg.start_t) / seg_denom;
                        EvalEnv env{t, s, static_cast<double>(bi), static_cast<double>(n), u, v, &g.spine};
                        env.spine_cache_ptr = &sp;
                        env.spine_cache_t_bits = f64_to_bits(t);
                        double dx = seg.dx.const_val;
                        if (inv_dx) dx = ws.invar_dx[seg_base + k];
                        else if (!seg.dx.is_const) {
                            ExprErr err_dx{};
                            dx = eval_bc(ws.bc_pool, seg.dx, env, err_dx);
                            if (err_dx.code != STATUS_OK) {
                                meta.status = err_dx.code; meta.group_index = static_cast<i32>(gi);
                                meta.segment_index = static_cast<i32>(si); meta.field_id = FIELD_DX; meta.column = err_dx.col;
                                return meta.status;
                            }
                        }
                        double dy = seg.dy.const_val;
                        if (inv_dy) dy = ws.invar_dy[seg_base + k];
                        else if (!seg.dy.is_const) {
                            ExprErr err_dy{};
                            dy = eval_bc(ws.bc_pool, seg.dy, env, err_dy);
                            if (err_dy.code != STATUS_OK) {
                                meta.status = err_dy.code; meta.group_index = static_cast<i32>(gi);
                                meta.segment_index = static_cast<i32>(si); meta.field_id = FIELD_DY; meta.column = err_dy.col;
                                return meta.status;
                            }
                        }
                        if (g.frame == 1u) {
                            ws.chain_pts[pts_used++] = {sp.x + dx * sp.nx + dy * sp.tx + ox, sp.y + dx * sp.ny + dy * sp.ty + oy};
                        } else {
                            ws.chain_pts[pts_used++] = {sp.x + dx + ox, sp.y + dy + oy};
                        }
                        ++cur_chain_len;
                        continue;
                    }
                    const SpineSample* pre_sp = use_grid ? &ws.spine_grid[seg_base + k] : nullptr;
                    Vec2 pt{};
                    if (!eval_piecewise(si, t, pre_sp, pt)) return meta.status;
                    ws.chain_pts[pts_used++] = pt;
                    ++cur_chain_len;
                }
#endif
            }
            if (!flush_subpath()) return meta.status;
            if (ws.pack.subpath_count > sub_start) {
                ws.pack.paths[ws.pack.path_count++] = {op_w, sub_start, ws.pack.subpath_count - sub_start};
            }
        }
    }

    if (ws.pack.path_count == 0u) {
        meta.status = STATUS_EMPTY_GEOMETRY;
        return meta.status;
    }

    const u8 intensity_u8 = static_cast<u8>(k_round_js(intensity * 255.0));
    u32 out_len = 0;
    const i32 enc = ws.pack.encode_fbp1(tone, intensity_u8, mvx, mvy, mvw, mvh, out_buf, out_cap, out_len);
    meta.status = enc;
    if (enc == STATUS_OK) {
        meta.byte_length = out_len;
        meta.path_count = ws.pack.path_count;
        meta.subpath_count = ws.pack.subpath_count;
        meta.cubic_count = ws.pack.cubic_count;
        meta.sample_count = total_samples;
    }
    return enc;
}

} // namespace fsus_backdrop_kernel
