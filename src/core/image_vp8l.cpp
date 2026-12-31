module;

#include <cstring>

module fsus.image;

import std;

namespace fsus::image {

template<bool HasCC>
[[gnu::noinline]] void vp8l_decode_literals_fast(
    std::uint64_t& bbuf_io, int& bcnt_io, const std::uint8_t*& p_io, std::size_t& idx_io,
    const std::uint8_t* safe_end, std::size_t num_px, std::uint8_t* argb_bytes,
    const std::uint32_t* lut_g, const std::uint32_t* lut_r, const std::uint32_t* lut_b,
    const std::uint32_t* lut_a, bool r_single, std::uint32_t r_const_shifted, bool b_single,
    std::uint32_t b_const, bool a_single, std::uint32_t a_const_shifted,
    std::uint32_t* color_cache, std::uint32_t cc_shift) noexcept {
    constexpr std::uint32_t kFastMask = 1023u;
    std::uint64_t bbuf = bbuf_io;
    int bcnt = bcnt_io;
    const std::uint8_t* p = p_io;
    std::size_t idx = idx_io;
    while (idx < num_px && p < safe_end) {
        if (bcnt < 40) {
            std::uint64_t w = 0;
            std::memcpy(&w, p, 8);
            const int fb = (64 - bcnt) >> 3;
            bbuf |= (w << bcnt);
            p += fb;
            bcnt += fb << 3;
        }
        const std::uint32_t eg = lut_g[bbuf & kFastMask];
        const int lg = static_cast<int>(eg >> 16);
        const std::uint32_t gsym = eg & 0xFFFFu;
        if (lg == 0 || gsym >= 256u) break;
        const std::uint64_t b1 = bbuf >> lg;
        std::uint32_t r_sh = r_const_shifted;
        int lr = 0;
        if (!r_single) {
            const std::uint32_t er = lut_r[b1 & kFastMask];
            lr = static_cast<int>(er >> 16);
            if (lr == 0) break;
            r_sh = (er & 0xFFFFu) << 16;
        }
        const std::uint64_t b2 = b1 >> lr;
        std::uint32_t b_val = b_const;
        int lb = 0;
        if (!b_single) {
            const std::uint32_t eb = lut_b[b2 & kFastMask];
            lb = static_cast<int>(eb >> 16);
            if (lb == 0) break;
            b_val = eb & 0xFFFFu;
        }
        const std::uint64_t b3 = b2 >> lb;
        std::uint32_t a_sh = a_const_shifted;
        int la = 0;
        if (!a_single) {
            const std::uint32_t ea = lut_a[b3 & kFastMask];
            la = static_cast<int>(ea >> 16);
            if (la == 0) break;
            a_sh = (ea & 0xFFFFu) << 24;
        }
        bbuf = b3 >> la;
        bcnt -= (lg + lr + lb + la);
        const std::uint32_t px = a_sh | r_sh | (gsym << 8) | b_val;
        std::memcpy(argb_bytes + idx * 4, &px, 4);
        ++idx;
        if constexpr (HasCC) {
            color_cache[(0x1e35a7bdu * px) >> cc_shift] = px;
        }
    }
    bbuf_io = bbuf;
    bcnt_io = bcnt;
    p_io = p;
    idx_io = idx;
}

template void vp8l_decode_literals_fast<true>(
    std::uint64_t&, int&, const std::uint8_t*&, std::size_t&, const std::uint8_t*, std::size_t,
    std::uint8_t*, const std::uint32_t*, const std::uint32_t*, const std::uint32_t*,
    const std::uint32_t*, bool, std::uint32_t, bool, std::uint32_t, bool, std::uint32_t,
    std::uint32_t*, std::uint32_t) noexcept;
template void vp8l_decode_literals_fast<false>(
    std::uint64_t&, int&, const std::uint8_t*&, std::size_t&, const std::uint8_t*, std::size_t,
    std::uint8_t*, const std::uint32_t*, const std::uint32_t*, const std::uint32_t*,
    const std::uint32_t*, bool, std::uint32_t, bool, std::uint32_t, bool, std::uint32_t,
    std::uint32_t*, std::uint32_t) noexcept;

} // namespace fsus::image
