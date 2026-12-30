#include <sys/mman.h>
#include <unistd.h>
import std;
import fsus.types;

static_assert(fsus::is_lower_hex("0123456789abcdef0123456789abcdef", 32));
static_assert(!fsus::is_lower_hex("ABCDEF0123456789ABCDEF0123456789", 32));
static_assert(fsus::is_base64url_chars("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_"));
static_assert(!fsus::is_base64url_chars("abc012_+ABCxyz"));

template<bool B> [[gnu::noinline]] bool validate(std::string_view s) noexcept {
    if constexpr (B) return fsus::is_base64url_chars(s);
    else return fsus::is_lower_hex(s,s.size());
}
bool check() {
    constexpr std::string_view hex="0123456789abcdef", url="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    for (std::size_t len : {0,1,15,16,17,31,32,33,43,64,96,127,128,257}) {
        std::string s(len,'a');
        if (!validate<false>(s) || !validate<true>(s) || fsus::is_lower_hex(s,len+1)) return false;
        for(std::size_t pos=0;pos<len;++pos) for(unsigned c=0;c<256;++c) {
            s[pos]=static_cast<char>(c);
            if(validate<false>(s)!=(hex.find(s[pos])!=std::string_view::npos) ||
               validate<true>(s)!=(url.find(s[pos])!=std::string_view::npos)) return false;
            s[pos]='a';
        }
    }
    std::size_t page=::sysconf(_SC_PAGESIZE);
    auto* p=static_cast<char*>(::mmap(nullptr,3*page,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
    if(p==MAP_FAILED || ::mprotect(p+page,page,PROT_READ|PROT_WRITE)!=0) return false;
    for(std::size_t size=0;size<=257;++size) for(bool end:{false,true}) {
        auto* ptr=p+page+(end?page-size:0);
        std::fill_n(ptr,size,'a');
        std::string_view s(ptr,size);
        if(!validate<false>(s)||!validate<true>(s)) return false;
        if(size){ptr[size-1]='='; if(validate<false>(s)||validate<true>(s))return false;}
    }
    ::munmap(p,3*page);
    return true;
}
template<bool B> void benchmark(std::size_t n,int invalid) {
    const std::string_view alphabet=B?"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_":"0123456789abcdef";
    std::mt19937 rng(7259);
    std::vector<std::string> rows(1024,std::string(n,'a'));
    for(auto& s:rows) {for(char& c:s)c=alphabet[rng()%alphabet.size()]; if(invalid==1)s.front()='!'; else if(invalid==2)s.back()='!';}
    std::uint64_t total=0;
    for(auto& s:rows)total+=validate<B>(s);
    auto t=std::chrono::steady_clock::now();
    constexpr int loops=600;
    for(int i=0;i<loops;++i) for(auto& s:rows) total+=validate<B>(s);
    double dt=std::chrono::duration<double,std::nano>(std::chrono::steady_clock::now()-t).count()/(loops*rows.size());
    if(total!=(invalid?0:static_cast<std::uint64_t>(loops+1)*rows.size())) std::abort();
    std::cout<<(B?"base64url":"hex")<<"\t"<<n<<"\t"<<invalid<<"\t"<<dt<<"\n";
}
int main(int argc,char** argv) {
    if(argc!=2) return 2;
    const std::string_view arg(argv[1]);
    if(arg=="--bench") {
        for(int n:{8,16,24,43,64,96}) for(int invalid:{0,1,2}) {
            benchmark<false>(n,invalid); benchmark<true>(n,invalid);
        }
        return 0;
    }
    const bool avx2=__builtin_cpu_supports("avx2");
    std::cout<<"AVX2 runtime feature: "<<avx2<<"\n";
    if(arg=="--require-no-avx2" && avx2) return 1;
    if(!check()) return 1;
    std::cout<<"Named module exact correctness: PASS\n";
    return 0;
}
