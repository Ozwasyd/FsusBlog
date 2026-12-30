module;

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

module fsus.http2.hpack;

import std;
import fsus.types;

namespace fsus::http2::hpack {
namespace {

struct FieldView { std::string_view name, value; };

void assign_if_changed(std::string& dst, std::string_view src) {
    if (dst.size() == src.size() &&
        (src.empty() || std::memcmp(dst.data(), src.data(), src.size()) == 0)) {
        return;
    }
    dst.assign(src.data(), src.size());
}
constexpr std::string_view StaticCspName = "content-security-policy";
constexpr std::uint16_t StaticCspEntryBytes = 32 + StaticCspName.size() + StaticCspValue.size();
static_assert(StaticCspEntryBytes <= DynamicCapacity);

// Data tables: RFC 7541, appendices A and B. Index zero is invalid.
constexpr std::array<FieldView, 62> StaticTable{{
    {},
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""},
}};

constexpr std::array<HuffmanCode, 257> HuffmanCodes{{
    {0x1ff8u, 13}, {0x7fffd8u, 23}, {0xfffffe2u, 28}, {0xfffffe3u, 28},
    {0xfffffe4u, 28}, {0xfffffe5u, 28}, {0xfffffe6u, 28}, {0xfffffe7u, 28},
    {0xfffffe8u, 28}, {0xffffeau, 24}, {0x3ffffffcu, 30}, {0xfffffe9u, 28},
    {0xfffffeau, 28}, {0x3ffffffdu, 30}, {0xfffffebu, 28}, {0xfffffecu, 28},
    {0xfffffedu, 28}, {0xfffffeeu, 28}, {0xfffffefu, 28}, {0xffffff0u, 28},
    {0xffffff1u, 28}, {0xffffff2u, 28}, {0x3ffffffeu, 30}, {0xffffff3u, 28},
    {0xffffff4u, 28}, {0xffffff5u, 28}, {0xffffff6u, 28}, {0xffffff7u, 28},
    {0xffffff8u, 28}, {0xffffff9u, 28}, {0xffffffau, 28}, {0xffffffbu, 28},
    {0x14u, 6}, {0x3f8u, 10}, {0x3f9u, 10}, {0xffau, 12},
    {0x1ff9u, 13}, {0x15u, 6}, {0xf8u, 8}, {0x7fau, 11},
    {0x3fau, 10}, {0x3fbu, 10}, {0xf9u, 8}, {0x7fbu, 11},
    {0xfau, 8}, {0x16u, 6}, {0x17u, 6}, {0x18u, 6},
    {0x0u, 5}, {0x1u, 5}, {0x2u, 5}, {0x19u, 6},
    {0x1au, 6}, {0x1bu, 6}, {0x1cu, 6}, {0x1du, 6},
    {0x1eu, 6}, {0x1fu, 6}, {0x5cu, 7}, {0xfbu, 8},
    {0x7ffcu, 15}, {0x20u, 6}, {0xffbu, 12}, {0x3fcu, 10},
    {0x1ffau, 13}, {0x21u, 6}, {0x5du, 7}, {0x5eu, 7},
    {0x5fu, 7}, {0x60u, 7}, {0x61u, 7}, {0x62u, 7},
    {0x63u, 7}, {0x64u, 7}, {0x65u, 7}, {0x66u, 7},
    {0x67u, 7}, {0x68u, 7}, {0x69u, 7}, {0x6au, 7},
    {0x6bu, 7}, {0x6cu, 7}, {0x6du, 7}, {0x6eu, 7},
    {0x6fu, 7}, {0x70u, 7}, {0x71u, 7}, {0x72u, 7},
    {0xfcu, 8}, {0x73u, 7}, {0xfdu, 8}, {0x1ffbu, 13},
    {0x7fff0u, 19}, {0x1ffcu, 13}, {0x3ffcu, 14}, {0x22u, 6},
    {0x7ffdu, 15}, {0x3u, 5}, {0x23u, 6}, {0x4u, 5},
    {0x24u, 6}, {0x5u, 5}, {0x25u, 6}, {0x26u, 6},
    {0x27u, 6}, {0x6u, 5}, {0x74u, 7}, {0x75u, 7},
    {0x28u, 6}, {0x29u, 6}, {0x2au, 6}, {0x7u, 5},
    {0x2bu, 6}, {0x76u, 7}, {0x2cu, 6}, {0x8u, 5},
    {0x9u, 5}, {0x2du, 6}, {0x77u, 7}, {0x78u, 7},
    {0x79u, 7}, {0x7au, 7}, {0x7bu, 7}, {0x7ffeu, 15},
    {0x7fcu, 11}, {0x3ffdu, 14}, {0x1ffdu, 13}, {0xffffffcu, 28},
    {0xfffe6u, 20}, {0x3fffd2u, 22}, {0xfffe7u, 20}, {0xfffe8u, 20},
    {0x3fffd3u, 22}, {0x3fffd4u, 22}, {0x3fffd5u, 22}, {0x7fffd9u, 23},
    {0x3fffd6u, 22}, {0x7fffdau, 23}, {0x7fffdbu, 23}, {0x7fffdcu, 23},
    {0x7fffddu, 23}, {0x7fffdeu, 23}, {0xffffebu, 24}, {0x7fffdfu, 23},
    {0xffffecu, 24}, {0xffffedu, 24}, {0x3fffd7u, 22}, {0x7fffe0u, 23},
    {0xffffeeu, 24}, {0x7fffe1u, 23}, {0x7fffe2u, 23}, {0x7fffe3u, 23},
    {0x7fffe4u, 23}, {0x1fffdcu, 21}, {0x3fffd8u, 22}, {0x7fffe5u, 23},
    {0x3fffd9u, 22}, {0x7fffe6u, 23}, {0x7fffe7u, 23}, {0xffffefu, 24},
    {0x3fffdau, 22}, {0x1fffddu, 21}, {0xfffe9u, 20}, {0x3fffdbu, 22},
    {0x3fffdcu, 22}, {0x7fffe8u, 23}, {0x7fffe9u, 23}, {0x1fffdeu, 21},
    {0x7fffeau, 23}, {0x3fffddu, 22}, {0x3fffdeu, 22}, {0xfffff0u, 24},
    {0x1fffdfu, 21}, {0x3fffdfu, 22}, {0x7fffebu, 23}, {0x7fffecu, 23},
    {0x1fffe0u, 21}, {0x1fffe1u, 21}, {0x3fffe0u, 22}, {0x1fffe2u, 21},
    {0x7fffedu, 23}, {0x3fffe1u, 22}, {0x7fffeeu, 23}, {0x7fffefu, 23},
    {0xfffeau, 20}, {0x3fffe2u, 22}, {0x3fffe3u, 22}, {0x3fffe4u, 22},
    {0x7ffff0u, 23}, {0x3fffe5u, 22}, {0x3fffe6u, 22}, {0x7ffff1u, 23},
    {0x3ffffe0u, 26}, {0x3ffffe1u, 26}, {0xfffebu, 20}, {0x7fff1u, 19},
    {0x3fffe7u, 22}, {0x7ffff2u, 23}, {0x3fffe8u, 22}, {0x1ffffecu, 25},
    {0x3ffffe2u, 26}, {0x3ffffe3u, 26}, {0x3ffffe4u, 26}, {0x7ffffdeu, 27},
    {0x7ffffdfu, 27}, {0x3ffffe5u, 26}, {0xfffff1u, 24}, {0x1ffffedu, 25},
    {0x7fff2u, 19}, {0x1fffe3u, 21}, {0x3ffffe6u, 26}, {0x7ffffe0u, 27},
    {0x7ffffe1u, 27}, {0x3ffffe7u, 26}, {0x7ffffe2u, 27}, {0xfffff2u, 24},
    {0x1fffe4u, 21}, {0x1fffe5u, 21}, {0x3ffffe8u, 26}, {0x3ffffe9u, 26},
    {0xffffffdu, 28}, {0x7ffffe3u, 27}, {0x7ffffe4u, 27}, {0x7ffffe5u, 27},
    {0xfffecu, 20}, {0xfffff3u, 24}, {0xfffedu, 20}, {0x1fffe6u, 21},
    {0x3fffe9u, 22}, {0x1fffe7u, 21}, {0x1fffe8u, 21}, {0x7ffff3u, 23},
    {0x3fffeau, 22}, {0x3fffebu, 22}, {0x1ffffeeu, 25}, {0x1ffffefu, 25},
    {0xfffff4u, 24}, {0xfffff5u, 24}, {0x3ffffeau, 26}, {0x7ffff4u, 23},
    {0x3ffffebu, 26}, {0x7ffffe6u, 27}, {0x3ffffecu, 26}, {0x3ffffedu, 26},
    {0x7ffffe7u, 27}, {0x7ffffe8u, 27}, {0x7ffffe9u, 27}, {0x7ffffeau, 27},
    {0x7ffffebu, 27}, {0xffffffeu, 28}, {0x7ffffecu, 27}, {0x7ffffedu, 27},
    {0x7ffffeeu, 27}, {0x7ffffefu, 27}, {0x7fffff0u, 27}, {0x3ffffeeu, 26},
    {0x3fffffffu, 30},
}};

constexpr std::uint32_t Emit = 1u << 16;
constexpr std::uint32_t Invalid = 1u << 17;

struct HuffmanMachine {
    std::array<std::uint32_t, 256 * 16> steps{};
    std::array<bool, 256> terminal{};
};

consteval HuffmanMachine build_huffman_machine() {
    struct Node {
        std::array<int, 2> next{-1, -1};
        int symbol = -1;
        int depth = 0;
    };
    std::array<Node, 513> nodes{};
    int used = 1;
    for (int symbol = 0; symbol < 257; ++symbol) {
        const auto [bits, width] = HuffmanCodes[symbol];
        int n = 0;
        for (int shift = width - 1; shift >= 0; --shift) {
            const auto bit = (bits >> shift) & 1u;
            if (nodes[n].next[bit] < 0) {
                nodes[used].depth = nodes[n].depth + 1;
                nodes[n].next[bit] = used++;
            }
            n = nodes[n].next[bit];
        }
        nodes[n].symbol = symbol;
    }

    std::array<int, 513> states{};
    int count = 0;
    // Keep the first five levels together for the byte-at-a-time table.
    for (int n = 0; n < used; ++n) {
        if (nodes[n].symbol < 0 && nodes[n].depth <= 4) states[n] = count++;
    }
    if (count != 31) throw "Unexpected shallow Huffman table shape";
    for (int n = 0; n < used; ++n) {
        if (nodes[n].symbol < 0 && nodes[n].depth > 4) states[n] = count++;
    }
    if (count != 256 || used != 513) throw "Unexpected HPACK Huffman table shape";

    HuffmanMachine out;
    // The only legal partial code at the end of the string is 1–7 EOS prefix bits.
    int eos_prefix = 0;
    out.terminal[0] = true;
    for (int width = 1; width <= 7; ++width) {
        eos_prefix = nodes[eos_prefix].next[1];
        out.terminal[states[eos_prefix]] = true;
    }
    for (int n = 0; n < used; ++n) {
        if (nodes[n].symbol >= 0) continue;
        for (int nibble = 0; nibble < 16; ++nibble) {
            int pos = n;
            std::uint32_t entry = 0;
            for (int shift = 3; shift >= 0; --shift) {
                pos = nodes[pos].next[(nibble >> shift) & 1];
                if (pos < 0 || nodes[pos].symbol == 256) {
                    entry = Invalid;
                    break;
                }
                if (nodes[pos].symbol >= 0) {
                    // Minimum code length is 5, so each nibble emits at most one byte.
                    if (entry != 0) throw "More than one Huffman symbol per nibble";
                    entry = Emit | (static_cast<std::uint32_t>(nodes[pos].symbol) << 8);
                    pos = 0;
                }
            }
            out.steps[states[n] * 16 + nibble] = entry == Invalid ? entry : entry | states[pos];
        }
    }
    return out;
}
constexpr auto Huffman = build_huffman_machine();

// For shallow states combine two nibble transitions: low byte is the next
// state, the next two are decoded symbols, and bits 24–25 count symbols.
constexpr std::size_t ByteStates = 31;
constexpr std::uint32_t ByteInvalid = 1u << 26;
constexpr auto HuffmanBytes = [] consteval {
    std::array<std::uint32_t, ByteStates * 256> entries{};
    for (std::size_t state = 0; state < ByteStates; ++state) {
        for (unsigned byte = 0; byte < 256; ++byte) {
            const auto high = Huffman.steps[state * 16 + (byte >> 4)];
            const auto low = Huffman.steps[(high & 255u) * 16 + (byte & 15u)];
            std::uint32_t step = low & 255u;
            if ((high | low) & Invalid) {
                step = ByteInvalid;
            } else if (high & Emit) {
                step |= (high & 0xff00u) | (1u << 24);
                if (low & Emit) step += ((low & 0xff00u) << 8) | (1u << 24);
            } else if (low & Emit) {
                step |= (low & 0xff00u) | (1u << 24);
            }
            entries[state * 256 + byte] = step;
        }
    }
    return entries;
}();

struct Cursor {
    std::span<const std::uint8_t> bytes;
    std::size_t pos = 0;

