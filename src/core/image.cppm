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

enum class UploadAssemblyFailure : std::uint8_t {
    None = 0,
    InvalidManifestLength,
    MissingPart,
    SizeOverrun,
};

template <class Alloc = std::allocator<std::uint8_t>>
class BasicResumableUploadAssembler {
public:
    explicit BasicResumableUploadAssembler(
        std::size_t max_bytes = MaxImageBytes,
        const Alloc& alloc = Alloc{}) noexcept
        : max_bytes_(max_bytes), buffer_(alloc) {}

    // Validate the declared manifest length before reserving one exact-sized buffer.
    [[nodiscard]] bool begin(std::int64_t declared_length) {
        if (declared_length <= 0 || static_cast<std::uint64_t>(declared_length) > max_bytes_) {
            failure_ = UploadAssemblyFailure::InvalidManifestLength;
            accepting_ = false;
            return false;
        }
        expected_length_ = static_cast<std::size_t>(declared_length);
        expected_part_ = 0;
        bytes_copied_ = 0;
        failure_ = UploadAssemblyFailure::None;
        buffer_.clear();
        buffer_.reserve(expected_length_);
        accepting_ = true;
        return true;
    }

    // Validate consecutive part number and remaining capacity BEFORE copying from the borrowed span.
    [[nodiscard]] bool append_part(std::int32_t part_no, std::span<const std::uint8_t> chunk) {
        if (!accepting_) return false;
        if (part_no != expected_part_) {
            failure_ = UploadAssemblyFailure::MissingPart;
            accepting_ = false;
            return false;
        }
        const std::size_t remaining = expected_length_ - buffer_.size();
        if (chunk.size() > remaining) {
            failure_ = UploadAssemblyFailure::SizeOverrun;
            accepting_ = false;
            return false;
        }
        if (!chunk.empty()) {
            buffer_.insert(buffer_.end(), chunk.begin(), chunk.end());
            bytes_copied_ += chunk.size();
        }
        ++expected_part_;
        return true;
    }

    // Direct zero-temporary decoding for PostgreSQL hex-encoded bytea (\x...) on cold statements.
    // Returns std::nullopt when the text is not valid \x hex so the caller can fall back to PgRowView::as_bytes().
    [[nodiscard]] std::optional<bool> append_pg_bytea_hex_part(std::int32_t part_no, std::string_view text) {
        if (!accepting_) return false;
        if (text.size() < 2 || text[0] != '\\' || text[1] != 'x' || ((text.size() - 2) & 1u) != 0) {
            return std::nullopt;
        }
        auto hex_nibble = [](char ch) noexcept -> int {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
            if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
            return -1;
        };
        const std::size_t decoded_len = (text.size() - 2) / 2;
        if (part_no != expected_part_) {
            failure_ = UploadAssemblyFailure::MissingPart;
            accepting_ = false;
            return false;
        }
        const std::size_t remaining = expected_length_ - buffer_.size();
        if (decoded_len > remaining) {
            failure_ = UploadAssemblyFailure::SizeOverrun;
            accepting_ = false;
            return false;
        }
        const std::size_t old_size = buffer_.size();
        for (std::size_t i = 2; i < text.size(); i += 2) {
            const int hi = hex_nibble(text[i]);
            const int lo = hex_nibble(text[i + 1]);
            if (hi < 0 || lo < 0) {
                buffer_.resize(old_size);
                return std::nullopt;
            }
            buffer_.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
        }
        bytes_copied_ += decoded_len;
        ++expected_part_;
        return true;
    }

    void reset() noexcept {
        std::vector<std::uint8_t, Alloc>(buffer_.get_allocator()).swap(buffer_);
        accepting_ = false;
    }

    [[nodiscard]] bool accepting() const noexcept { return accepting_; }
    [[nodiscard]] UploadAssemblyFailure failure() const noexcept { return failure_; }
    [[nodiscard]] std::size_t expected_length() const noexcept { return expected_length_; }
    [[nodiscard]] std::size_t bytes_copied() const noexcept { return bytes_copied_; }
    [[nodiscard]] const std::vector<std::uint8_t, Alloc>& bytes() const noexcept { return buffer_; }

private:
    std::size_t max_bytes_ = MaxImageBytes;
    std::size_t expected_length_ = 0;
    std::int32_t expected_part_ = 0;
    std::size_t bytes_copied_ = 0;
    UploadAssemblyFailure failure_ = UploadAssemblyFailure::None;
    bool accepting_ = false;
    std::vector<std::uint8_t, Alloc> buffer_;
};

using ResumableUploadAssembler = BasicResumableUploadAssembler<>;

} // namespace fsus::image
