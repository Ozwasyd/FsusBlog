#include <time.h>
import std;
import fsus.image;
import fsus.zip;
import fsus.crypto;
using namespace fsus;
image::RgbaBitmap fixture(int w, int h, bool alpha, bool random) {
    image::RgbaBitmap bmp{w, h, std::vector<std::uint8_t>(static_cast<std::size_t>(w) * h * 4)};
    std::uint32_t state = 0x12345678u;
    for (std::size_t i=0; i<bmp.pixels.size(); ++i) {
        state ^= state << 13; state ^= state >> 17; state ^= state << 5;
        bmp.pixels[i] = (i%4==3 && !alpha) ? 255 : static_cast<std::uint8_t>(random ? state : (i*17+i/13));
    }
    if (alpha) bmp.pixels[3]=23;
    return bmp;
}
int main(int argc, char** argv) {
    if (argc==2 && std::string_view(argv[1])=="verify") {
        crypto::Sha384 hash;
        for (bool alpha : {false,true}) for (bool random : {false,true}) for (int n=1; n<=96; ++n) {
            auto bmp=fixture(n,1,alpha,random);
            auto enc=image::encode_lossless_webp(bmp);
            auto d=image::decode_static_webp(enc);
            if (!d || d->pixels!=bmp.pixels) return 2;
            auto norm=image::normalize_media_image("candidate.webp",image::MediaFormat::Webp,enc);
            if (norm.bytes!=enc || norm.content_hash!=crypto::Sha384::hash(enc)) return 3;
            hash.update(enc); hash.update(norm.request_hash); hash.update(norm.content_hash);
        }
        for (auto b:hash.finalize()) std::cout<<std::format("{:02x}",b);
        std::cout<<'\n';
        return 0;
    }
    const bool alpha = std::stoi(argv[1])==1, norm = std::stoi(argv[2])==1;
    const int side = std::stoi(argv[3]);
    const auto bmp = fixture(side,side,alpha,true);
    const auto encoded = image::encode_lossless_webp(bmp);
    const int repeats = std::max(4,(norm?6000000:100000000)/(side*side));
    std::uint64_t sum=0;
    auto one = [&](int i) {
        if (norm) {
            auto result=image::normalize_media_image("candidate.webp",image::MediaFormat::Webp,encoded);
            sum+=result.bytes[(i*13)%result.bytes.size()];
        } else {
            auto result=image::encode_lossless_webp(bmp);
            sum+=result[(i*13)%result.size()];
        }
    };
    for (int i=0;i<4;++i) one(i);
    timespec start{},end{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID,&start);
    for(int i=0;i<repeats;++i) one(i);
    clock_gettime(CLOCK_THREAD_CPUTIME_ID,&end);
    const double ns=(end.tv_sec-start.tv_sec)*1e9+(end.tv_nsec-start.tv_nsec);
    std::cout<<std::format("{:.6f} {} {}\n",ns/(repeats*double(side*side)),repeats,sum);
}
