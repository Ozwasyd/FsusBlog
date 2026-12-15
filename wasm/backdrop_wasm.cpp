// Freestanding zero-dependency C++23 WebAssembly SIMD128 wrapper for the unified
// FsusBlogV3 waveform backdrop kernel (Sculpt Studio + Formula AST + Schneider Bezier + FBP1 v1).
// Compiled via: python3 tools/build_wasm.py -> web/src/authoring/backdrop/backdrop-kernel.generated.ts

#include "backdrop_kernel.hpp"

using fsus_backdrop_kernel::i32;
using fsus_backdrop_kernel::u8;
using fsus_backdrop_kernel::u32;
using fsus_backdrop_kernel::usize;

#define BK_EXPORT(name) __attribute__((export_name(name)))

extern "C" {

__attribute__((no_builtin("memcpy")))
void* memcpy(void* dst, const void* src, usize n) {
    auto* d = static_cast<u8*>(dst);
    const auto* s = static_cast<const u8*>(src);
    for (usize i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

__attribute__((no_builtin("memset")))
void* memset(void* dst, int v, usize n) {
    auto* d = static_cast<u8*>(dst);
    const u8 b = static_cast<u8>(v);
    for (usize i = 0; i < n; ++i) d[i] = b;
    return dst;
}

__attribute__((no_builtin("memmove")))
void* memmove(void* dst, const void* src, usize n) {
    auto* d = static_cast<u8*>(dst);
    const auto* s = static_cast<const u8*>(src);
    if (d < s) {
        for (usize i = 0; i < n; ++i) d[i] = s[i];
    } else if (d > s) {
        for (usize i = n; i > 0; --i) d[i - 1u] = s[i - 1u];
    }
    return dst;
}

namespace {

inline constexpr u32 IN_BUF_CAP = 131072u;   // 128 KiB command input buffer
inline constexpr u32 OUT_BUF_CAP = 393216u;  // 384 KiB BSP2 SVG preview / FBP1 output buffer

alignas(16) u8 g_in_buf[IN_BUF_CAP];
alignas(16) u8 g_out_buf[OUT_BUF_CAP];
alignas(16) fsus_backdrop_kernel::KernelMeta g_meta{};
alignas(16) fsus_backdrop_kernel::BackdropWorkspace g_ws{};

} // namespace

BK_EXPORT("bk_in_ptr")
u32 bk_in_ptr() noexcept {
    return static_cast<u32>(reinterpret_cast<usize>(g_in_buf));
}

BK_EXPORT("bk_in_cap")
u32 bk_in_cap() noexcept {
    return IN_BUF_CAP;
}

BK_EXPORT("bk_out_ptr")
u32 bk_out_ptr() noexcept {
    return static_cast<u32>(reinterpret_cast<usize>(g_out_buf));
}

BK_EXPORT("bk_out_cap")
u32 bk_out_cap() noexcept {
    return OUT_BUF_CAP;
}

BK_EXPORT("bk_meta_ptr")
u32 bk_meta_ptr() noexcept {
    return static_cast<u32>(reinterpret_cast<usize>(&g_meta));
}

BK_EXPORT("bk_sculpt_commit_base")
i32 bk_sculpt_commit_base(u32 in_len) noexcept {
    if (in_len > IN_BUF_CAP) {
        g_meta.status = fsus_backdrop_kernel::STATUS_INVALID_SOURCE;
        return g_meta.status;
    }
    return fsus_backdrop_kernel::sculpt_commit_base(g_ws, g_in_buf, in_len, g_out_buf, OUT_BUF_CAP, g_meta);
}

BK_EXPORT("bk_sculpt_preview_draft")
i32 bk_sculpt_preview_draft(u32 draft_len) noexcept {
    if (draft_len > IN_BUF_CAP) {
        g_meta.status = fsus_backdrop_kernel::STATUS_INVALID_SOURCE;
        return g_meta.status;
    }
    return fsus_backdrop_kernel::sculpt_preview_draft(g_ws, g_in_buf, draft_len, g_out_buf, OUT_BUF_CAP, g_meta);
}

BK_EXPORT("bk_sculpt_bake_fbp1")
i32 bk_sculpt_bake_fbp1(u32 in_len) noexcept {
    if (in_len > IN_BUF_CAP) {
        g_meta.status = fsus_backdrop_kernel::STATUS_INVALID_SOURCE;
        return g_meta.status;
    }
    return fsus_backdrop_kernel::sculpt_bake_fbp1(g_ws, g_in_buf, in_len, g_out_buf, OUT_BUF_CAP, g_meta);
}

BK_EXPORT("bk_formula_bake_fbp1")
i32 bk_formula_bake_fbp1(u32 in_len) noexcept {
    if (in_len > IN_BUF_CAP) {
        g_meta.status = fsus_backdrop_kernel::STATUS_INVALID_SOURCE;
        return g_meta.status;
    }
    return fsus_backdrop_kernel::formula_bake_fbp1(g_ws, g_in_buf, in_len, g_out_buf, OUT_BUF_CAP, g_meta);
}

} // extern "C"
