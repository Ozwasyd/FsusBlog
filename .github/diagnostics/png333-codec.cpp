#include <time.h>
import std;
import fsus.image;
import fsus.zip;
import fsus.crypto;
import fsus.types;
using namespace fsus;
extern "C" void fsus_alloc_start() __attribute__((weak));
extern "C" void fsus_alloc_stop(std::size_t*, std::size_t*) __attribute__((weak));
image::RgbaBitmap fixture(int w,int h,bool random) {
    image::RgbaBitmap bmp{w,h,std::vector<std::uint8_t>(static_cast<std::size_t>(w)*h*4)};
    std::uint32_t state=0x12345678u;
    for (std::size_t i=0;i<bmp.pixels.size();++i) {
        state^=state<<13;state^=state>>17;state^=state<<5;
        bmp.pixels[i]=random?static_cast<std::uint8_t>(state):static_cast<std::uint8_t>((i/4)%w+(i%4)*17);
    }
    return bmp;
}
std::vector<std::uint8_t> malicious() {
    auto out=image::encode_png(image::RgbaBitmap{1,1,{1,2,3,255}});
    write_u32_be(out.data()+16,8192);
    write_u32_be(out.data()+20,2048);
    write_u32_be(out.data()+29,zip::crc32(std::span<const std::uint8_t>(out.data()+12,17)));
    return out;
}
int main(int argc,char**argv) {
    const std::string_view mode=argv[1];
    if (mode=="verify") {
        crypto::Sha384 hash;
        for(bool random:{false,true}) for(auto [w,h]:std::initializer_list<std::pair<int,int>>{{1,1},{15,17},{128,128},{255,128},{255,129},{257,129},{1024,1024}}) {
            auto bmp=fixture(w,h,random);
            auto png=image::encode_png(bmp);
            auto dec=image::decode_png(png);
            if(!dec || dec->pixels!=bmp.pixels) return 2;
            auto norm=image::normalize_media_image("owned.png",image::MediaFormat::Png,png);
            if(norm.bytes!=png || norm.content_hash!=crypto::Sha384::hash(png)) return 3;
            hash.update(png);hash.update(dec->pixels);hash.update(norm.bytes);hash.update(norm.request_hash);hash.update(norm.content_hash);
            png.pop_back();
            if(image::decode_png(png))return 4;
        }
        if(image::decode_png(malicious()))return 5;
#ifdef FSUS_VERIFY_OWNED_ZLIB
        for(std::size_t n:{0uz,1uz,64uz,131071uz,131072uz,131073uz,524288uz}) {
            std::vector<std::uint8_t> sample(n);
            for(std::size_t i=0;i<n;++i)sample[i]=static_cast<std::uint8_t>(i*17+i/11);
            auto z=zip::zlib_compress(sample,1);
            auto o=zip::zlib_decompress_exact(z,n,n+16);
            if(!o || o->size()!=n || (n!=0 && !std::equal(sample.begin(),sample.end(),o->data())))return 6;
            const std::array<std::uint8_t,4> second{12,34,56,78};
            auto q=zip::zlib_decompress_exact(zip::zlib_compress(second),4,4);
            if(!q || q->size()!=4 || !std::equal(second.begin(),second.end(),q->data()) || (n!=0 && !std::equal(sample.begin(),sample.end(),o->data())))return 7;
            if(zip::zlib_decompress_exact(z,n+1,n+16))return 8;
            if(n!=0 && zip::zlib_decompress_exact(z,n-1,n-1))return 9;
            auto corrupt=z;corrupt.back()^=1;
            if(zip::zlib_decompress_exact(corrupt,n,n+16))return 10;
            z.pop_back();if(zip::zlib_decompress_exact(z,n,n+16))return 11;
        }
#endif
        for(auto b:hash.finalize())std::cout<<std::format("{:02x}",b);
        std::cout<<'\n';return 0;
    }
    if(mode=="alloc-malicious") {
        if(!fsus_alloc_start || !fsus_alloc_stop)return 12;
        auto input=malicious();
        (void)image::decode_png(image::encode_png(image::RgbaBitmap{1,1,{1,2,3,255}}));
        fsus_alloc_start();
        auto result=image::decode_png(input);
        std::size_t bytes=0,count=0;fsus_alloc_stop(&bytes,&count);
        if(result || bytes>1024*1024)return 13;
        std::cout<<bytes<<' '<<count<<'\n';return 0;
    }
    const bool random = std::stoi(argv[2])==1, norm=std::stoi(argv[3])==1;
    const int side=std::stoi(argv[4]);
    const int height=argc>=6?std::stoi(argv[5]):side;
    const auto bmp=fixture(side,height,random);
    const auto png=image::encode_png(bmp);
    std::uint64_t sum=0;
    auto one=[&](int i) {
        if(norm){ auto result=image::normalize_media_image("owned.png",image::MediaFormat::Png,png);sum+=result.bytes[(i*13)%result.bytes.size()]; }
        else{ auto result=image::decode_png(png);if(!result)throw std::runtime_error("decode failed");sum+=result->pixels[(i*13)%result->pixels.size()]; }
    };
    for(int i=0;i<3;++i)one(i);
    if(mode=="alloc") {
        if(!fsus_alloc_start || !fsus_alloc_stop)return 14;
        fsus_alloc_start();one(3);
        std::size_t bytes=0,count=0;fsus_alloc_stop(&bytes,&count);
        std::cout<<bytes<<' '<<count<<' '<<sum<<'\n';return 0;
    }
    const int repeats=std::max(3,(norm?2000000:10000000)/(side*height));
    timespec t{},e{};clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);
    for(int i=0;i<repeats;++i)one(i);
    clock_gettime(CLOCK_THREAD_CPUTIME_ID,&e);
    const double ns=(e.tv_sec-t.tv_sec)*1e9+(e.tv_nsec-t.tv_nsec);
    std::cout<<std::format("{:.6f} {} {}\n",ns/(repeats*double(side*height)),repeats,sum);
}
