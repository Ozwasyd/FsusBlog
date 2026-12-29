#include <immintrin.h>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include <random>
#include <algorithm>
consteval std::array<bool, 256> build_h1_token_lut() noexcept {
    std::array<bool, 256> t{};
    for (int c = 'a'; c <= 'z'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (int c = 'A'; c <= 'Z'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (int c = '0'; c <= '9'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (char c : std::string_view("!#$%&'*+-.^_`|~")) {
        t[static_cast<unsigned char>(c)] = true;
    }
    return t;
}

consteval std::array<bool, 256> build_h1_value_lut() noexcept {
    std::array<bool, 256> t{};
    t['\t'] = true;
    for (int c = 0x20; c <= 0xFF; ++c) {
        if (c != 0x7F) t[static_cast<std::size_t>(c)] = true;
    }
    return t;
}

consteval std::array<std::uint8_t, 16> build_h1_token_lo_mask() noexcept {
    constexpr auto lut = build_h1_token_lut();
    std::array<std::uint8_t, 16> m{};
    for (std::size_t hi = 0; hi < 8; ++hi) {
        for (std::size_t lo = 0; lo < 16; ++lo) {
            if (lut[(hi << 4) | lo]) m[lo] |= static_cast<std::uint8_t>(1u << hi);
        }
    }
    return m;
}

alignas(64) constexpr auto kH1TokenLut = build_h1_token_lut();
alignas(64) constexpr auto kH1ValueLut = build_h1_value_lut();
alignas(16) constexpr auto kH1TokenLoMask = build_h1_token_lo_mask();
alignas(16) constexpr std::array<std::uint8_t, 16> kH1TokenHiBit = {
    0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

[[nodiscard]] __attribute__((noinline)) bool is_valid_h1_token(std::string_view s) noexcept {
    const std::size_t n = s.size();
    if (n == 0) return false;
    const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
    std::size_t i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t lo_tbl = vld1q_u8(kH1TokenLoMask.data());
    const uint8x16_t hi_tbl = vld1q_u8(kH1TokenHiBit.data());
    const uint8x16_t mask0f = vdupq_n_u8(0x0fu);
    const uint8x16_t zero = vdupq_n_u8(0u);
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(p + i);
        const uint8x16_t lo = vqtbl1q_u8(lo_tbl, vandq_u8(v, mask0f));
        const uint8x16_t hi = vqtbl1q_u8(hi_tbl, vshrq_n_u8(v, 4));
        if (vmaxvq_u8(vceqq_u8(vandq_u8(lo, hi), zero)) != 0) [[unlikely]] return false;
    }
    if (i + 8 <= n) {
        const uint8x8_t v = vld1_u8(p + i);
        const uint8x8_t lo = vqtbl1_u8(lo_tbl, vand_u8(v, vdup_n_u8(0x0fu)));
        const uint8x8_t hi = vqtbl1_u8(hi_tbl, vshr_n_u8(v, 4));
        if (vmaxv_u8(vceq_u8(vand_u8(lo, hi), vdup_n_u8(0u))) != 0) [[unlikely]] return false;
        i += 8;
    }
#elif defined(__SSSE3__)
    const __m128i lo_tbl = _mm_load_si128(reinterpret_cast<const __m128i*>(kH1TokenLoMask.data()));
    const __m128i hi_tbl = _mm_load_si128(reinterpret_cast<const __m128i*>(kH1TokenHiBit.data()));
    const __m128i mask0f = _mm_set1_epi8(0x0f);
    const __m128i zero = _mm_setzero_si128();
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i lo = _mm_shuffle_epi8(lo_tbl, _mm_and_si128(v, mask0f));
        const __m128i hi_idx = _mm_and_si128(_mm_srli_epi16(v, 4), mask0f);
        const __m128i hi = _mm_shuffle_epi8(hi_tbl, hi_idx);
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_and_si128(lo, hi), zero)) != 0) [[unlikely]] return false;
    }
