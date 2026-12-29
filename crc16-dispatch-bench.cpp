#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <span>
namespace baseline { std::uint16_t crc16_fold_x86_64(std::span<const std::uint8_t>) noexcept; }
namespace current { std::uint16_t crc16_fold_x86_64(std::span<const std::uint8_t>) noexcept; }
namespace leaf192 { std::uint16_t crc16_fold_x86_64(std::span<const std::uint8_t>) noexcept; }
namespace leaf512 { std::uint16_t crc16_fold_x86_64(std::span<const std::uint8_t>) noexcept; }
using Fn = std::uint16_t(*)(std::span<const std::uint8_t>) noexcept;
int main() {
    const std::array<Fn,4> fn{baseline::crc16_fold_x86_64,current::crc16_fold_x86_64,leaf192::crc16_fold_x86_64,leaf512::crc16_fold_x86_64};
    static std::array<std::uint8_t,1048576+64> data;
    std::mt19937 rng(301); for(auto& b:data)b=static_cast<std::uint8_t>(rng());
    for(std::size_t len=16;len<=2048;++len) {
        for(std::size_t offset : {0u,1u,15u,31u,63u}) {
            auto view=std::span<const std::uint8_t>(data.data()+offset,len);
            std::uint16_t crc=0xffff;
            for(auto v:view) { crc ^= v; for(int b=0;b<8;++b)crc=(crc>>1)^((crc&1)?0xa001:0); }
            for(std::size_t f=0;f<fn.size();++f) if (fn[f](view)!=crc) {std::printf("parity failure len=%zu f=%zu\n",len,f);return 1;}
        }
    }
    std::puts("10,165 length/alignment cases match all four paths and bitwise reference");
    for(std::size_t len : {16u,31u,63u,64u,79u,128u,192u,255u,256u,471u,512u,1024u,16384u,1048576u}) {
        std::array<std::array<double,8>,4> samples{};
        auto loops=std::clamp<std::size_t>(16000000/len,128,800000);
        for(std::size_t round=0;round<8;++round) for(std::size_t j=0;j<4;++j) {
            auto f=(round+j)%4;
            auto start=std::chrono::steady_clock::now();std::uint64_t sum=0;
            for(std::size_t i=0;i<loops;++i) sum+=fn[f]({data.data()+(i&63),len});
            auto elapsed=std::chrono::steady_clock::now()-start;
            asm volatile(""::"r"(sum):"memory");
            samples[f][round]=std::chrono::duration<double,std::nano>(elapsed).count()/loops;
        }
        std::printf("CRC16 %zu",len);
        for(auto& row:samples){std::sort(row.begin(),row.end());std::printf(" %.3f",(row[3]+row[4])*0.5);}
        std::puts(" ns/op (baseline current leaf192 leaf512)");
    }
}
