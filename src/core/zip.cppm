export module fsus.zip;

import std;
import fsus.types;

export namespace fsus::zip {

[[nodiscard]] std::uint32_t crc32(std::span<const std::uint8_t> data, std::uint32_t seed = 0) noexcept;
[[nodiscard]] std::uint32_t adler32(std::span<const std::uint8_t> data) noexcept;

[[nodiscard]] std::vector<std::uint8_t> deflate_raw(std::span<const std::uint8_t> input, int level = 6);
[[nodiscard]] std::optional<std::vector<std::uint8_t>> inflate_raw(
    std::span<const std::uint8_t> compressed,
    std::size_t max_output_bytes = 64 * 1024 * 1024);

[[nodiscard]] std::vector<std::uint8_t> zlib_compress(std::span<const std::uint8_t> input, int level = 6);
[[nodiscard]] std::optional<std::vector<std::uint8_t>> zlib_decompress(
    std::span<const std::uint8_t> compressed,
    std::size_t max_output_bytes = 64 * 1024 * 1024);
// The ordinary inflater lazily reuses a thread-local buffer of this capacity.
inline constexpr std::size_t InflateScratchCapacity = 128 * 1024;

// Returns exclusive ownership of exactly the requested validated output bytes,
// or null on malformed input, checksum, size mismatch or output-limit violation.
// Large results retain the inflater's allocation; TLS storage never escapes.
[[nodiscard]] std::unique_ptr<const std::uint8_t[]> zlib_decompress_exact(
    std::span<const std::uint8_t> compressed,
    std::size_t expected_output_bytes,
    std::size_t max_output_bytes);

[[nodiscard]] std::vector<std::uint8_t> gzip_compress(std::span<const std::uint8_t> input, int level = 6);
// Uses the same LZ77 search and chooses the cheaper Huffman encoding for each bounded block.
[[nodiscard]] std::vector<std::uint8_t> gzip_compress_adaptive(std::span<const std::uint8_t> input, int level = 1);

inline constexpr std::size_t GzipStoredPrefixOffset = 10 + 5;
inline constexpr std::size_t GzipTrailerSize = 2 * sizeof(std::uint32_t);
// Emits one gzip member with a stored first block and an independent level-1 suffix.
// Returns empty when prefix_size is zero, reaches the end of input, or exceeds the stored block limit.
[[nodiscard]] std::vector<std::uint8_t> gzip_compress_adaptive_with_stored_prefix(
    std::span<const std::uint8_t> input, std::size_t prefix_size);

[[nodiscard]] std::optional<std::vector<std::uint8_t>> gzip_decompress(
    std::span<const std::uint8_t> compressed,
    std::size_t max_output_bytes = 64 * 1024 * 1024);

struct ZipEntry {
    std::string path;
    std::vector<std::uint8_t> data;
    bool store_uncompressed = false;
};

[[nodiscard]] std::vector<std::uint8_t> build_zip_archive(std::span<const ZipEntry> entries, int level = 1);
// Supply payload bytes in path order. A returned view must stay valid until
// the next call (it may refer to the cleared and reusable scratch buffer).
// Cancellation or refusal of actual output size returns no bytes, never a partial archive.
[[nodiscard]] std::vector<std::uint8_t> build_zip_archive_generated(
    std::span<const std::string> paths,
    const std::function<std::span<const std::uint8_t>(std::size_t, std::vector<std::uint8_t>&)>& read_entry,
    int level = 1,
    std::size_t output_reserve_hint = 0,
    std::stop_token stop = {},
    const std::function<bool(std::size_t)>& fits = {});
[[nodiscard]] std::optional<std::vector<ZipEntry>> read_zip_archive(
    std::span<const std::uint8_t> archive_bytes,
    std::size_t max_entries = 512,
    std::size_t max_total_uncompressed = 64 * 1024 * 1024);

} // namespace fsus::zip
