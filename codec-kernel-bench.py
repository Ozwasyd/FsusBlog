"""Extract the exact two caller-buffer decoders and benchmark valid inputs."""
from pathlib import Path
import subprocess

def read(rev, path):
    return subprocess.check_output(["git", "show", f"{rev}:{path}"], text=True)

def part(s, start, end, last=False):
    i = s.rindex(start) if last else s.index(start)
    return s[i:s.index(end, i)]

code = """#include <immintrin.h>
#include <array>
#include <span>
#include <string_view>
#include <vector>
#include <chrono>
#include <cstdio>
#include <random>
#include <algorithm>
#include <cstdint>
"""
for name, rev in (("reference", "0e67c42"), ("candidate", "4613d097cbd7bb537dc8f1ed43523121eed3ff28")):
    s = read(rev, "src/base/types_simd.cpp")
    m = read(rev, "src/base/types.cppm")
    tables = part(m, "consteval std::array<std::uint8_t, 256> build_b64_decode_lut", "alignas(64) inline constexpr auto HexPairLut")
    tables += part(m, "alignas(64) inline constexpr auto B64DecodeStd", "\n\n} // namespace detail")
    if name == "candidate":
        core = s[s.index('__attribute__((target("avx2")))\nstatic bool base64_blocks_avx2'):s.index("\ntemplate<bool Double>",s.rindex("bool base64_decode_simd("))]
        tables += "\ninline bool has_avx2() { return __builtin_cpu_supports(\"avx2\"); }\n"
    else:
        core = part(s, "bool base64_decode_simd(", "\nstd::size_t find_crlfcrlf_simd", last=True)
    api = part(m, "[[nodiscard]] inline bool base64_decode_into(", "\n[[nodiscard]] inline std::optional")
    api = api.replace("[[nodiscard]] inline bool base64_decode_into", "[[gnu::noinline]] bool base64_decode_into")
    code += "\nnamespace "+name+" { namespace detail {\n"+tables+"\n"+core+"\n}\n"+api+"\n}\n"
code += r"""
using Fn=bool(*)(std::string_view,std::span<std::uint8_t>,std::size_t&,bool,bool) noexcept;
int main() {
    std::array<Fn,2> fn{reference::base64_decode_into,candidate::base64_decode_into};
    std::mt19937 rng(305);
    std::size_t checked=0;
    for(bool url:{false,true}) for(std::size_t len=0;len<1024;++len) {
        const auto alphabet=url?"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_":"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::vector<char> data(len); for(auto& c:data)c=alphabet[rng()%64];
        for(int bad=0;bad<2;++bad) {
            if(bad && len)data[rng()%len]='!';
            std::vector<std::uint8_t>a((len+3)/4*3+16,0xa5),b=a;
            std::size_t na=0,nb=0;
            bool x=fn[0]({data.data(),len},{a.data(),(len+3)/4*3},na,url,false);
            bool y=fn[1]({data.data(),len},{b.data(),(len+3)/4*3},nb,url,false);
            if(x!=y || (x&&(na!=nb||!std::equal(a.begin(),a.begin()+na,b.begin()))) ||
                !std::all_of(b.end()-16,b.end(),[](auto v){return v==0xa5;})) {
                std::printf("FAIL len=%zu url=%d bad=%d\n",len,url,bad);return 1;
            }
            ++checked;
        }
    }
    std::printf("Base64 valid/malformed parity: %zu cases\n",checked);
    for(std::size_t len:{48u,60u,64u,68u,76u,96u,128u,256u,1024u,4096u,98304u}) {
        std::vector<char>data(len,'A');std::vector<std::uint8_t>out(len/4*3);
        auto loops=std::clamp<std::size_t>(16000000/len,256,400000);
        std::array<std::array<double,8>,2> samples{};
        for(std::size_t i=0;i<8;++i)for(std::size_t j=0;j<2;++j) {
            const std::size_t f=(i+j)%2; std::size_t n=0; std::uint64_t sum=0;
            auto start=std::chrono::steady_clock::now();
            for(std::size_t k=0;k<loops;++k){data[0]=(k&1)?'A':'B';if(!fn[f]({data.data(),len},out,n,false,false))return 2;sum+=out[0];}
            auto elapsed=std::chrono::steady_clock::now()-start;
            asm volatile(""::"r"(sum):"memory");
            samples[f][i]=std::chrono::duration<double,std::nano>(elapsed).count()/loops;
        }
        std::printf("B64 decode %zu",len);
        for(auto& s:samples){std::sort(s.begin(),s.end());std::printf(" %.3f",(s[3]+s[4])/2);}
        std::puts(" ns/op (reference candidate)");
    }
}
"""
Path("/tmp/codec-kernel.cpp").write_text(code)