    bool integer(unsigned prefix_bits, std::uint32_t& result) noexcept {
        if (pos == bytes.size()) return false;
        const std::uint32_t mask = (1u << prefix_bits) - 1;
        result = bytes[pos++] & mask;
        if (result != mask) return true;
        for (unsigned shift = 0; shift <= 28 && pos < bytes.size(); shift += 7) {
            const auto next = bytes[pos++];
            const auto chunk = static_cast<std::uint32_t>(next & 0x7fu);
            if (chunk > ((std::numeric_limits<std::uint32_t>::max() - result) >> shift)) return false;
            result += chunk << shift;
            if ((next & 0x80u) == 0) return true;
        }
        return false;
    }

    DecodeStatus string(std::string& dst, std::size_t limit) {
        if (pos == bytes.size()) return DecodeStatus::CompressionError;
        const bool huffman = (bytes[pos] & 0x80u) != 0;
        std::uint32_t len;
        if (!integer(7, len) || len > bytes.size() - pos) return DecodeStatus::CompressionError;
        const auto encoded = bytes.subspan(pos, len);
        pos += len;
        if (!huffman) {
            if (len > limit) return DecodeStatus::LimitExceeded;
            assign_if_changed(dst, std::string_view(reinterpret_cast<const char*>(encoded.data()), len));
            return DecodeStatus::Ok;
        }
        return huffman_decode(encoded, dst, limit);
    }
};

std::size_t field_size(const Header& h) noexcept { return 32 + h.name.size() + h.value.size(); }

} // namespace

