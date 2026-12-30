import std;
import fsus.types;
import fsus.http;
import fsus.sys;

using namespace fsus;

std::string request_for(int mode, int v) {
    if (mode == 4) v = 0;
    std::string cookie;
    if (mode == 1) cookie = "Cookie: sid=stable\r\n";
    if (mode == 2) cookie = v ? "cOoKiE: sid=two\r\n" : "Cookie: sid=one\r\n";
    if (mode == 3) cookie = v
        ? "Cookie: sid=second; other=x\r\nX-Interleaved: value\r\ncookie: sid=first\r\n"
        : "Cookie: sid=first\r\nX-Interleaved: value\r\nCookie: sid=second; other=x\r\n";
    if (mode == 4) cookie = "Cookie: sid=repeat\r\n";
    return std::format(
        "GET /probe?mode={}&v={} HTTP/1.1\r\nHost: localhost\r\n"
        "User-Agent: Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/147.0.0.0 Safari/537.36\r\n"
        "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8\r\n"
        "Accept-Encoding: gzip, deflate, br\r\nAccept-Language: en-US,en;q=0.9\r\n"
        "Sec-Fetch-Site: same-origin\r\nReferer: http://localhost/index\r\n"
        "{}Sec-Fetch-Mode: navigate\r\nSec-Fetch-Dest: document\r\nConnection: keep-alive\r\n\r\n",
        mode,v,cookie);
}

void run(int mode, int depth, int seconds) {
    http::Router r;
    r.add(http::Method::Get,"/probe", [](const http::Request& req) {
        const auto m = req.query_bounded("mode", 2).value_or("-");
        const bool v = req.query_bounded("v", 1) == "1";
        const auto sid = req.cookie("sid").value_or("-");
        const auto other = req.cookie("other").value_or("-");
        const auto count = req.header_count("Cookie");
        const auto first = req.header("Cookie").value_or("-");
        bool ok = req.on_reactor_thread;
        if (m == "0") ok &= count == 0 && sid == "-" && other == "-" && first == "-";
        else if (m == "1") ok &= count == 1 && sid == "stable" && other == "-" && first == "sid=stable";
        else if (m == "2") ok &= count == 1 && sid == (v?"two":"one") && other == "-" && first == (v?"sid=two":"sid=one");
        else if (m == "3") ok &= count == 2 && sid == (v?"second":"first") && other == "x" && first == (v?"sid=second; other=x":"sid=first");
        else if (m == "4") ok &= count == 1 && sid == "repeat" && other == "-" && first == "sid=repeat";
        else ok = false;
        return http::Response::text(ok ? "ok" : "bad",ok ? 200 : 400);
    }, {.rate_policy=http::RatePolicy::Query,.nonblocking_fast_path=true,.noexcept_fast_path=true});
    http::RequestPipelineConfig cfg; cfg.query_rate_per_sec=1000000;
    http::HttpServer server(r,std::move(cfg));server.bind_and_start("127.0.0.1",0,1);
    auto tcp=sys::BlockingSocket::connect_tcp("127.0.0.1",server.bound_port(),5000);
    // Precompute 10 request variants for each fixed or mixed mode. Exclude all
    // request formatting from the measurement and keep the request shape equal.
    std::array<std::string,10> variants;
    for (int k=0;k<10;++k) {
        for (int j=0;j<depth;++j) {
            const int ordinal=k*depth+j;
            variants[k] += request_for(mode==5 ? ordinal%5 : mode, ordinal&1);
        }
    }
    std::vector<std::uint8_t> incoming; incoming.reserve(64*1024);
    std::array<std::uint8_t,64*1024> scratch;
    std::uint64_t total=0, batches=0;
    auto step=[&] {
        const auto& wire=variants[batches%variants.size()];
        tcp.write_all(as_bytes(wire));
        incoming.clear(); std::size_t pos=0;
        for(int j=0;j<depth;++j) {
            for(;;) {
                if(pos<incoming.size()) {
                    std::string_view rem(reinterpret_cast<const char*>(incoming.data()+pos),incoming.size()-pos);
                    const auto end=rem.find("\r\n\r\n");
                    if(end!=rem.npos && rem.size()>=end+6) {
                        const auto hdr=rem.substr(0,end+2);
                        if(!hdr.starts_with("HTTP/1.1 200 ") || hdr.find("\r\nContent-Length: 2\r\n")==hdr.npos || rem.substr(end+4,2)!="ok")
                            throw std::runtime_error("response mismatch: "+std::string(rem.substr(0,std::min<std::size_t>(rem.size(),128))));
                        pos+=end+6; ++total; break;
                    }
                }
                const auto n=tcp.read_some(scratch);
                if(!n)throw std::runtime_error("response closed");
                incoming.insert(incoming.end(),scratch.begin(),scratch.begin()+n);
                if(incoming.size()>256*1024)throw std::runtime_error("response limit");
            }
        }
        if(pos!=incoming.size())throw std::runtime_error("extra response bytes");
        ++batches;
    };
    for(int i=0;i<100;++i)step();
    total=0; batches=0;
    const auto start=monotonic_ns(); std::vector<std::int64_t> samples; samples.reserve(500000);
    while(monotonic_ns()-start<static_cast<std::int64_t>(seconds)*1'000'000'000LL) {
        const auto before=monotonic_ns(); step();
        if(!(batches%8) && samples.size()<500000) samples.push_back(monotonic_ns()-before);
    }
    const auto elapsed=monotonic_ns()-start; std::ranges::sort(samples);
    auto q=[&](std::size_t n,std::size_t d) {return samples[std::min(samples.size()-1,samples.size()*n/d)]/1e3;};
    std::cout << "h1 mode=" << mode << " depth=" << depth << " seconds=" << seconds << " count=" << total
              << " req_per_s=" << double(total)*1e9/elapsed << " batch_us_p50=" << q(50,100)
              << " p95=" << q(95,100) << " p99=" << q(99,100) << " p999=" << q(999,1000)
              << " max_sample=" << samples.back()/1e3 << " samples=" << samples.size() << std::endl;
    tcp.close(); server.stop();
}

int main(int argc,char**argv) {
    if(argc!=4) return 2;
    run(std::stoi(argv[1]),std::stoi(argv[2]),std::stoi(argv[3]));
}
