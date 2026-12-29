"""Compare the actual CRC-16 implementations with an isolated leaf dispatch."""
from pathlib import Path
import subprocess

BASE = "0e67c42"
CAND = "c2f15c18b60810a279c9a23e568a897da345ac21"
def read(rev):
    return subprocess.check_output(["git", "show", f"{rev}:src/wire/aeds.cpp"], text=True)

old = read(BASE)
current = read(CAND)
begin = current.index("std::uint16_t crc16_fold_x86_64(")
end = current.index("\n#endif\n\n} // namespace fsus::wire::detail", begin)
body = current[begin:end]
start = body.index("    __m128i state;")
finish = body.index("\n    while (len >= 16)", start)
tail = body[finish:body.rindex("}")]

def split(threshold):
    wide = """[[gnu::noinline]] static std::uint16_t crc16_wide(std::span<const std::uint8_t> payload) noexcept {
    const auto* ptr = payload.data();
    auto len = payload.size();
    auto state = __builtin_cpu_supports("avx512f") ? fold_crc16_blocks512(ptr, len)
                                                     : fold_crc16_blocks256(ptr, len);"""
    narrow = f"""    if (len >= {threshold} && __builtin_cpu_supports("avx2") && __builtin_cpu_supports("vpclmulqdq"))
        return crc16_wide(payload);
    __m128i state;
    if (len >= 64) state = fold_crc16_blocks(ptr, len);
    else {{
        state = _mm_xor_si128(load_crc16_block(ptr), _mm_cvtsi32_si128(header::CrcInitial));
        ptr += 16;
        len -= 16;
    }}
"""
    return current[:begin] + wide + tail + "}\n\n" + body[:start] + narrow + tail + "}" + current[end:]

preamble = """#include <array>
#include <span>
#include <cstdint>
#include <cstring>
namespace header { constexpr std::uint32_t CrcInitial=0xffffu, CrcPolynomial=0xa001u; }
"""
for name, value in [("baseline", old), ("current", current), ("leaf192", split(192)), ("leaf512", split(512))]:
    value = value.replace("module;", "").replace("module fsus.aeds;", "").replace("import std;", "")
    value = value.replace("fsus::wire::detail", name)
    Path("/tmp/" + name + ".cpp").write_text(preamble + value)