DecodeStatus huffman_decode(std::span<const std::uint8_t> encoded, std::string& dst, std::size_t limit) {
    // HPACK/QPACK's shortest code is five bits. Write into one bounded
    // string buffer rather than growing it for each decoded symbol.
    const auto capacity = std::min<std::size_t>(limit, encoded.size() * 8 / 5);
    auto decode_into = [&](std::string& out_str) {
        DecodeStatus status = DecodeStatus::Ok;
        out_str.resize_and_overwrite(capacity, [&](char* out, std::size_t) noexcept {
            std::size_t size = 0;
            std::uint8_t state = 0;
            auto consume = [&](unsigned nibble) {
                const auto step = Huffman.steps[static_cast<unsigned>(state) * 16 + nibble];
                if (step & Invalid) return DecodeStatus::CompressionError;
                state = static_cast<std::uint8_t>(step);
                if (step & Emit) {
                    if (size == capacity) return DecodeStatus::LimitExceeded;
                    out[size++] = static_cast<char>(static_cast<std::uint8_t>(step >> 8));
                }
                return DecodeStatus::Ok;
            };
            for (std::uint8_t byte : encoded) {
                if (state < ByteStates && capacity - size >= 2) {
                    const auto step = HuffmanBytes[static_cast<unsigned>(state) * 256 + byte];
                    if (!(step & ByteInvalid)) {
                        state = static_cast<std::uint8_t>(step);
                        out[size] = static_cast<char>(static_cast<std::uint8_t>(step >> 8));
                        out[size + 1] = static_cast<char>(static_cast<std::uint8_t>(step >> 16));
                        size += step >> 24;
                        continue;
                    }
                }
                // Preserve nibble-order results at the output limit or on errors.
                status = consume(byte >> 4);
                if (status != DecodeStatus::Ok) return size;
                status = consume(byte & 15u);
                if (status != DecodeStatus::Ok) return size;
            }
            if (!Huffman.terminal[state]) status = DecodeStatus::CompressionError;
            return size;
        });
        return status;
    };
    if (dst.empty()) return decode_into(dst);
    thread_local std::string scratch;
    const auto status = decode_into(scratch);
    if (status == DecodeStatus::Ok) {
        assign_if_changed(dst, scratch);
        return status;
    }
    dst.swap(scratch);
    return status;
}

void Decoder::resize_table(std::size_t capacity) noexcept {
    capacity_ = capacity;
    while (bytes_ > capacity_) {
        bytes_ -= field_size(dynamic_.back());
        dynamic_.pop_back();
    }
}

void Decoder::insert(const Header& header) {
    const auto size = field_size(header);
    if (size > capacity_) {
        dynamic_.clear();
        bytes_ = 0;
        return;
    }
    while (bytes_ > capacity_ - size) {
        bytes_ -= field_size(dynamic_.back());
        dynamic_.pop_back();
    }
    dynamic_.push_front(header);
    bytes_ += size;
}

DecodeStatus Decoder::decode(std::span<const std::uint8_t> block, std::vector<Header>& output) {
    if (!usable_) {
        output.clear();
        return DecodeStatus::Unusable;
    }
    usable_ = false;
    if (block.size() > MaxBlockBytes) {
        output.clear();
        return DecodeStatus::LimitExceeded;
    }
    const std::size_t prev_cnt = output.size();
    std::size_t out_cnt = 0;
    auto fail = [&](DecodeStatus status) {
        output.clear();
        return status;
    };
    auto lookup = [&](std::uint32_t index) -> std::optional<FieldView> {
        if (index == 0) return {};
        if (index < StaticTable.size()) return StaticTable[index];
        const auto pos = index - StaticTable.size();
        if (pos >= dynamic_.size()) return {};
        const auto& field = dynamic_[pos];
        return FieldView{field.name, field.value};
    };

    Cursor in{block};
    std::size_t remaining = MaxHeaderListBytes;
    while (in.pos < in.bytes.size()) {
        const auto first = in.bytes[in.pos];
        if ((first & 0xe0u) == 0x20u) {
            std::uint32_t capacity;
            if (out_cnt != 0 || !in.integer(5, capacity) || capacity > DynamicCapacity) {
                return fail(DecodeStatus::CompressionError);
            }
            resize_table(capacity);
            continue;
        }
        if (out_cnt >= MaxFields || remaining < 32) return fail(DecodeStatus::LimitExceeded);
        remaining -= 32;

        const bool indexed = (first & 0x80u) != 0;
        const bool insert_field = !indexed && (first & 0x40u) != 0;
        std::uint32_t index;
        if (!in.integer(indexed ? 7 : insert_field ? 6 : 4, index)) return fail(DecodeStatus::CompressionError);

        Header& header = (out_cnt < prev_cnt) ? output[out_cnt] : output.emplace_back();
        header.never_index = false;
        if (indexed || index != 0) {
            const auto value = lookup(index);
            if (!value) return fail(DecodeStatus::CompressionError);
            if (value->name.size() + (indexed ? value->value.size() : 0) > remaining) {
                return fail(DecodeStatus::LimitExceeded);
            }
            assign_if_changed(header.name, value->name);
            if (indexed) assign_if_changed(header.value, value->value);
        } else {
            if (auto s = in.string(header.name, remaining); s != DecodeStatus::Ok) return fail(s);
        }
        remaining -= header.name.size();
        if (!indexed) {
            if (auto s = in.string(header.value, remaining); s != DecodeStatus::Ok) return fail(s);
            header.never_index = (first & 0xf0u) == 0x10u;
            if (insert_field) insert(header);
        }
        remaining -= header.value.size();
        ++out_cnt;
    }
    if (out_cnt < prev_cnt) output.resize(out_cnt);
    usable_ = true;
    return DecodeStatus::Ok;
}

