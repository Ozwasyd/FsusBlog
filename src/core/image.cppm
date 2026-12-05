export module fsus.image;

import std;
import fsus.types;

export namespace fsus::image {

enum class MediaFormat : std::int16_t {
    Png = 1,
    Jpeg = 2,
    Webp = 3,
};

inline constexpr std::size_t MaxImageBytes = 20 * 1024 * 1024;
inline constexpr int MaxDimension = 8192;
inline constexpr std::int64_t MaxPixels = 16LL * 1024 * 1024;

struct RgbaBitmap {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> pixels;
};

struct NormalizedMediaImage {
    std::string name;
    MediaFormat format = MediaFormat::Png;
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> bytes;
    std::array<std::uint8_t, 48> request_hash{};
    std::array<std::uint8_t, 48> content_hash{};
};

[[nodiscard]] std::string_view content_type_for(MediaFormat format) noexcept;
[[nodiscard]] MediaFormat validate_format_and_name(std::string_view name, std::string_view content_type, bool allow_webp);
[[nodiscard]] bool matches_published_magic(std::span<const std::uint8_t> bytes, MediaFormat format) noexcept;

[[nodiscard]] std::optional<RgbaBitmap> decode_png(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::vector<std::uint8_t> encode_png(const RgbaBitmap& bmp);

[[nodiscard]] std::optional<RgbaBitmap> decode_jpeg(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::vector<std::uint8_t> encode_jpeg_q90(const RgbaBitmap& bmp);

[[nodiscard]] std::optional<RgbaBitmap> decode_static_webp(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::vector<std::uint8_t> encode_lossless_webp(const RgbaBitmap& bmp);

[[nodiscard]] NormalizedMediaImage normalize_media_image(
    std::string_view name,
    MediaFormat format,
    std::span<const std::uint8_t> source_bytes);

} // namespace fsus::image
