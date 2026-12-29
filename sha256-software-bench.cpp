#include <immintrin.h>
#include <array>
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <random>
#include <vector>
#include <cstring>
static std::uint32_t read_u32_be(const std::uint8_t* p) noexcept { std::uint32_t x; std::memcpy(&x,p,4); return std::byteswap(x); }
alignas(64) constexpr std::array<std::uint32_t, 64> K256 = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};
__attribute__((noinline)) void baseline(std::array<std::uint32_t,8>& st,const std::uint8_t* blk,std::size_t nblocks) noexcept {
    for (std::size_t bi = 0; bi < nblocks; ++bi, blk += 64) {
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i) w[i] = read_u32_be(blk + i * 4);
        for (int i = 16; i < 64; ++i) {
            std::uint32_t s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            std::uint32_t s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        auto [a, b, c, d, e, f, g, h] = st;
        for (int i = 0; i < 64; ++i) {
            std::uint32_t S1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            std::uint32_t ch = (e & f) ^ ((~e) & g);
            std::uint32_t t1 = h + S1 + ch + K256[static_cast<std::size_t>(i)] + w[i];
            std::uint32_t S0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            std::uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        st[0] += a; st[1] += b; st[2] += c; st[3] += d;
        st[4] += e; st[5] += f; st[6] += g; st[7] += h;
    }
}

__attribute__((target("avx2,bmi2")))
void sha256_software(std::array<std::uint32_t,8>& st,const std::uint8_t* blk,std::size_t nblocks) noexcept {
#define ROR32(v,r) _mm_or_si128(_mm_srli_epi32((v),(r)),_mm_slli_epi32((v),32-(r)))
#define SIG0(v) _mm_xor_si128(_mm_xor_si128(ROR32((v),7),ROR32((v),18)),_mm_srli_epi32((v),3))
#define SIG1(v) _mm_xor_si128(_mm_xor_si128(ROR32((v),17),ROR32((v),19)),_mm_srli_epi32((v),10))
#define SCHED(w0,w1,w2,w3,r) do { \
    const auto p15_=_mm_alignr_epi8((w1),(w0),4); \
    const auto p7_=_mm_alignr_epi8((w3),(w2),4); \
    const auto base_=_mm_add_epi32(_mm_add_epi32((w0),SIG0(p15_)),p7_); \
    const auto lower_=_mm_add_epi32(base_,SIG1(_mm_srli_si128((w3),8))); \
    (w0)=_mm_add_epi32(lower_,SIG1(_mm_slli_si128(lower_,8))); \
    _mm_store_si128(reinterpret_cast<__m128i*>(wk+((r)&15)),_mm_add_epi32((w0),_mm_load_si128(reinterpret_cast<const __m128i*>(K256.data()+(r))))); \
} while(0)
#define ROUND(a,b,c,d,e,f,g,h,w) do { \
    const auto S1_=std::rotr((e),6)^std::rotr((e),11)^std::rotr((e),25); \
    const auto ch_=((e)&(f))^((~(e))&(g)); \
    const auto t1_=((h)+(w))+ch_+S1_; \
    const auto S0_=std::rotr((a),2)^std::rotr((a),13)^std::rotr((a),22); \
    const auto maj_=((a)&(b))^((a)&(c))^((b)&(c)); \
    (d)+=t1_; (h)=t1_+S0_+maj_; \
} while(0)
#define R4(a,b,c,d,e,f,g,h,i) do { \
    ROUND(a,b,c,d,e,f,g,h,wk[(i)]); \
    ROUND(h,a,b,c,d,e,f,g,wk[(i)+1]); \
    ROUND(g,h,a,b,c,d,e,f,wk[(i)+2]); \
    ROUND(f,g,h,a,b,c,d,e,wk[(i)+3]); \
} while(0)
    const auto swap=_mm_setr_epi8(3,2,1,0,7,6,5,4,11,10,9,8,15,14,13,12);
    alignas(16) std::uint32_t wk[16];
    for(;nblocks;--nblocks,blk+=64) {
        auto w0=_mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blk)),swap);
        auto w1=_mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blk+16)),swap);
        auto w2=_mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blk+32)),swap);
        auto w3=_mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blk+48)),swap);
        _mm_store_si128(reinterpret_cast<__m128i*>(wk),_mm_add_epi32(w0,_mm_load_si128(reinterpret_cast<const __m128i*>(K256.data()))));
        _mm_store_si128(reinterpret_cast<__m128i*>(wk+4),_mm_add_epi32(w1,_mm_load_si128(reinterpret_cast<const __m128i*>(K256.data()+4))));
        _mm_store_si128(reinterpret_cast<__m128i*>(wk+8),_mm_add_epi32(w2,_mm_load_si128(reinterpret_cast<const __m128i*>(K256.data()+8))));
        _mm_store_si128(reinterpret_cast<__m128i*>(wk+12),_mm_add_epi32(w3,_mm_load_si128(reinterpret_cast<const __m128i*>(K256.data()+12))));
        auto [a,b,c,d,e,f,g,h]=st;
        for(std::size_t r=0;r<48;r+=16) {
            R4(a,b,c,d,e,f,g,h,0); SCHED(w0,w1,w2,w3,r+16);
            R4(e,f,g,h,a,b,c,d,4); SCHED(w1,w2,w3,w0,r+20);
            R4(a,b,c,d,e,f,g,h,8); SCHED(w2,w3,w0,w1,r+24);
            R4(e,f,g,h,a,b,c,d,12); SCHED(w3,w0,w1,w2,r+28);
        }
        R4(a,b,c,d,e,f,g,h,0);
        R4(e,f,g,h,a,b,c,d,4);
        R4(a,b,c,d,e,f,g,h,8);
        R4(e,f,g,h,a,b,c,d,12);
        st[0]+=a;st[1]+=b;st[2]+=c;st[3]+=d;st[4]+=e;st[5]+=f;st[6]+=g;st[7]+=h;
    }