namespace {

constexpr unsigned char lower(unsigned char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c - 'A' + 'a') : c;
}

// The fingerprint only selects a slot. The full case-insensitive
// comparison still decides the match, including for non-static names.
constexpr std::size_t static_name_hash(std::string_view name) noexcept {
    const auto folded = [](char c) { return static_cast<unsigned char>(c) | 0x20u; };
    const auto size = name.size();
    return folded(name.front()) + 59 * folded(name[size / 2]) +
           17 * folded(name.back()) + 19 * size;
}

constexpr auto StaticNames = [] consteval {
    std::array<std::uint8_t, 128> slots{};
    for (std::size_t index = 1; index < StaticTable.size(); ++index) {
        const auto name = StaticTable[index].name;
        auto slot = static_name_hash(name) & (slots.size() - 1);
        while (slots[slot] != 0 && StaticTable[slots[slot]].name != name) {
            slot = (slot + 1) & (slots.size() - 1);
        }
        if (slots[slot] == 0) slots[slot] = static_cast<std::uint8_t>(index);
    }
    return slots;
}();

bool same_lower_name(std::string_view candidate, std::string_view ascii_lower_name) noexcept {
    if (candidate.size() != ascii_lower_name.size()) return false;
    for (std::size_t i = 0; i < candidate.size(); ++i) {
        if (lower(static_cast<unsigned char>(candidate[i])) != static_cast<unsigned char>(ascii_lower_name[i])) return false;
    }
    return true;
}

std::uint8_t find_static_name(std::string_view name) noexcept {
    auto slot = static_name_hash(name) & (StaticNames.size() - 1);
    while (auto index = StaticNames[slot]) {
        if (same_lower_name(name, StaticTable[index].name)) return index;
        slot = (slot + 1) & (StaticNames.size() - 1);
    }
    return 0;
}

bool valid_response_value(std::string_view value) noexcept {
    if (value.empty()) return true;
    const auto ows = [](char c) { return c == ' ' || c == '\t'; };
    if (ows(value.front()) || ows(value.back())) return false;

#if defined(__x86_64__)
    if (value.size() >= 32 && fsus::detail::has_avx2())
        return fsus::detail::valid_text_avx2(value, fsus::detail::ByteRule::FieldValue);
#endif
    while (value.size() >= 16) {
#if defined(__aarch64__) && defined(__clang__)
        using Bytes = std::uint8_t __attribute__((ext_vector_type(16)));
        Bytes bytes;
        std::memcpy(&bytes, value.data(), sizeof bytes);
        if (__builtin_reduce_or(((bytes < 0x20) & (bytes != '\t')) | (bytes == 0x7f)) != 0) return false;
#elif defined(__x86_64__) || defined(_M_X64)
        const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(value.data()));
        const auto threshold = _mm_set1_epi8(0x1f);
        const auto control = _mm_cmpeq_epi8(_mm_max_epu8(bytes, threshold), threshold);
        const auto tab = _mm_cmpeq_epi8(bytes, _mm_set1_epi8('\t'));
        const auto del = _mm_cmpeq_epi8(bytes, _mm_set1_epi8(0x7f));
        if (_mm_movemask_epi8(_mm_or_si128(_mm_andnot_si128(tab, control), del))) return false;
#else
        break;
#endif
        value.remove_prefix(16);
    }
    for (unsigned char c : value) {
        if ((c < 0x20u && c != '\t') || c == 0x7fu) return false;
    }
    return true;
}

void emit_int(std::vector<std::uint8_t>& out, unsigned prefix, unsigned flags, std::size_t n) {
    const auto max = (1u << prefix) - 1;
    if (n < max) {
        out.push_back(static_cast<std::uint8_t>(flags | n));
        return;
    }
    out.push_back(static_cast<std::uint8_t>(flags | max));
    n -= max;
    while (n >= 128) {
        out.push_back(static_cast<std::uint8_t>(0x80u | (n & 127u)));
        n >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(n));
}

struct HuffmanWriter {
    std::uint8_t* out;
    std::uint64_t acc = 0;
    unsigned pending_bits = 0;

    constexpr void append(std::uint32_t code, unsigned width) noexcept {
        acc = (acc << width) | code;
        pending_bits += width;
        while (pending_bits >= 8u) {
            pending_bits -= 8u;
            *out++ = static_cast<std::uint8_t>(acc >> pending_bits);
        }
    }

    constexpr std::uint8_t* finish() noexcept {
        if (pending_bits != 0) {
            const unsigned pad = 8u - pending_bits;
            *out++ = static_cast<std::uint8_t>((acc << pad) | ((1u << pad) - 1u));
        }
        return out;
    }
};

#if defined(__x86_64__) || defined(_M_X64)
// Keep up to 63 pending bits and write complete big-endian words instead
// of branching and storing once per byte. The RFC Huffman code widths
// are at most 30 bits, so a single append can cross at most one word.
struct RuntimeHuffmanWriter {
    std::uint8_t* out;
    std::uint64_t acc = 0;
    unsigned pending_bits = 0;

    void append(std::uint32_t code, unsigned width) noexcept {
        const unsigned next = pending_bits + width;
        if (next >= 64u) {
            const unsigned remainder = next - 64u;
            const auto word = std::byteswap((acc << (64u - pending_bits)) |
                                            (static_cast<std::uint64_t>(code) >> remainder));
            std::memcpy(out, &word, sizeof(word));
            out += sizeof(word);
            acc = code;
            pending_bits = remainder;
        } else {
            acc = (acc << width) | code;
            pending_bits = next;
        }
    }

