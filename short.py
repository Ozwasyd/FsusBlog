from pathlib import Path
import subprocess as sp
def section(s,start,end):
 a=s.index(start)
 return s[a:s.index(end,a)]
z=Path('src/core/zip.cpp').read_text()
b=Path('src/base/types_simd.cpp').read_text()
ref=sp.check_output(['git','show','0e67c42:src/base/types_simd.cpp']).decode()
code='''#include <immintrin.h>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <algorithm>
#include <chrono>
#include <array>
#include <cstdlib>
using namespace std;
uint32_t read_u32_le(const uint8_t*p){uint32_t v; memcpy(&v,p,4);return v;}
uint64_t read_u64_le(const uint8_t*p){uint64_t v; memcpy(&v,p,8);return v;}
bool has_avx2(){return __builtin_cpu_supports("avx2");}
'''
code+=section(z,'[[maybe_unused]] consteval std::uint32_t crc32_xpow_refl','#if')
code+=section(z,'consteval std::array<std::uint32_t, 8 * 256> build_crc32_slice8_table','#endif')
code+=section(z,'inline std::uint32_t crc32_x64_reduce_128','template<unsigned Bits>')
code+=section(b,'alignas(16) constexpr std::uint8_t kB64StdTbl[64]','#if')
code+=section(ref[ref.rindex('void base64_encode_simd('):],'void base64_encode_simd','\n}\n').replace('void base64_encode_simd','[[gnu::noinline]] void old_encode')+'\n}\n'
code+=section(b,'__attribute__((target("avx2")))\nstatic void base64_encode_avx2','__attribute__((target("avx2")))\nstatic bool base64_blocks_avx2').replace('void base64_encode_simd','[[gnu::noinline]] void base64_encode_simd')
code+='''
template<bool Wide> [[gnu::noinline]] unsigned compute(unsigned c,const uint8_t*p,int n){
    if constexpr(Wide) {if(n>=8)return crc32_short<8>(c,p,n);if(n>=4)return crc32_short<4>(c,p,n);}
    return ~crc32_slice8_raw(c,p,n);
}
template<class Fn> double ns(int n, Fn f) {
    double m[5];
    for(int j=0;j<5;++j){
        auto start=chrono::steady_clock::now();
        uint64_t sum=0;for(int i=0;i<n;i++)sum+=f(i);
        asm volatile(""::"r"(sum):"memory");
        m[j]=chrono::duration<double,nano>(chrono::steady_clock::now()-start).count()/n;
    }
    sort(m,m+5);return m[2];
}
int main(){
    static uint8_t data[200000];static char a[250000],b[250000];
    for(auto& v:data)v=rand();
    for(int n=4;n<16;++n){
        for(int i=0;i<10000;i++)if(compute<false>(i,data+i,n)!=compute<true>(i,data+i,n)) return 1;
        printf("CRC %d %.3f %.3f ns\\n",n,ns(500000,[&](int i){return compute<false>(i,data+(i&63),n);}),ns(500000,[&](int i){return compute<true>(i,data+(i&63),n);}));
    }
    for(int n=8;n<300;++n)for(int i=0;i<32;i++) {
        old_encode(a,data+i,n,i&1);base64_encode_simd(b,data+i,n,i&1);
        if(memcmp(a,b,n*4))return 2;
    }
    for(int n:{8,12,16,32,64,128,1024,32768}){
        auto bench=[&](auto fn){return ns(8000000/n,[&](int i){fn(a,data+(i&63),n,i&1);return a[i&15];});};
        printf("B64 %d %.3f %.3f ns\\n",n*3,bench(old_encode),bench(base64_encode_simd));
    }
}
'''
Path('/tmp/short.cpp').write_text(code)