#endif
    for (; i < n; ++i) {
        if (!kH1TokenLut[p[i]]) [[unlikely]] return false;
    }
    return true;
}

[[nodiscard]] __attribute__((noinline)) bool is_valid_h1_value(std::string_view s) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
    const std::size_t n = s.size();
    std::size_t i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t v20 = vdupq_n_u8(0x20u);
    const uint8x16_t vtab = vdupq_n_u8('\t');
    const uint8x16_t v7f = vdupq_n_u8(0x7fu);
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(p + i);
        const uint8x16_t bad = vorrq_u8(
            vandq_u8(vcltq_u8(v, v20), vmvnq_u8(vceqq_u8(v, vtab))),
            vceqq_u8(v, v7f));
        if (vmaxvq_u8(bad) != 0) [[unlikely]] return false;
    }
#elif defined(__SSE2__)
    const __m128i v80 = _mm_set1_epi8(static_cast<char>(0x80u));
    const __m128i v20_bias = _mm_set1_epi8(static_cast<char>(0x20u ^ 0x80u));
    const __m128i vtab = _mm_set1_epi8('\t');
    const __m128i v7f = _mm_set1_epi8(0x7f);
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i lt20 = _mm_cmplt_epi8(_mm_xor_si128(v, v80), v20_bias);
        const __m128i bad = _mm_or_si128(
            _mm_andnot_si128(_mm_cmpeq_epi8(v, vtab), lt20),
            _mm_cmpeq_epi8(v, v7f));
        if (_mm_movemask_epi8(bad) != 0) [[unlikely]] return false;
    }
#endif
    for (; i < n; ++i) {
        if (!kH1ValueLut[p[i]]) [[unlikely]] return false;
    }
    return true;
}


__attribute__((target("avx2"),noinline))
bool token_wide(std::string_view s) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
    std::size_t i=0;
    const auto lo_tbl=_mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kH1TokenLoMask.data())));
    const auto hi_tbl=_mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kH1TokenHiBit.data())));
    const auto mask=_mm256_set1_epi8(0xf);
    for(;s.size()-i>=32;i+=32) {
        const auto v=_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p+i));
        const auto lo=_mm256_shuffle_epi8(lo_tbl,_mm256_and_si256(v,mask));
        const auto hi=_mm256_shuffle_epi8(hi_tbl,_mm256_and_si256(_mm256_srli_epi16(v,4),mask));
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_and_si256(lo,hi),_mm256_setzero_si256()))) return false;
    }
    return i==s.size() ? i!=0 : is_valid_h1_token(s.substr(i));
}
__attribute__((target("avx2"),noinline))
bool field_wide(std::string_view s) noexcept {
    const auto* p=reinterpret_cast<const std::uint8_t*>(s.data());
    std::size_t i=0;
    const auto lim=_mm256_set1_epi8(0x1f);
    const auto del=_mm256_set1_epi8(0x7f);
    const auto tab=_mm256_set1_epi8('\t');
    for(;s.size()-i>=32;i+=32) {
        auto v=_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p+i));
        auto bad=_mm256_cmpeq_epi8(_mm256_max_epu8(v,lim),lim)|_mm256_cmpeq_epi8(v,del);
        bad &= ~_mm256_cmpeq_epi8(v,tab);
        if(_mm256_movemask_epi8(bad))return false;
    }
    return is_valid_h1_value(s.substr(i));
}
__attribute__((noinline))
void ws_old(std::uint8_t* p,std::size_t n,std::uint32_t m) noexcept {
    const std::uint64_t mask8=std::uint64_t{m}|(std::uint64_t{m}<<32);
    std::size_t i=0;
    for(;i+8<=n;i+=8){std::uint64_t w;std::memcpy(&w,p+i,8);w^=mask8;std::memcpy(p+i,&w,8);}
    auto* mask=reinterpret_cast<const std::uint8_t*>(&m);
    for(;i<n;++i)p[i]^=mask[i&3];
}
__attribute__((target("avx2"),noinline))
void ws_wide(std::uint8_t* p,std::size_t n,std::uint32_t m) noexcept {
    const auto mask=_mm256_set1_epi32(std::bit_cast<std::int32_t>(m));
    std::size_t i=0;
    for(;n-i>=32;i+=32) {
        auto v=_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p+i));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p+i),_mm256_xor_si256(v,mask));
    }
    ws_old(p+i,n-i,m);
}

