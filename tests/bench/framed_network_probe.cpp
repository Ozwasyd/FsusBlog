import std;
import fsus.types;
import fsus.http;
import fsus.http2.hpack;
import fsus.http2.frames;
import fsus.sys;

using namespace fsus;
using Header = http2::hpack::Header;

const std::vector<Header> extras = {
    {"host","localhost"},{"user-agent","Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/147.0.0.0 Safari/537.36"},
    {"accept","text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"},{"accept-encoding","gzip, deflate, br"},
    {"accept-language","en-US,en;q=0.9"},{"sec-fetch-site","same-origin"},{"origin","http://localhost"},
    {"referer","http://localhost/index"},{"cookie","a=one"},{"cache-control","max-age=0"},
    {"sec-fetch-mode","navigate"},{"cookie","b=two"},{"sec-fetch-dest","document"},{"if-none-match","etag"},
    {"x-test","x"},{"sec-ch-ua","Chromium"},{"sec-ch-ua-mobile","?0"},{"sec-ch-ua-platform","Linux"}
};

std::vector<Header> make_fields(int n, bool secure = false) {
    std::vector<Header> f{{":method","GET"},{":scheme",secure?"https":"http"},{":authority","localhost"},{":path","/probe?name=secret"}};
    if (n == 0) return f;
    if (n == 1) f.push_back({"cookie","a=one"});
    else for (const auto& x : extras) f.push_back(x);
    if (n == 3) for (int i = 0; i < 40; ++i) f.push_back({"x-extra",std::to_string(i)});
    return f;
}

void prep() {
    for (bool secure : {false, true}) for (int n : {0, 1, 2, 3}) {
        for (bool changing : {false, true}) {
            auto original = make_fields(n, secure); auto fields = original;
            http::Request r; std::optional<std::size_t> len;
            constexpr int N = 250'000; std::uint64_t ok = 0;
            const auto start = monotonic_ns();
            for (int i = 0; i < N; ++i) {
                if (changing) original[3].value = (i & 1) ? "/probe?name=secret" : "/other?name=secret";
                for (std::size_t j = 0; j < fields.size(); ++j) {
                    fields[j].name = original[j].name; fields[j].value = original[j].value;
                }
                const auto status = secure ? http::prepare_h3_request(fields,true,r,len) : http::prepare_h2c_request(fields,true,r,len);
                if(status != http::H2RequestStatus::Ok || r.host != "localhost" ||
                   r.path != (changing && !(i & 1) ? "/other" : "/probe") ||
                   r.query_bounded("name",16) != "secret") throw std::runtime_error("request");
                if(n >= 2 && (r.header_count("Cookie") != 1 || r.header("Cookie") != "a=one; b=two" ||
                   r.cookie("b") != "two" || r.header_count("Sec-Fetch-Site") != 1)) throw std::runtime_error("fields");
                ok += r.headers.size() + r.path.size();
            }
            std::cout << "prep " << secure << " " << n << " " << changing << " ns=" << double(monotonic_ns()-start)/N << " checksum=" << ok << std::endl;
        }
    }
}