#undef R4
#undef ROUND
#undef SCHED
#undef SIG1
#undef SIG0
#undef ROR32
}

using State=std::array<std::uint32_t,8>;
using Fn=void(*)(State&,const std::uint8_t*,std::size_t) noexcept;
int main() {
    if(!__builtin_cpu_supports("avx2")||!__builtin_cpu_supports("bmi2")) return 2;
    std::mt19937_64 rng{302};
    std::vector<std::uint8_t> data(1048576+64);
    for(auto& b:data)b=static_cast<std::uint8_t>(rng());
    for(int i=0;i<10000;++i) {
        State a;for(auto& v:a)v=static_cast<std::uint32_t>(rng());auto b=a;
        baseline(a,data.data()+i%64,1+i%17);sha256_software(b,data.data()+i%64,1+i%17);
        if(a!=b){std::printf("parity failure %d\n",i);return 1;}
    }
    std::puts("SHA256 software 10000 randomized compression states, offsets and counts matched");
    Fn f[2]={baseline,sha256_software};
    for(std::size_t n:{1u,2u,8u,64u,8192u}) {
        const auto loops=std::clamp<std::size_t>(200000/n,32,100000);
        std::array<std::array<double,8>,2> v{};
        for(std::size_t r=0;r<8;++r)for(std::size_t a=0;a<2;++a) {
            const auto k=(r+a)%2;State state{};const auto t=std::chrono::steady_clock::now();
            for(std::size_t i=0;i<loops;++i) f[k](state,data.data()+(i&63),n);
            const auto elapsed=std::chrono::steady_clock::now()-t;
            asm volatile(""::"r"(state[0]):"memory");
            v[k][r]=std::chrono::duration<double,std::nano>(elapsed).count()/loops/n;
        }
        for(auto& a:v)std::sort(a.begin(),a.end());
        std::printf("SHA256 software blocks=%zu baseline=%.3f candidate=%.3f ns/block\n",n,(v[0][3]+v[0][4])/2,(v[1][3]+v[1][4])/2);
    }
}