    void finish() noexcept {
        if (pending_bits == 0) return;
        // Pad only the final byte with ones. The unused bits below the
        // encoded length must never cause a write past the caller's buffer.
        const auto word = std::byteswap((acc << (64u - pending_bits)) |
                                        (std::numeric_limits<std::uint64_t>::max() >> pending_bits));
        const unsigned bytes = (pending_bits + 7u) / 8u;
        if (bytes == 8) {
            std::memcpy(out, &word, 8);
        } else if (bytes >= 4) {
            const auto tail = static_cast<std::uint32_t>(word >> ((bytes - 4u) * 8u));
            std::memcpy(out, &word, 4);
            std::memcpy(out + bytes - 4u, &tail, 4);
        } else if (bytes >= 2) {
            const auto tail = static_cast<std::uint16_t>(word >> ((bytes - 2u) * 8u));
            std::memcpy(out, &word, 2);
            std::memcpy(out + bytes - 2u, &tail, 2);
        } else {
            *out = static_cast<std::uint8_t>(word);
        }
    }
};
#else
using RuntimeHuffmanWriter = HuffmanWriter;
#endif

constexpr std::size_t huffman_size(std::string_view input) noexcept {
    std::size_t bits = 0;
    for (unsigned char c : input) bits += HuffmanCodes[c].width;
    return (bits + 7u) >> 3;
}

constexpr std::string_view TraceIdHeaderName = "x-fsus-trace-id";
constexpr std::size_t TraceIdHexLength = 32;
constexpr std::string_view TraceIdHexDigits = "0123456789abcdef";
static_assert(std::ranges::all_of(TraceIdHexDigits, [](unsigned char c) {
    return HuffmanCodes[c].width > 0 && HuffmanCodes[c].width <= 6;
}));

constexpr auto TraceIdHexCodes = [] {
    // Width zero marks characters outside the generated trace ID alphabet.
    std::array<std::uint16_t, 256> packed{};
    for (unsigned char c : TraceIdHexDigits) {
        const auto [code, width] = HuffmanCodes[c];
        packed[c] = static_cast<std::uint16_t>((code << 3u) | width);
    }
    return packed;
}();

template <const std::string_view& Name>
consteval auto make_literal_name_prefix() {
    constexpr auto length = huffman_size(Name);
    static_assert(Name.size() >= 6 && length < Name.size() && length < 127);
    std::array<std::uint8_t, 2 + length> prefix{};
    prefix[0] = 0; // Literal field without indexing and with a literal name.
    prefix[1] = static_cast<std::uint8_t>(0x80u | length);
    HuffmanWriter writer{prefix.data() + 2};
    for (unsigned char c : Name) {
        const auto [code, width] = HuffmanCodes[c];
        writer.append(code, width);
    }
    writer.finish();
    return prefix;
}

constexpr auto TraceIdNamePrefix = make_literal_name_prefix<TraceIdHeaderName>();
constexpr std::string_view SearchIndexGenerationHeaderName = "x-fsus-search-index-generation";
constexpr auto SearchIndexGenerationNamePrefix = make_literal_name_prefix<SearchIndexGenerationHeaderName>();
constexpr std::string_view PublicArticleMediaHeaderName = "x-fsus-public-article-media";
constexpr auto PublicArticleMediaNamePrefix = make_literal_name_prefix<PublicArticleMediaHeaderName>();

