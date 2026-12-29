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
def single(base,paired):
    # Overlap one 128-bit schedule with eight integer round pairs.
    pre=between(paired,'        __m256i words[8];','        for (unsigned pass')
    pre=pre.replace('            const auto second = _mm_loadu_si128(reinterpret_cast<const __m128i*>(blk + 128 + i * 16));\n','')
    pre=pre.replace('_mm256_set_m128i(second, first), bswap64','first, _mm256_castsi256_si128(bswap64)')
    pre=pre.replace('_mm256_broadcastsi128_si256(', '(').replace('_mm256_castsi256_si128(sums)','sums')
    pre='\n'.join(line for line in pre.splitlines() if '(next +' not in line)
    pre=pre.replace('_mm256_','_mm_').replace('__m256i','__m128i').replace('_mm_castsi256_si128(bswap64)','_mm256_castsi256_si128(bswap64)')
    return base[:base.index('        __m256i w0 =')].replace('_mm256_or_si256(_mm256_srli_epi64((v), (r)), _mm256_slli_epi64((v), 64 - (r)))','_mm_or_si128(_mm_srli_epi64((v), (r)), _mm_slli_epi64((v), 64 - (r)))') +pre+'\n'+base[base.index('        for (std::size_t r = 0; r < 16; r += 8)'):]
for kind,src in [('old',sha(base)),('single',single(sha(base),sha(current)))]:
 for tgt in ['avx2,bmi2','avx2,bmi2,bmi','avx2,bmi2,bmi,avx512vl,avx512f']:
    if 'avx512' in tgt and 'avx512vl' not in Path('/proc/cpuinfo').read_text(): continue
    for rnd in ['default','early','earlyCh','maj2','add','delayed','delayedCh','unroll']:
        w=src.replace('avx2,bmi2',tgt)
        if rnd!='default':
            w=w.replace('((ra) & (rb)) ^ ((ra) & (rc)) ^ ((rb) & (rc))','((rb) & (rc)) ^ ((ra) & ((rb) ^ (rc)))')
            w=w.replace('(rh) + s1_ + ch_ + (wki)','((rh) + (wki)) + ch_ + s1_')
        if 'Ch' in rnd: w=w.replace('((re) & (rf)) ^ ((~(re)) & (rg))','(rg) ^ ((re) & ((rf) ^ (rg)))')
        if rnd=='maj2':w=w.replace('((rb) & (rc)) ^ ((ra) & ((rb) ^ (rc)))','((rb) & (rc)) | ((ra) & ((rb) | (rc)))')
        if rnd=='add':w=w.replace('((rh) + (wki)) + ch_ + s1_','((rh) + (wki)) + (ch_ + s1_)')
        if 'delayed' in rnd:w=w.replace('((rh) + (wki)) + ch_ + s1_', '((rh) + (wki)) + ch_ + s1_').replace('(rd) += t1_;','(rd) += (rh) + (wki); asm("" : "+r"(rd)); (rd) += ch_ + s1_;')
        if rnd=='unroll':w=w.replace('        for (std::size_t r = 0; r < 64;', '        #pragma clang loop unroll(full)\n        for (std::size_t r = 0; r < 64;').replace('        for (unsigned r = 16;', '        #pragma clang loop unroll(full)\n        for (unsigned r = 16;')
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