int main(){
    if(!__builtin_cpu_supports("avx2"))return 2;
    std::mt19937_64 rng(303);
    for(std::size_t n=0;n<512;++n) {
        for(unsigned k=0;k<64;++k) {
            std::string input(n,'A');
            if(n&&k%4!=0)input[rng()%n]=static_cast<char>(rng());
            if(is_valid_h1_token(input)!=token_wide(input)||is_valid_h1_value(input)!=field_wide(input))return 1;
            std::vector<std::uint8_t>a(n+64),b;
            for(auto&x:a)x=static_cast<std::uint8_t>(rng());b=a;
            auto offset=k%32;auto mask=static_cast<std::uint32_t>(rng());
            ws_old(a.data()+offset,n,mask);ws_wide(b.data()+offset,n,mask);
            if(a!=b)return 1;
        }
    }
    std::puts("H1/WS parity 32768 randomized size/byte/mask/alignment cases");
    using Fn=bool(*)(std::string_view) noexcept;
    for(bool token:{true,false}) for(std::size_t n:{16uz,32uz,64uz,128uz,256uz,1024uz,8192uz}) {
        for(int shape=0;shape<3;++shape) {
            std::string v(n,'A');if(shape==1)v[n-1]='\r';if(shape==2)v[0]='\r';
            Fn f[2]={token?is_valid_h1_token:is_valid_h1_value,token?token_wide:field_wide};
            std::array<std::array<double,6>,2> samples{};
            const auto count=std::clamp<std::size_t>(5000000/n,1000,100000);
            for(int r=0;r<6;++r)for(int j=0;j<2;++j){
                auto k=(r+j)%2;unsigned sum=0;const auto start=std::chrono::steady_clock::now();
                for(std::size_t i=0;i<count;++i){asm volatile(""::"g"(v.data()):"memory");sum+=f[k](v);}
                samples[k][r]=std::chrono::duration<double,std::nano>(std::chrono::steady_clock::now()-start).count()/count;
                if(sum!=(shape==0?count:0))return 1;
            }
            for(auto&x:samples)std::sort(x.begin(),x.end());
            std::printf("H1Validation token=%d len=%zu shape=%d baseline=%.3f candidate=%.3f ns/op\n",token,n,shape,(samples[0][2]+samples[0][3])/2,(samples[1][2]+samples[1][3])/2);
        }
    }
    using W=void(*)(std::uint8_t*,std::size_t,std::uint32_t) noexcept;
    W f[2]={ws_old,ws_wide};
    for(std::size_t n:{64uz,125uz,256uz,1024uz,8192uz,65536uz}) {
        std::vector<std::uint8_t> v(n+64,0xa5);
        std::array<std::array<double,6>,2> samples{};
        const auto count=std::clamp<std::size_t>(50000000/n,1000,300000);
        for(int r=0;r<6;++r)for(int j=0;j<2;++j) {
            auto k=(r+j)%2;const auto start=std::chrono::steady_clock::now();
            for(std::size_t i=0;i<count;++i)f[k](v.data()+1,n,0x2345a678);
            samples[k][r]=std::chrono::duration<double,std::nano>(std::chrono::steady_clock::now()-start).count()/count;
            asm volatile(""::"g"(v.data()):"memory");
        }
        for(auto&x:samples)std::sort(x.begin(),x.end());
        std::printf("WSUnmask len=%zu baseline=%.3f candidate=%.3f ns/op\n",n,(samples[0][2]+samples[0][3])/2,(samples[1][2]+samples[1][3])/2);
    }
}