consteval std::array<bool, 256> build_hpack_token_lut() noexcept {
    std::array<bool, 256> t{};
    for (int c = 'a'; c <= 'z'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (int c = 'A'; c <= 'Z'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (int c = '0'; c <= '9'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (char c : std::string_view("!#$%&'*+-.^`_|~")) {
        t[static_cast<unsigned char>(c)] = true;
    }
    return t;
}
alignas(64) constexpr auto kHpackTokenLut = build_hpack_token_lut();

void emit_value(std::vector<std::uint8_t>& out, std::string_view value, bool allow_huffman = true) {
    if (allow_huffman && value.size() >= 6) {
        const std::size_t hlen = huffman_encoded_len(value);
        if (hlen < value.size()) {
            emit_int(out, 7, 0x80u, hlen);
            const std::size_t pos = out.size();
            out.resize(pos + hlen);
            huffman_encode_into(value, out.data() + pos);
            return;
        }
    }
    emit_int(out, 7, 0, value.size());
    if (!value.empty()) {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(value.data());
        out.insert(out.end(), bytes, bytes + value.size());
    }
}

void emit_lower_name(std::vector<std::uint8_t>& out, std::string_view name, bool allow_huffman = true) {
    if (allow_huffman && name.size() >= 6) {
        std::size_t bits = 0;
        for (unsigned char c : name) bits += HuffmanCodes[lower(c)].width;
        const std::size_t hlen = (bits + 7u) >> 3;
        if (hlen < name.size()) {
            emit_int(out, 7, 0x80u, hlen);
            const std::size_t pos = out.size();
            out.resize(pos + hlen);
            RuntimeHuffmanWriter writer{out.data() + pos};
            for (unsigned char c : name) {
                const auto [code, width] = HuffmanCodes[lower(c)];
                writer.append(code, width);
            }
            writer.finish();
            return;
        }
    }
    emit_int(out, 7, 0, name.size());
    for (unsigned char c : name) out.push_back(lower(c));
}

} // namespace

std::size_t huffman_encoded_len(std::string_view input) noexcept {
    return huffman_size(input);
}

void huffman_encode_into(std::string_view input, std::uint8_t* dst) noexcept {
    RuntimeHuffmanWriter writer{dst};
    for (unsigned char c : input) {
        const auto [code, width] = HuffmanCodes[c];
        writer.append(code, width);
    }
    writer.finish();
}

bool huffman_encode_hex32(std::string_view hex32, std::uint8_t* dst, std::size_t& out_len) noexcept {
    if (hex32.size() != TraceIdHexLength) [[unlikely]] return false;
    constexpr std::size_t group_size = 8;
    constexpr unsigned valid_width_flag = 4;
    auto* cursor = dst;
    std::uint64_t acc = 0;
    unsigned pending_bits = 0;
    for (std::size_t group = 0; group < TraceIdHexLength; group += group_size) {
        unsigned valid = valid_width_flag;
        for (std::size_t i = 0; i < group_size; ++i) {
            const auto packed = TraceIdHexCodes[static_cast<unsigned char>(hex32[group + i])];
            const unsigned width = packed & 7u;
            valid &= packed;
            acc = (acc << width) | (packed >> 3u);
            pending_bits += width;
        }
        if (valid == 0) [[unlikely]] return false;
        auto word = acc << (64u - pending_bits);
        if constexpr (std::endian::native == std::endian::little) {
            word = std::byteswap(word);
        } else if constexpr (std::endian::native != std::endian::big) {
            return false;
        }
        std::memcpy(cursor, &word, sizeof(word));
        cursor += pending_bits / 8u;
        pending_bits %= 8u;
    }
    if (pending_bits != 0) {
        const unsigned pad = 8u - pending_bits;
        *cursor++ = static_cast<std::uint8_t>((acc << pad) | ((1u << pad) - 1u));
    }
    out_len = static_cast<std::size_t>(cursor - dst);
    return true;
}

void StaticCspSlot::note_peer_table_size(std::uint32_t minimum, std::uint32_t final) noexcept {
    fits_ = final >= StaticCspEntryBytes;
    saw_unfit_ |= minimum < StaticCspEntryBytes || !fits_;
}

bool ResponseEncoder::begin(int status) {
    out_.clear();
    if (out_.capacity() < 512) out_.reserve(512);
    started_ = status >= 100 && status <= 599 && status != 101;
    if (!started_) return false;
    fields_ = 1;
    remaining_ = MaxHeaderListBytes - 42; // 32 + ":status" + three digits.
    if (csp_) {
        const std::uint16_t capacity = csp_->fits_ ? StaticCspEntryBytes : 0;
        // RFC 7541 §4.2: send the minimum before the final size if the slot had to be evicted.
        if (csp_->saw_unfit_) {
            if (csp_->wire_capacity_ != 0 || capacity != 0) emit_int(out_, 5, 0x20u, 0);
            csp_->wire_capacity_ = 0;
            csp_->present_ = false;
            csp_->saw_unfit_ = false;
        }
        if (csp_->wire_capacity_ != capacity) {
            emit_int(out_, 5, 0x20u, capacity);
            csp_->wire_capacity_ = capacity;
        }
    }
    switch (status) {
        case 200: out_.push_back(0x88); return true;
        case 204: out_.push_back(0x89); return true;
        case 206: out_.push_back(0x8a); return true;
        case 304: out_.push_back(0x8b); return true;
        case 400: out_.push_back(0x8c); return true;
        case 404: out_.push_back(0x8d); return true;
        case 500: out_.push_back(0x8e); return true;
        default: break;
    }
    emit_int(out_, 4, 0, 8); // Literal without indexing, static ":status" name.
    out_.push_back(3);
    out_.push_back(static_cast<std::uint8_t>('0' + status / 100));
    out_.push_back(static_cast<std::uint8_t>('0' + status / 10 % 10));
    out_.push_back(static_cast<std::uint8_t>('0' + status % 10));
    return true;
}

bool ResponseEncoder::append(std::string_view name, std::string_view value, bool never_index) {
    if (!started_ || fields_ >= MaxFields || name.empty() || remaining_ < 32 || name.size() > remaining_ - 32 ||
        value.size() > remaining_ - 32 - name.size()) return false;
    if (name.front() == ':') return false;
    const auto index = find_static_name(name);
    // A full static match already proves the name is a valid HTTP token and not a hop-by-hop header (except idx 57: transfer-encoding).
    if (index == 0) {
        for (unsigned char c : name) {
            if (!kHpackTokenLut[c]) return false;
        }
        if (same_lower_name(name, "connection") ||
            same_lower_name(name, "keep-alive") || same_lower_name(name, "proxy-connection") ||
            same_lower_name(name, "upgrade") || same_lower_name(name, "te")) return false;
    } else if (index == 57) {
        return false;
    }
    if (!valid_response_value(value)) return false;
    if (index == 23 || index == 32 || index == 49 || index == 55) never_index = true;

    // With our list budget the total encoded bytes always fit: the 32-byte
    // per-field charge exceeds the length-prefix and index overhead.
    emit_int(out_, 4, never_index ? 0x10 : 0, index);
    if (index == 0) {
        emit_lower_name(out_, name, !never_index);
    }
    emit_value(out_, value, !never_index);
    remaining_ -= 32 + name.size() + value.size();
    ++fields_;
    return true;
}

bool ResponseEncoder::append_static_name(std::uint8_t static_idx, std::string_view value, bool never_index) {
    if (!started_ || fields_ >= MaxFields || static_idx == 0 || static_idx >= StaticTable.size() ||
        static_idx == 57) return false;
    const std::size_t name_len = StaticTable[static_idx].name.size();
    const std::size_t cost = 32 + name_len + value.size();
    if (remaining_ < cost) return false;

    if (!never_index) {
        struct PreStatic {
            std::array<std::uint8_t, 56> wire{};
            std::uint8_t len = 0;
        };
        auto build_pre = [](std::uint8_t sidx, std::string_view v) {
            PreStatic p{};
            std::vector<std::uint8_t> tmp;
            emit_int(tmp, 4, 0, sidx);
            emit_value(tmp, v, true);
            p.len = static_cast<std::uint8_t>(tmp.size());
            std::memcpy(p.wire.data(), tmp.data(), tmp.size());
            return p;
        };
        if (static_idx == 24) {
            // Cache-Control hot values
            static const PreStatic kNoStore = build_pre(24, "no-store");
            static const PreStatic kImmutable = build_pre(24, "public, max-age=31536000, immutable");
            static const PreStatic kSwr = build_pre(24, "public, max-age=60, stale-while-revalidate=300");
            static const PreStatic kPrivNoStore = build_pre(24, "private, no-store");
            const PreStatic* hit = nullptr;
            if (value == "no-store") hit = &kNoStore;
            else if (value == "public, max-age=31536000, immutable") hit = &kImmutable;
            else if (value == "public, max-age=60, stale-while-revalidate=300") hit = &kSwr;
            else if (value == "private, no-store") hit = &kPrivNoStore;
            if (hit) [[likely]] {
                out_.insert(out_.end(), hit->wire.data(), hit->wire.data() + hit->len);
                remaining_ -= cost;
                ++fields_;
                return true;
            }
        } else if (static_idx == 26 && value == "gzip") [[likely]] {
            static const PreStatic kGzip = build_pre(26, "gzip");
            out_.insert(out_.end(), kGzip.wire.data(), kGzip.wire.data() + kGzip.len);
            remaining_ -= cost;
            ++fields_;
            return true;
        } else if (static_idx == 59 && value == "Accept-Encoding") [[likely]] {
            static const PreStatic kVaryAe = build_pre(59, "Accept-Encoding");
            out_.insert(out_.end(), kVaryAe.wire.data(), kVaryAe.wire.data() + kVaryAe.len);
            remaining_ -= cost;
            ++fields_;
            return true;
        }
    }

    if (!valid_response_value(value)) return false;
    if (static_idx == 23 || static_idx == 32 || static_idx == 49 || static_idx == 55) never_index = true;
    emit_int(out_, 4, never_index ? 0x10 : 0, static_idx);
    emit_value(out_, value, !never_index);
    remaining_ -= cost;
    ++fields_;
    return true;
}

namespace {

struct FixedCtWire {
    std::array<std::uint8_t, 56> wire{};
    std::uint8_t wire_len = 0;
    std::uint8_t list_bytes = 0;
};

const auto& fixed_ct_wire_table() {
    static const auto kTable = [] {
        std::array<FixedCtWire, kKnownContentTypes.size()> entries{};
        for (std::size_t i = 0; i < kKnownContentTypes.size(); ++i) {
            std::vector<std::uint8_t> tmp;
            emit_int(tmp, 4, 0, 31);
            emit_value(tmp, kKnownContentTypes[i], true);
            entries[i].wire_len = static_cast<std::uint8_t>(tmp.size());
            std::memcpy(entries[i].wire.data(), tmp.data(), tmp.size());
            entries[i].list_bytes = static_cast<std::uint8_t>(32 + 12 + kKnownContentTypes[i].size());
        }
        return entries;
    }();
    return kTable;
}

} // namespace

bool ResponseEncoder::append_content_type_known(KnownContentType kind) {
    const auto idx = static_cast<std::size_t>(kind);
    if (!started_ || fields_ >= MaxFields || idx >= kKnownContentTypes.size()) return false;
    const auto& entry = fixed_ct_wire_table()[idx];
    if (remaining_ < entry.list_bytes) return false;
    out_.insert(out_.end(), entry.wire.data(), entry.wire.data() + entry.wire_len);
    remaining_ -= entry.list_bytes;
    ++fields_;
    return true;
}

bool ResponseEncoder::append_content_type(std::string_view type) {
    if (!started_ || fields_ >= MaxFields) return false;
    const auto& table = fixed_ct_wire_table();
    for (std::size_t i = 0; i < kKnownContentTypes.size(); ++i) {
        if (type == kKnownContentTypes[i]) {
            const auto& entry = table[i];
            if (remaining_ < entry.list_bytes) return false;
            out_.insert(out_.end(), entry.wire.data(), entry.wire.data() + entry.wire_len);
            remaining_ -= entry.list_bytes;
            ++fields_;
            return true;
        }
    }
    return append_static_name(31, type);
}

bool ResponseEncoder::append_content_length(std::size_t size) {
    char digits[32];
    const auto [last, ec] = std::to_chars(digits, digits + sizeof(digits), size);
    if (ec != std::errc{}) return false;
    const std::size_t dlen = static_cast<std::size_t>(last - digits);
    constexpr std::size_t kNameLen = 14; // "content-length" (static idx 28)
    const std::size_t cost = 32 + kNameLen + dlen;
    if (!started_ || fields_ >= MaxFields || remaining_ < cost) return false;
    // Static index 28 (4-bit prefix): 0x0f, 28 - 15 = 13 (0x0d), then 7-bit string len (< 127) + ASCII digits.
    const std::size_t cur = out_.size();
    out_.resize(cur + 3 + dlen);
    std::uint8_t* w = out_.data() + cur;
    w[0] = 0x0fu;
    w[1] = 0x0du;
    w[2] = static_cast<std::uint8_t>(dlen);
    std::memcpy(w + 3, digits, dlen);
    remaining_ -= cost;
    ++fields_;
    return true;
}

bool ResponseEncoder::append_trace_id(std::string_view trace_id) {
    if (trace_id.size() != TraceIdHexLength) [[unlikely]] {
        return append_known_lower(TraceIdHeaderName, trace_id);
    }
    constexpr std::size_t cost = 32 + TraceIdHeaderName.size() + TraceIdHexLength;
    if (!started_ || fields_ >= MaxFields || remaining_ < cost) return false;

    constexpr std::size_t group_size = 8;
    constexpr unsigned valid_width_flag = 4;
    static_assert(TraceIdHexLength % group_size == 0);
    static_assert(std::ranges::all_of(TraceIdHexDigits, [](unsigned char c) {
        return (TraceIdHexCodes[c] & valid_width_flag) != 0;
    }));
    // Each store can write ahead into the next group's space or the spare word.
    constexpr auto prefix_size = TraceIdNamePrefix.size();
    std::array<std::uint8_t, prefix_size + 1 + TraceIdHexLength * 6 / 8 + sizeof(std::uint64_t)> field;
    auto* payload = field.data() + prefix_size + 1;
    auto* cursor = payload;
    std::uint64_t acc = 0;
    unsigned pending_bits = 0;
    for (std::size_t group = 0; group < TraceIdHexLength; group += group_size) {
        unsigned valid = valid_width_flag;
        for (std::size_t i = 0; i < group_size; ++i) {
            const auto packed = TraceIdHexCodes[static_cast<unsigned char>(trace_id[group + i])];
            const unsigned width = packed & 7u;
            valid &= packed;
            acc = (acc << width) | (packed >> 3u);
            pending_bits += width;
        }
        if (valid == 0) [[unlikely]] return append_known_lower(TraceIdHeaderName, trace_id);

        // The low bits hold at most seven carried bits followed by at most 48 fresh bits.
        auto word = acc << (64u - pending_bits);
        if constexpr (std::endian::native == std::endian::little) {
            word = std::byteswap(word);
        } else if constexpr (std::endian::native != std::endian::big) {
            return append_known_lower(TraceIdHeaderName, trace_id);
        }
        std::memcpy(cursor, &word, sizeof(word));
        cursor += pending_bits / 8u;
        pending_bits %= 8u;
    }
    if (pending_bits != 0) {
        const unsigned pad = 8u - pending_bits;
        *cursor++ = static_cast<std::uint8_t>((acc << pad) | ((1u << pad) - 1u));
    }
    const auto length = static_cast<std::size_t>(cursor - payload);
    std::memcpy(field.data(), TraceIdNamePrefix.data(), prefix_size);
    field[prefix_size] = static_cast<std::uint8_t>(0x80u | length);
    out_.insert(out_.end(), field.data(), cursor);
    remaining_ -= cost;
    ++fields_;
    return true;
}

bool ResponseEncoder::append_search_index_generation(std::string_view value) {
    constexpr std::size_t name_cost = 32 + SearchIndexGenerationHeaderName.size();
    if (!started_ || fields_ >= MaxFields || remaining_ < name_cost ||
        value.size() > remaining_ - name_cost || !valid_response_value(value)) return false;

    out_.insert(out_.end(), SearchIndexGenerationNamePrefix.begin(), SearchIndexGenerationNamePrefix.end());
    emit_value(out_, value);
    remaining_ -= name_cost + value.size();
    ++fields_;
    return true;
}

bool ResponseEncoder::append_public_article_media(std::string_view value) {
    constexpr std::size_t name_cost = 32 + PublicArticleMediaHeaderName.size();
    if (!started_ || fields_ >= MaxFields || remaining_ < name_cost ||
        value.size() > remaining_ - name_cost) return false;
    if (value == "1" || value == "0") [[likely]] {
        out_.insert(out_.end(), PublicArticleMediaNamePrefix.begin(), PublicArticleMediaNamePrefix.end());
        out_.push_back(1u);
        out_.push_back(static_cast<std::uint8_t>(value[0]));
        remaining_ -= name_cost + 1;
        ++fields_;
        return true;
    }
    if (!valid_response_value(value)) return false;
    out_.insert(out_.end(), PublicArticleMediaNamePrefix.begin(), PublicArticleMediaNamePrefix.end());
    emit_value(out_, value);
    remaining_ -= name_cost + value.size();
    ++fields_;
    return true;
}

bool ResponseEncoder::append_preencoded(std::span<const std::uint8_t> wire, std::size_t list_bytes) {
    if (!started_ || fields_ >= MaxFields || remaining_ < list_bytes) return false;
    out_.insert(out_.end(), wire.begin(), wire.end());
    remaining_ -= list_bytes;
    ++fields_;
    return true;
}

PreencodedHeader ResponseEncoder::preencode_known_lower(std::string_view lower_name, std::string_view value) {
    PreencodedHeader out{};
    if (lower_name.empty() || !valid_response_value(value)) return out;
    out.wire.reserve(lower_name.size() + value.size() + 8);
    ResponseEncoder enc(out.wire);
    if (!enc.begin(200)) return {};
    const std::size_t w0 = out.wire.size();
    const std::size_t l0 = enc.header_list_bytes();
    if (!enc.append_known_lower(lower_name, value)) return {};
    out.wire.erase(out.wire.begin(), out.wire.begin() + static_cast<std::ptrdiff_t>(w0));
    out.list_bytes = enc.header_list_bytes() - l0;
    return out;
}

bool ResponseEncoder::append_known_lower(std::string_view lower_name, std::string_view value, bool never_index) {
    if (!started_ || fields_ >= MaxFields || lower_name.empty() || remaining_ < 32 ||
        lower_name.size() > remaining_ - 32 || value.size() > remaining_ - 32 - lower_name.size()) return false;
    if (!valid_response_value(value)) return false;
    out_.push_back(never_index ? 0x10u : 0x00u);
    emit_lower_name(out_, lower_name, !never_index);
    emit_value(out_, value, !never_index);
    remaining_ -= 32 + lower_name.size() + value.size();
    ++fields_;
    return true;
}

bool ResponseEncoder::append_security_block(bool with_hsts, bool index_default_csp) {
    struct Block {
        std::vector<std::uint8_t> literal;
        std::vector<std::uint8_t> insert;
        std::vector<std::uint8_t> indexed;
        std::size_t list_bytes = 0;
    };
    static const auto blocks = [] {
        std::vector<std::uint8_t> tmp;
        ResponseEncoder enc(tmp);
        (void)enc.begin(200);
        const auto wire_start = static_cast<std::ptrdiff_t>(tmp.size());
        const std::size_t list_start = enc.header_list_bytes();
        (void)enc.append("x-content-type-options", "nosniff");
        (void)enc.append("x-frame-options", "DENY");
        (void)enc.append("referrer-policy", "same-origin");
        (void)enc.append("permissions-policy", "camera=(), microphone=(), geolocation=()");
        const auto csp_start = static_cast<std::ptrdiff_t>(tmp.size()) - wire_start;
        (void)enc.append(StaticCspName, StaticCspValue);
        const auto csp_end = static_cast<std::ptrdiff_t>(tmp.size()) - wire_start;

        const auto make_block = [&] {
            Block block;
            block.literal.assign(tmp.begin() + wire_start, tmp.end());
            block.insert = block.literal;
            block.insert[csp_start] = 0x40u; // Literal with incremental indexing and a literal name.
            block.indexed = block.literal;
            block.indexed[csp_start] = static_cast<std::uint8_t>(0x80u | StaticTable.size());
            block.indexed.erase(block.indexed.begin() + csp_start + 1, block.indexed.begin() + csp_end);
            block.list_bytes = enc.header_list_bytes() - list_start;
            return block;
        };
        auto plain = make_block();
        (void)enc.append_static_hsts();
        return std::array{std::move(plain), make_block()};
    }();
    const auto& block = blocks[with_hsts];
    const std::size_t field_count = with_hsts ? 6 : 5;
    if (!started_ || fields_ + field_count > MaxFields || remaining_ < block.list_bytes) return false;

    const bool use_slot = index_default_csp && csp_ && csp_->wire_capacity_ != 0;
    const auto& bytes = use_slot ? (csp_->present_ ? block.indexed : block.insert) : block.literal;
    out_.insert(out_.end(), bytes.begin(), bytes.end());
    if (use_slot) csp_->present_ = true;
    remaining_ -= block.list_bytes;
    fields_ += field_count;
    return true;
}

bool ResponseEncoder::append_static_security_headers(bool index_default_csp) {
    return append_security_block(false, index_default_csp);
}

bool ResponseEncoder::append_static_security_headers_with_hsts() {
    return append_security_block(true, true);
}

bool ResponseEncoder::append_static_hsts() {
    struct StaticHstsBlock {
        std::vector<std::uint8_t> bytes;
        std::size_t list_bytes = 0;
        StaticHstsBlock() {
            std::vector<std::uint8_t> tmp;
            ResponseEncoder enc(tmp);
            (void)enc.begin(200);
            const std::size_t wire_start = tmp.size();
            const std::size_t list_start = enc.header_list_bytes();
            (void)enc.append_static_name(56, "max-age=31536000; includeSubDomains");
            bytes.assign(tmp.begin() + static_cast<std::ptrdiff_t>(wire_start), tmp.end());
            list_bytes = enc.header_list_bytes() - list_start;
        }
    };
    static const StaticHstsBlock block;
    if (!started_ || fields_ + 1 > MaxFields || remaining_ < block.list_bytes) {
        return false;
    }
    out_.insert(out_.end(), block.bytes.begin(), block.bytes.end());
    remaining_ -= block.list_bytes;
    ++fields_;
    return true;
}

} // namespace fsus::http2::hpack
