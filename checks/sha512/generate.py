"""Generate a freestanding x86_64 test ROM from one exact Git revision."""
from pathlib import Path
import hashlib
import hmac
import subprocess
import sys

home = Path(__file__).resolve().parent


def read(path):
    return subprocess.check_output(["git", "show", f"{sys.argv[1]}:{path}"], text=True)


def region(s, start, end):
    begin = s.index(start)
    return s[begin:s.index(end, begin)]


def arr(digest):
    return "{" + ",".join(map(str, digest)) + "}"


source = read("src/core/crypto.cpp")
header = read("src/core/crypto.cppm")
out = (home / "start.cpp").read_text()
out += region(header, "class Sha512 {", "// RFC 6455")
out += region(source, "alignas(64) constexpr std::array<std::uint64_t, 80> K512", "} // namespace")
out += region(source, "[[gnu::always_inline]] inline void sha_store16_u64", "// Pack 0..119")
out += region(source, "// Pack 0..239", "} // namespace")
out += region(source, "void Sha512::reset()", "namespace {")
out += region(source, "std::array<std::uint8_t, 48> hmac_sha384(", "std::array<std::uint8_t, 64> hmac_sha512(")
out += """
static uint8_t scratch[8192 + 64];
static const struct Item {
    unsigned length;
    uint8_t digest384[48], digest512[64], mac[48];
} inputs[] = {
"""
for n in [0, 1, 7, 16, 31, 32, 47, 48, 63, 64, 65, 79, 111, 112, 113, 119,
          127, 128, 129, 191, 239, 240, 255, 256, 257, 385, 511, 512, 513,
          1024, 2049, 4096, 8192]:
    msg = bytes((i * 37 + i // 19 + n) % 256 for i in range(n))
    out += "{" + str(n) + "," + arr(hashlib.sha384(msg).digest()) + ","
    out += arr(hashlib.sha512(msg).digest()) + ","
    out += arr(hmac.digest(bytes(range(48)), msg, "sha384")) + "},\n"
out += "};\n" + (home / "test.cpp").read_text()
Path("main.cpp").write_text(out)
