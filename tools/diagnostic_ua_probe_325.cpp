#include <time.h>
#include <sys/mman.h>
#include <unistd.h>

import std;
import fsus.server.context;

using fsus::server::classify_user_agent;
using fsus::server::TrafficClientInfo;

static unsigned code(TrafficClientInfo value) {
    return unsigned(value.device) * 100u + unsigned(value.browser) * 2u + value.is_bot;
}

int main(int argc, char** argv) {
    const std::string_view mode = argc > 1 ? argv[1] : "mixed";
    const int seconds = argc > 2 ? std::atoi(argv[2]) : 5;
    constexpr std::array<std::string_view, 8> sample = {
        "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 Chrome/131.0.0.0 Safari/537.36",
        "Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X) AppleWebKit/605.1.15 Version/18.0 Mobile/15E148 Safari/604.1",
        "Mozilla/5.0 (Linux; Android 14; Pixel 8) AppleWebKit/537.36 Chrome/131.0.0.0 Mobile Safari/537.36",
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/131.0.0.0 Safari/537.36 Edg/131.0.0.0",
        "Mozilla/5.0 (X11; Linux x86_64; rv:126.0) Gecko/20100101 Firefox/126.0",
        "Mozilla/5.0 (compatible; Googlebot/2.1; +http://www.google.com/bot.html)",
        "NetNewsWire (RSS Reader; https://netnewswire.com/)", "curl/8.8.0"};
    if (mode == "parity") {
        const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
        auto* map = static_cast<char*>(::mmap(nullptr, 3 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (map == MAP_FAILED || ::mprotect(map + page, page, PROT_READ | PROT_WRITE) != 0) return 2;
        std::uint64_t digest = 14695981039346656037ULL, cases = 0;
        auto check = [&](std::string_view input) {
            for (int hit = 0; hit < 2; ++hit) {
                digest = (digest ^ code(classify_user_agent(input))) * 1099511628211ULL;
                ++cases;
            }
        };
        check({});
        for (const std::size_t n : {0u,1u,2u,3u,4u,7u,8u,15u,16u,17u,31u,32u,33u,63u,64u,65u,
                                    127u,128u,129u,255u,256u,257u,511u,512u,513u,1024u}) {
            for (int right = 0; right < 2; ++right) {
                char* ptr = right ? map + 2*page - n : map + page;
                std::fill_n(ptr, n, '!');
                check({ptr,n});
                for (std::size_t pos = 0; pos + 3 <= n; ++pos) {
                    std::memcpy(ptr + pos, "bot", 3); check({ptr,n});
                    for (unsigned k=0;k<3;++k) {
                        const char saved=ptr[pos+k]; ptr[pos+k]='!'; check({ptr,n}); ptr[pos+k]=saved;
                    }
                    std::memcpy(ptr + pos, "!!!", 3); check({ptr,n});
                }
                for(unsigned byte=0;byte<256 && n>0;++byte) {
                    ptr[(byte*17u)%n] = static_cast<char>(byte); check({ptr,n});
                }
            }
        }
        std::mt19937 rng(39465);
        for(int i=0;i<16000;++i) {
            std::string ua;
            for(unsigned k=0,m=rng()%10;k<m;++k) {
                if(rng()%2) ua+=sample[rng()%sample.size()];
                else for(unsigned l=0,t=rng()%64;l<t;++l) ua.push_back(static_cast<char>(rng()%256));
            }
            check(ua);
        }
        ::munmap(map,3*page);
        std::cout<<"parity cases="<<cases<<" hash="<<digest<<"\n";
        return 0;
    }
    std::vector<std::string> inputs;
    for(int i=0;i<512;++i) {
        std::string s(sample[i%8]);
        if(mode=="hot") s=sample[0];
        else if(mode=="long") for(int j=0;j<8;++j) s+=sample[(i+j)%8];
        else if(mode=="vary") s+=" ("+std::to_string(i)+")";
        else if(mode=="random") {std::mt19937 r(i); s.resize(256); for(auto &c:s)c=char(r()%256);}
        else if(mode!="mixed") return 2;
        inputs.push_back(std::move(s));
    }
    std::uint64_t digest=0, expected=0;
    for(const auto &s:inputs){const auto v=code(classify_user_agent(s));digest=digest*131+v;expected+=v;}
    std::uint64_t n=0,h=0, batches=0;
    std::vector<double> times;
    times.reserve(65536);
    const auto start=std::chrono::steady_clock::now(), end=start+std::chrono::seconds(seconds);
    const auto c0=std::clock();
    const unsigned stride = mode == "hot" ? 32 : 4;
    do {
        const auto t0=std::chrono::steady_clock::now();
        for (const auto& s:inputs) { h+=code(classify_user_agent(s)); }
        const auto t1=std::chrono::steady_clock::now();
        if (batches%stride==0 && times.size()<65536)
            times.push_back(std::chrono::duration<double,std::nano>(t1-t0).count()/inputs.size());
        ++batches; n+=inputs.size();
    } while (std::chrono::steady_clock::now()<end);
    const double cpu=double(std::clock()-c0)/CLOCKS_PER_SEC*1e9/n;
    if(h!=expected*batches || times.empty()) return 3;
    std::sort(times.begin(),times.end());
    const auto pct=[&](double q){return times[std::min(times.size()-1, std::size_t(std::ceil(times.size()*q))-1)];};
    std::cout<<mode<<" cpu_ns/op="<<cpu<<" p50="<<pct(.50)<<" p95="<<pct(.95)<<" p99="<<pct(.99)
             <<" p999="<<pct(.999)<<" max="<<times.back()<<" n="<<n<<" samples="<<times.size()
             <<" batch=512 hash="<<digest<<"\n";
}
