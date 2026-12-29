"""Compare the exact final SHA-512 compressors and all supported x86 dispatches."""
from pathlib import Path
import subprocess
def read(rev):
    return subprocess.check_output(["git", "show", f"{rev}:src/core/crypto.cpp"],text=True)
def sub(s,start,end):
    i=s.index(start)
    return s[i:s.index(end,i)]
old=read("20fda3cb1dfdea330da410ec4a3932ab48da97c7")
new=read("658ebe839bec9c61215904e53e57d12dbe386827")
code="""#include <immintrin.h>
#include <cpuid.h>
#include <array>
#include <cstdint>
#include <cstdio>
#include <bit>
#include <random>
#include <algorithm>
#include <chrono>
#include <vector>
"""
code+=sub(new,"alignas(64) constexpr std::array<std::uint64_t, 80> K512","#if")
code+=sub(old,'__attribute__((target("avx2,bmi2")))\nvoid sha512_compress_blocks_avx2','\n#endif').replace("sha512_compress_blocks_avx2","baseline")
code+=sub(new,"bool has_sha512_ni()","\n#endif")
code+=r"""
using State=std::array<std::uint64_t,8>;
using Fn=void(*)(State&,const std::uint8_t*,std::size_t) noexcept;
int main(){
    if(!__builtin_cpu_supports("avx2")||!__builtin_cpu_supports("bmi2"))return 2;
    std::vector<Fn> f{baseline,sha512_compress_blocks_avx2};
    std::vector<const char*> names{"baseline","AVX2"};
    if(__builtin_cpu_supports("avx512f")&&__builtin_cpu_supports("avx512vl")&&__builtin_cpu_supports("bmi")){
        f.push_back(sha512_compress_blocks_vl);names.push_back("VL");
    }
    if(has_sha512_ni()){f.push_back(sha512_compress_blocks_ni);names.push_back("NI");}
    std::printf("SHA512 NI supported %d\n",has_sha512_ni());
    std::mt19937_64 rng{301};std::vector<std::uint8_t> data(1048576+64);
    for(auto& b:data)b=rng();
    for(int i=0;i<10000;++i){
        State seed;for(auto& v:seed)v=rng();
        State expected=seed;auto offset=i%64;auto count=1+i%17;
        baseline(expected,data.data()+offset,count);
        for(auto fn:f){auto candidate=seed;fn(candidate,data.data()+offset,count);if(candidate!=expected){std::printf("parity error %d\n",i);return 1;}}
    }
    std::puts("SHA512 10000 randomized initial-state/offset/count parity");
    for(std::size_t n:{1u,2u,8u,64u,8192u}){
        auto loops=std::clamp<std::size_t>(200000/n,32,100000);
        std::vector<std::array<double,8>> samples(f.size());
        for(std::size_t round=0;round<8;++round)for(std::size_t j=0;j<f.size();++j){
            auto k=(round+j)%f.size();State state{};
            auto before=std::chrono::steady_clock::now();
            for(std::size_t i=0;i<loops;++i)f[k](state,data.data()+(i&63),n);
            auto elapsed=std::chrono::steady_clock::now()-before;
            asm volatile(""::"r"(state[0]):"memory");
            samples[k][round]=std::chrono::duration<double,std::nano>(elapsed).count()/loops/n;
        }
        std::printf("SHA512 blocks=%zu",n);
        for(std::size_t k=0;k<f.size();++k){auto& s=samples[k];std::sort(s.begin(),s.end());std::printf(" %s=%.3f",names[k],(s[3]+s[4])/2);}
        std::puts(" ns/block");
    }
}
"""
Path('/tmp/sha512-exact.cpp').write_text(code)
