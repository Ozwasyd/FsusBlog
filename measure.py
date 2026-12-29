import subprocess as sp
from pathlib import Path
def between(s,a,b):
    off=s.index(a)
    return s[off:s.index(b,off)]
base=sp.check_output(['git','show','0e67c42:src/core/crypto.cpp']).decode()
current=Path('src/core/crypto.cpp').read_text()
constants=between(base,'alignas(64) constexpr std::array<std::uint64_t, 80> K512','#if')+between(base,'alignas(64) constexpr std::array<std::uint32_t, 64> K256','#if')
def sha(s):return between(s,'__attribute__((target("avx2,bmi2")))\nvoid sha512_compress_blocks_avx2','\n#endif')
def sha256(s):return between(s,'__attribute__((target("sha,sse4.1")))\nvoid sha256_compress_blocks_shani','__attribute__((always_inline, target("sha,sse4.1")))')
code='''#include <array>
#include <cstdint>
#include <bit>
#include <chrono>
#include <cstdio>
#include <immintrin.h>
#include <algorithm>
#include <cstdlib>
'''+constants
calls=''
def variant(name,s,num=512):
 global code,calls
 fn='sha512_compress_blocks_avx2' if num==512 else 'sha256_compress_blocks_shani'
 code+=s.replace('void '+fn,'[[gnu::noinline]] void '+name)+'\n'
 calls+=f'    run("{name}",{name});\n'
for kind,src in [('old',sha(base)),('pair',sha(current))]:
 for tgt in ['avx2,bmi2','avx2,bmi2,bmi','avx2,bmi2,bmi,avx512vl,avx512f']:
    if 'avx512' in tgt and 'avx512vl' not in Path('/proc/cpuinfo').read_text(): continue
    v=src.replace('avx2,bmi2',tgt)
    for rnd in ['original','first','early','asm','asm2']:
        w=v
        if rnd=='first':
            w=v.replace('(rh) + s1_ + ch_ + (wki)','((rh) + (wki)) + (ch_ + s1_)')
        elif rnd=='early':
            w=v.replace('(rh) + s1_ + ch_ + (wki)','((rh) + (wki)) + ch_ + s1_').replace('((ra) & (rb)) ^ ((ra) & (rc)) ^ ((rb) & (rc))','((rb) & (rc)) ^ ((ra) & ((rb) ^ (rc)))')
        elif rnd.startswith('asm'):
            w=v.replace('const std::uint64_t t1_ = (rh) + s1_ + ch_ + (wki);','std::uint64_t w_ = (rh) + (wki); asm("" : "+r"(w_)); const std::uint64_t t1_ = w_ + ch_ + s1_;')
            if rnd=='asm2':w=w.replace('((ra) & (rb)) ^ ((ra) & (rc)) ^ ((rb) & (rc))','((ra) & (rb)) | (((ra) | (rb)) & (rc))')
        variant(kind+'_'+str(len(tgt))+'_'+rnd,w)
for name,src in [('old256',base),('new256',current)] if 'sha_ni' in Path('/proc/cpuinfo').read_text() else []:
 for ext in ['',',avx',',avx2']:
    variant(name+str(len(ext)),sha256(src).replace('sha,sse4.1','sha,sse4.1'+ext),256)
code+='''
alignas(64) std::uint8_t buf[1<<20];
template<class T> void run(const char* name, void(*fn)(std::array<T,8>&, const std::uint8_t*, std::size_t) noexcept) {
    std::array<T,8> st{};
    double m[5];
    for(int i=0;i<5;++i) {
        auto t=std::chrono::steady_clock::now();
        for(int j=0;j<10;++j)fn(st,buf,sizeof(buf)/sizeof(T)/16);
        m[i]=10/std::chrono::duration<double>(std::chrono::steady_clock::now()-t).count();
    }
    std::sort(m,m+5);
    printf("speed %-26s %7.2f %7.2f %llx\\n",name,m[2],m[4],(unsigned long long)st[3]);
}
int main() {
    for(auto& c:buf)c=rand();
'''+calls+'}\n'
Path('/tmp/kernels.cpp').write_text(code)
