#include <time.h>
#include <sys/mman.h>
#include <unistd.h>
import std;
import fsus.http2.hpack;
import fsus.http3.qpack;
using fsus::http2::hpack::huffman_encode_into;
using fsus::http2::hpack::huffman_encoded_len;
#define encode huffman_encode_into
#define encoded_len huffman_encoded_len
int literal_main(int argc,char**argv){
 std::string_view mode=argc>1?argv[1]:"mixed"; int secs=argc>2?std::atoi(argv[2]):1;
 std::vector<std::string> inputs;
 constexpr std::array<std::string_view,9> headers={"www.example.com","application/json; charset=utf-8","public, max-age=31536000, immutable","x-fsus-search-index-generation","attachment; filename=\"article-archive.zip\"","camera=(), microphone=(), geolocation=()","Sun, 27 Dec 2026 11:14:31 GMT","default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; object-src 'none'; frame-ancestors 'none'; base-uri 'none'","123456789abcdef0"};
 std::mt19937 rng(735);
 if(mode=="guard"){
  const auto page=static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  auto* map=static_cast<std::uint8_t*>(::mmap(nullptr,3*page,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
  if(map==MAP_FAILED||::mprotect(map+page,page,PROT_READ|PROT_WRITE)!=0)return 2;
  std::uint64_t hash=14695981039346656037ULL; unsigned cases=0;
  for(unsigned n=0;n<=1024;++n)for(unsigned j=0;j<8;++j){
    std::string s(n,'a');for(char&c:s)c=j==0?'\n':j==1?'0':char(rng()%256);
    const auto len=encoded_len(s); if(len>page)return 2;
    for(unsigned right=0;right<2;++right){auto* ptr=right?map+2*page-len:map+page;encode(s,ptr);
      std::string decoded;
      if(fsus::http2::hpack::huffman_decode({ptr,len},decoded,n)!=fsus::http2::hpack::DecodeStatus::Ok||decoded!=s)return 4;
      for(std::size_t k=0;k<len;++k)hash=(hash^ptr[k])*1099511628211ULL;++cases;}
  }
  ::munmap(map,3*page);std::cout<<cases<<" "<<hash<<"\n";return 0;
 }
 if(mode=="parity"){
  std::uint64_t hash=14695981039346656037ULL; unsigned cases=0;
  for(unsigned n=0;n<=1024;++n)for(unsigned j=0;j<16;++j){std::string s(n,'x');for(char&c:s)c=char(rng()%256);auto len=encoded_len(s);std::vector<std::uint8_t> out(len+16,0xa5);encode(s,out.data()+8);for(unsigned k=0;k<8;++k)if(out[k]!=0xa5||out[len+8+k]!=0xa5)return 3;std::string decoded; if(fsus::http2::hpack::huffman_decode({out.data()+8,len},decoded,n)!=fsus::http2::hpack::DecodeStatus::Ok||decoded!=s)return 4; for(std::size_t k=0;k<len;++k)hash=(hash^out[k+8])*1099511628211ULL;++cases;}
  std::cout<<cases<<" "<<hash<<"\n";return 0;
 }
 for(unsigned j=0;j<512;++j){std::string s(headers[j%headers.size()]);if(mode=="long"){while(s.size()<1024)s+=headers[(j+3)%headers.size()];}else if(mode=="short")s.resize(8+(j%8));else if(mode=="binary"){s.resize(128);for(auto&c:s)c=char(rng()%256);} inputs.push_back(s);}
 std::vector<std::vector<std::uint8_t>> outputs;std::uint64_t fingerprint=0;
 for(auto&s:inputs){std::vector<std::uint8_t> out(encoded_len(s));encode(s,out.data());for(auto c:out)fingerprint=fingerprint*131+c;outputs.push_back(std::move(out));}
 auto start=std::chrono::steady_clock::now(),end=start+std::chrono::seconds(secs);auto c0=std::clock();std::uint64_t n=0,sum=0,batches=0; std::vector<double> times;times.reserve(65536);
 do{const auto t0=std::chrono::steady_clock::now();for(unsigned j=0;j<inputs.size();++j){encode(inputs[j],outputs[j].data());sum+=outputs[j][j%outputs[j].size()];}const auto t1=std::chrono::steady_clock::now();if((batches++%8)==0&&times.size()<65536)times.push_back(std::chrono::duration<double,std::nano>(t1-t0).count()/inputs.size());n+=inputs.size();}while(std::chrono::steady_clock::now()<end);
 const auto cpu=double(std::clock()-c0)*1e9/CLOCKS_PER_SEC/n;
 std::sort(times.begin(),times.end()); auto pct=[&](double q){return times[std::min(times.size()-1, std::size_t(std::ceil(times.size()*q))-1)];};
 std::cout<<mode<<" cpu_ns/op="<<cpu<<" p50="<<pct(.5)<<" p95="<<pct(.95)<<" p99="<<pct(.99)<<" p999="<<pct(.999)<<" max="<<times.back()<<" batch=512 n="<<n<<" hash="<<fingerprint<<" sum="<<sum<<"\n";
 return 0;
}

#undef encode
#undef encoded_len
template<class Encoder>
int run(std::string_view mode, int secs) {
    std::vector<std::uint8_t> block;
    Encoder enc(block);
    std::array<std::string,128> csp, location, custom;
    for(unsigned i=0;i<csp.size();++i){
        csp[i]="default-src 'self'; img-src 'self' data:; script-src 'self'; style-src 'self'; object-src 'none'; frame-ancestors 'none'; report-uri /api/report/"+std::to_string(i);
        location[i]="/article/"+std::to_string(1+i)+"/?query=representation-of-a-long-custom-location-and-escaped-parameter";
        custom[i]="public, max-age="+std::to_string(300+i)+", immutable";
    }
    auto one=[&](unsigned i) {
        if(!enc.begin(200)||!enc.append_content_type("application/octet-stream")||!enc.append_content_length(1234)||
           !enc.append_trace_id("0123456789abcdef0123456789abcdef"))return false;
        if(mode=="dynamic") {
            if(!enc.append("X-Custom-Huffman-Header",custom[i])||
               !enc.append("location",location[i])||
               !enc.append("content-security-policy",csp[i]))return false;
        } else {
            if(!enc.append_static_security_headers())return false;
        }
        return enc.append("set-cookie","synthetic-cookie-value; Secure; HttpOnly",true);
    };
    std::uint64_t hash=0, checksum=0;
    for(unsigned i=0;i<csp.size();++i){if(!one(i))return 3;for(auto b:block)hash=hash*131+b; checksum+=block[i%block.size()];}
    const auto start=std::chrono::steady_clock::now(), end=start+std::chrono::seconds(secs); const auto c0=std::clock();
    std::uint64_t n=0,sum=0,batches=0; std::vector<double> times; times.reserve(65536);
    do{const auto t0=std::chrono::steady_clock::now();for(unsigned i=0;i<csp.size();++i){if(!one(i))return 3;sum+=block[i%block.size()];}const auto t1=std::chrono::steady_clock::now();if((batches++%8)==0 && times.size()<65536)times.push_back(std::chrono::duration<double,std::nano>(t1-t0).count()/csp.size());n+=csp.size();}while(std::chrono::steady_clock::now()<end);
    if(sum!=(n/csp.size())*checksum)return 3;
    const auto cpu=double(std::clock()-c0)*1e9/CLOCKS_PER_SEC/n;
    std::sort(times.begin(),times.end()); auto pct=[&](double q){return times[std::min(times.size()-1, std::size_t(std::ceil(times.size()*q))-1)];};
    std::cout<<mode<<" cpu_ns/op="<<cpu<<" p50="<<pct(.5)<<" p95="<<pct(.95)<<" p99="<<pct(.99)<<" p999="<<pct(.999)<<" max="<<times.back()<<" batch=128 n="<<n<<" hash="<<hash<<"\n";return 0;
}
int response_main(int argc,char**argv){if(argc!=4)return 2;std::string_view m=argv[1],mode=argv[2];int secs=std::atoi(argv[3]); if(m=="h2")return run<fsus::http2::hpack::ResponseEncoder>(mode,secs);if(m=="h3")return run<fsus::http3::qpack::ResponseEncoder>(mode,secs);return 2;}

int main(int argc,char**argv){
 if(argc>1&&std::string_view(argv[1])=="response")return response_main(argc-1,argv+1);
 return literal_main(argc,argv);
}
