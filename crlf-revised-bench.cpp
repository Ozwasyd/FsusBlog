#include <immintrin.h>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <string>
#include <string_view>
#include <array>
#include <random>
#include <algorithm>
std::size_t baseline_double(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const __m128i cr = _mm_set1_epi8('\r');
    std::size_t i = 0;
    while (i + 19 <= len) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 2));
        const __m128i eq = _mm_and_si128(_mm_cmpeq_epi8(v0, cr), _mm_cmpeq_epi8(v2, cr));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(eq));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (p[pos + 1] == '\n' && p[pos + 3] == '\n') return pos;
            mask &= (mask - 1u);
        }
        i += 16;
    }
    for (; i + 4 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') return i;
    }
    return std::string_view::npos;
}

std::size_t baseline_single(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const __m128i cr = _mm_set1_epi8('\r');
    std::size_t i = 0;
    while (i + 17 <= len) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, cr)));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (pos + 1 < len && p[pos + 1] == '\n') return pos;
            mask &= (mask - 1u);
        }
        i += 16;
    }
    for (; i + 2 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n') return i;
    }
    return std::string_view::npos;
}


template<bool Double>
__attribute__((target("avx2")))
static std::size_t scan_crlf_revised(const std::uint8_t* p,std::size_t len,std::size_t& i) noexcept {
    const auto cr=_mm256_set1_epi8('\r');
    const auto lf=_mm256_set1_epi8('\n');
    if constexpr(Double) {
        for(;len-i>=35;i+=32) {
            const auto a=_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p+i));
            const auto b=_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p+i+2));
            auto mask=static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(a,cr)&_mm256_cmpeq_epi8(b,cr)));
            while(mask) {
                auto pos=i+std::countr_zero(mask);
                if(p[pos+1]=='\n'&&p[pos+3]=='\n')return pos;
                mask&=mask-1;
            }
        }
    } else {
        for(;len-i>=32;i+=31) {
            const auto v=_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p+i));
            const auto m0=static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v,cr)));
            const auto m1=static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v,lf)));
            const auto hit=m0&(m1>>1);
            if(hit)return i+std::countr_zero(hit);
        }
    }
    return std::string_view::npos;
}
std::size_t revised_double(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const __m128i cr = _mm_set1_epi8('\r');
    std::size_t i = 0;
    if (i + 19 <= len) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 2));
        const __m128i eq = _mm_and_si128(_mm_cmpeq_epi8(v0, cr), _mm_cmpeq_epi8(v2, cr));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(eq));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (p[pos + 1] == '\n' && p[pos + 3] == '\n') return pos;
            mask &= (mask - 1u);
        }
        i += 16;
        if (len >= 256 && __builtin_cpu_supports("avx2")) {
            const auto hit=scan_crlf_revised<true>(p,len,i);
            if(hit!=std::string_view::npos)return hit;
        }
    }
    while (i + 19 <= len) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 2));
        const __m128i eq = _mm_and_si128(_mm_cmpeq_epi8(v0, cr), _mm_cmpeq_epi8(v2, cr));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(eq));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (p[pos + 1] == '\n' && p[pos + 3] == '\n') return pos;
            mask &= (mask - 1u);
        }
        i += 16;
    }
    for (; i + 4 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') return i;
    }
    return std::string_view::npos;
}

std::size_t revised_single(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const __m128i cr = _mm_set1_epi8('\r');
    std::size_t i = 0;
    if (i + 17 <= len) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, cr)));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (pos + 1 < len && p[pos + 1] == '\n') return pos;
            mask &= (mask - 1u);
        }
        i += 16;
        if (len >= 256 && __builtin_cpu_supports("avx2")) {
            const auto hit=scan_crlf_revised<false>(p,len,i);
            if(hit!=std::string_view::npos)return hit;
        }
    }
    while (i + 17 <= len) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, cr)));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (pos + 1 < len && p[pos + 1] == '\n') return pos;
            mask &= (mask - 1u);
        }
        i += 16;
    }
    for (; i + 2 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n') return i;
    }
    return std::string_view::npos;
}

int main() {
    if(!__builtin_cpu_supports("avx2"))return 2;
    std::mt19937_64 rng(303);
    for(int i=0;i<20000;++i) {
        std::string s(rng()%2049,'a');
        for(auto&ch:s)ch="aaa\r\nx"[rng()%6];
        if(i%2&&s.size()>=4)s.replace(rng()%(s.size()-3),4,"\r\n\r\n");
        for(bool d:{false,true}){
            auto ref=s.find(d?"\r\n\r\n":"\r\n");
            auto a=d?baseline_double(s.data(),s.size()):baseline_single(s.data(),s.size());
            auto b=d?revised_double(s.data(),s.size()):revised_single(s.data(),s.size());
            if(a!=ref||b!=ref)return 1;
        }
    }
    std::puts("CRLF revised 40000 first-match cases matched");
    using Fn=std::size_t(*)(const char*,std::size_t) noexcept;
    for(bool d:{false,true})for(std::size_t n:{16uz,64uz,127uz,128uz,129uz,256uz,1024uz,4096uz})for(int shape=0;shape<4;++shape){
        std::string s(n,'a');std::string_view needle=d?"\r\n\r\n":"\r\n";
        if(shape==3)for(std::size_t j=0;j+3<n;j+=7){s[j]='\r';s[j+2]='\n';}
        if(shape!=2)s.replace(shape==0?2:n-needle.size(),needle.size(),needle);
        auto ref=s.find(needle);
        Fn f[2]={d?baseline_double:baseline_single,d?revised_double:revised_single};
        std::array<std::array<double,8>,2> samples{};
        constexpr unsigned count=150000;
        for(unsigned round=0;round<8;++round)for(unsigned j=0;j<2;++j){
            auto k=(round+j)%2;std::size_t checksum=0;
            const auto start=std::chrono::steady_clock::now();
            for(unsigned i=0;i<count;++i){asm volatile(""::"g"(s.data()):"memory");checksum+=f[k](s.data(),s.size());}
            if(checksum!=ref*count)return 1;
            samples[k][round]=std::chrono::duration<double,std::nano>(std::chrono::steady_clock::now()-start).count()/count;
        }
        for(auto&v:samples)std::sort(v.begin(),v.end());
        std::printf("CRLFRevised double=%d len=%zu shape=%d baseline=%.3f candidate=%.3f ns/op\n",d,n,shape,(samples[0][3]+samples[0][4])/2,(samples[1][3]+samples[1][4])/2);
    }
}
