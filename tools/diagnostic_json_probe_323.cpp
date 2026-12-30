import std;
import fsus.json;
using namespace fsus;
static std::string sample(std::string_view mode) {
    if(mode=="one")return R"({"operation":"update","slug":"entry","id":42,"active":true,"title":"Hello world"})";
    std::string out="{\"items\":[";
    for(int i=0;i<40;++i) {
        if(i)out+=',';
        std::string title=std::format("Zero-Dependency C++23 Engine Note {}",i);
        if(mode=="unicode")title="中文文章🌞 "+title+"中文段落";
        if(mode=="escape")title=std::string(16,'a')+"\\\"\\\\\\n"+title;
        if(mode=="long")title=std::string(4096,'b')+title;
        out+=std::format("{{\"id\":{},\"slug\":\"perf-article-{}\",\"title\":\"{}\",\"views\":{},\"score\":98.75}}",i,i,title,1000+i*7);
    } return out+"]}";
}
int main(int argc,char**argv){if(argc<4)return 1; std::string_view mode=argv[1], phase=argv[2]; double duration=std::stod(argv[3]);auto raw=sample(mode);auto reference=json::parse(raw);if(!reference)return 2; auto canonical=json::stringify(*reference); auto rt=json::parse(canonical);if(!rt||json::stringify(*rt)!=canonical)return 3; std::uint64_t sum=0, ops=0;using Clock=std::chrono::steady_clock;auto warm=Clock::now();while(Clock::now()-warm<std::chrono::milliseconds(100)){auto p=json::parse(raw);if(!p)return 4;sum+=json::stringify(*p).size();}const int batch=mode=="one"?64:(mode=="long"?1:8);std::vector<double> lat;lat.reserve(1000000);auto start=Clock::now();auto cpu=std::clock();do {auto t=Clock::now();for(int i=0;i<batch;++i){if(phase=="parse"){auto p=json::parse(raw);if(!p)return 5;sum+=p->as_object().size();}else if(phase=="stringify"){auto out=json::stringify(*reference);sum+=out.size();}else{auto p=json::parse(raw);if(!p)return 6;sum+=json::stringify(*p).size();}++ops;}if(lat.size()<1000000)lat.push_back(std::chrono::duration<double,std::nano>(Clock::now()-t).count()/batch);}while(std::chrono::duration<double>(Clock::now()-start).count()<duration);auto cpu_ns=(std::clock()-cpu)*1e3/ops;std::sort(lat.begin(),lat.end());auto pct=[&](double f){return lat[std::min(lat.size()-1,static_cast<std::size_t>(f*lat.size()))];};std::println("{} {} bytes={} ops={} cpu_ns/op={:.2f} p50={:.2f} p95={:.2f} p99={:.2f} p999={:.2f} max={:.2f} batch={} hash={} sum={}",mode,phase,raw.size(),ops,cpu_ns,pct(.5),pct(.95),pct(.99),pct(.999),lat.back(),batch,std::hash<std::string>{}(canonical),sum);}
