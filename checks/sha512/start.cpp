#include <immintrin.h>
#include <cpuid.h>
#include <array>
#include <cstdint>
#include <bit>
#include <cstddef>
static void say(const char* msg) {
    while(*msg) asm volatile("outb %0,$0xe9"::"a"(*msg++));
}
extern "C" void* memcpy(void* out, const void* in, size_t n) noexcept {
    void* ret = out;
    asm volatile("rep movsb" : "+D"(out), "+S"(in), "+c"(n) : : "memory");
    return ret;
}
extern "C" void* memset(void* out, int byte, size_t n) noexcept {
    void* ret = out;
    asm volatile("rep stosb" : "+D"(out), "+c"(n) : "a"(byte) : "memory");
    return ret;
}
#include <algorithm>
#include <span>
#include <cstring>
#include <string_view>

static uint64_t read_u64_be(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return std::byteswap(v);
}
static void write_u64_be(uint8_t* p, uint64_t v) {
    v = std::byteswap(v);
    std::memcpy(p, &v, 8);
}
namespace sec {
void secure_zero(void* p, size_t length) {
    auto* v = static_cast<volatile uint8_t*>(p);
    while (length--) *v++ = 0;
}
void secure_zero(std::span<uint8_t> buf) { secure_zero(buf.data(), buf.size()); }
}
