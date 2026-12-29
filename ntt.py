from pathlib import Path
def sub(s, start, end):
    i=s.index(start)
    return s[i:s.index(end,i)]
kem=Path('src/core/pqc_keccak_kem.cpp').read_text()
dsa=Path('src/core/pqc_mldsa.cpp').read_text()
code='''#include <array>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <random>
#include <immintrin.h>
#include <algorithm>
#include <cstdlib>
'''
code+=sub(kem,'constexpr std::int16_t kKemQ =','[[nodiscard]] inline std::int16_t kem_mont_reduce')
code+=sub(dsa,'constexpr std::int32_t  kDsaQ ','[[maybe_unused]] [[nodiscard]] inline std::int32_t dsa_mont_reduce')
code+=sub(kem,'inline bool kem_has_ifma()', '#endif')
code+=sub(dsa,'inline bool dsa_has_ifma()', '#endif')
code+='''extern "C" void fsus_mlkem_ntt_avx2(int16_t*,const int16_t*,const int16_t*);
extern "C" void fsus_mlkem_invntt_avx2(int16_t*,const int16_t*,const int16_t*);
extern "C" void fsus_mldsa_ntt_avx2(int32_t*,const int32_t*);
extern "C" void fsus_mldsa_invntt_avx2(int32_t*,const int32_t*);
template<class T, class F,class G>
void compare(const char* label,int q,F ref,G simd) {
    std::mt19937 rng(12345);
    std::array<T,256> a,b;
    for (int i=0;i<10000;++i) {
        for(auto& v:a)v=T(int(rng()%(q*2))-q);
        b=a;
        ref(a.data());simd(b.data());
        for(int j=0;j<256;++j)if(a[j]!=b[j]){
            printf("FAIL %s case=%d index=%d %d %d\\n",label,i,j,a[j],b[j]);
            exit(1);
        }
    }
    auto run=[&](auto fn){
        auto t=std::chrono::steady_clock::now();
        for(int j=0;j<200000;++j){fn(b.data());asm volatile(""::"r"(b.data()):"memory");}
        return std::chrono::duration<double,std::nano>(std::chrono::steady_clock::now()-t).count()/200000;
    };
    printf("NTT %s %6.2f %6.2f ns (10k exact comparisons)\\n",label,run(ref),run(simd));
}
int main(){
    if(!dsa_has_ifma()||!kem_has_ifma()){puts("AVX512IFMA unavailable");return 0;}
    compare<int16_t>("KEM",3329,[](auto* p){fsus_mlkem_ntt_avx2(p,kKemTbl.zetas.data(),kKemTbl.zetas_qinv.data());},kem_ntt_ifma<false>);
    compare<int16_t>("KEM_INVERSE",3329,[](auto* p){fsus_mlkem_invntt_avx2(p,kKemTbl.inv_zetas.data(),kKemTbl.inv_zetas_qinv.data());},kem_ntt_ifma<true>);
    compare<int32_t>("DSA",8380417,[](auto* p){fsus_mldsa_ntt_avx2(p,kDsaTbl.zetas.data());},[](auto* p){dsa_ntt_ifma<false>(p,p);});
    compare<int32_t>("DSA_INVERSE",8380417,[](auto* p){fsus_mldsa_invntt_avx2(p,kDsaTbl.inv_zetas.data());},[](auto* p){dsa_ntt_ifma<true>(p,p);});
}
'''
Path('/tmp/ntt.cpp').write_text(code)