void network(int depth, int seconds) {
    http::Router r;
    r.add(http::Method::Get,"/probe", [](const http::Request& req) {
        if(req.header("Cookie") != "a=one; b=two" || req.cookie("b") != "two" ||
           req.query_bounded("name",16) != "secret" || req.header("User-Agent") != extras[1].value)
            return http::Response::text("bad",400);
        return http::Response::text("",204);
    }, {.rate_policy=http::RatePolicy::Query,.nonblocking_fast_path=true,.noexcept_fast_path=true});
    http::RequestPipelineConfig cfg; cfg.enable_http2 = true; cfg.query_rate_per_sec = 1000000;
    http::HttpServer server(r,std::move(cfg)); server.bind_and_start("127.0.0.1",0,1);
    auto tcp = sys::BlockingSocket::connect_tcp("127.0.0.1",server.bound_port(),5000);
    auto fields = make_fields(2);
    std::vector<std::uint8_t> block;
    auto literal = [&](std::string_view s) {
        if (s.size() >= 127) throw std::runtime_error("long");
        block.push_back(static_cast<std::uint8_t>(s.size())); block.insert(block.end(),s.begin(),s.end());
    };
    for (const auto& h : fields) { block.push_back(0); literal(h.name); literal(h.value); }
    std::vector<std::uint8_t> pre(http2::ClientPreface.begin(),http2::ClientPreface.end());
    pre.insert(pre.end(),{0,0,0,4,0,0,0,0,0}); tcp.write_all(pre);
    std::uint32_t stream=1; http2::hpack::Decoder dec; std::vector<Header> response;
    const auto packet_size = 9 + block.size();
    std::vector<std::uint8_t> packets(packet_size * static_cast<std::size_t>(depth));
    for (int i=0; i<depth; ++i) std::copy(block.begin(),block.end(),packets.begin()+packet_size*i+9);
    std::array<std::uint8_t,9> ack{0,0,0,4,1,0,0,0,0}, header;
    auto step = [&] {
        for (int i=0;i<depth;++i) {
            if(!http2::write_frame_header(std::span<std::uint8_t,9>(packets.data()+packet_size*i,9),block.size(),1,5,stream+2*i))
                throw std::runtime_error("encode");
        }
        tcp.write_all(packets);
        std::uint64_t seen=0;
        while (seen != ((1ULL << depth)-1)) {
            tcp.read_exact(header);
            const std::uint32_t n=(std::uint32_t(header[0])<<16)|(std::uint32_t(header[1])<<8)|header[2];
            const std::uint32_t id=(std::uint32_t(header[5])<<24)|(std::uint32_t(header[6])<<16)|(std::uint32_t(header[7])<<8)|header[8];
            std::vector<std::uint8_t> payload(n); if(n) tcp.read_exact(payload);
            if (header[3]==4 && !(header[4]&1)) {tcp.write_all(ack); continue;}
            if (header[3]==7 || header[3]==3) throw std::runtime_error("goaway/reset");
            if (header[3]!=1) continue;
            if (dec.decode(payload,response)!=http2::hpack::DecodeStatus::Ok || response.empty() ||
                response[0].name!=":status" || response[0].value!="204" || !(header[4]&1) || !(header[4]&4))
                throw std::runtime_error("response");
            if(id<stream || (id-stream)%2 || (id-stream)/2>=static_cast<unsigned>(depth) || (seen&(1ULL<<((id-stream)/2))))
                throw std::runtime_error("unexpected stream");
            seen |= 1ULL << ((id-stream)/2);
        }
        stream += 2*depth;
    };
    for (int i=0;i<100;++i) step();
    const auto start=monotonic_ns(); std::uint64_t count=0; std::vector<std::int64_t> samples; samples.reserve(100000);
    while(monotonic_ns()-start<static_cast<std::int64_t>(seconds)*1'000'000'000LL) {
        const auto before=monotonic_ns(); step(); if(!(count%64) && samples.size()<100000) samples.push_back(monotonic_ns()-before); ++count;
    }
    const auto elapsed=monotonic_ns()-start; std::ranges::sort(samples);
    auto q=[&](std::size_t n,std::size_t d) {return samples[std::min(samples.size()-1,samples.size()*n/d)]/1e3;};
    std::cout << "loopback depth=" << depth << " count=" << count*depth << " req_per_s=" << double(count*depth)*1e9/elapsed
              << " batch_us_p50=" << q(50,100) << " p95=" << q(95,100) << " p99=" << q(99,100) << " p999=" << q(999,1000)
              << " max_sample=" << samples.back()/1e3 << " samples=" << samples.size() << std::endl;
    tcp.close(); server.stop();
}

int main(int argc,char**argv) {
    if(argc==1 || std::string_view(argv[1])=="prep") prep();
    else network(std::stoi(argv[1]), std::stoi(argv[2]));
}
