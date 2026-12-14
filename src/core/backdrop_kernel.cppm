export module fsus.backdrop_kernel;

import std;
import fsus.types;
import fsus.json;

export namespace fsus::backdrop {

struct CompileStats {
    std::uint32_t byte_length = 0;
    std::uint32_t path_count = 0;
    std::uint32_t subpath_count = 0;
    std::uint32_t cubic_count = 0;
    std::uint32_t sample_count = 0;
};

struct CompileResult {
    std::int32_t status = 0; // 0 = OK, 1..12 = kernel error codes
    std::string error_code;
    std::string error_message;
    std::int32_t group_index = -1;
    std::int32_t segment_index = -1;
    std::string field;
    std::int32_t column = -1;
    std::vector<std::uint8_t> baked_pack;
    CompileStats stats;

    [[nodiscard]] bool ok() const noexcept { return status == 0; }
};

/// Deterministically compiles an article backdrop `source_json` (schema_version 1,
/// either `mode: "sculpt"` or `mode: "formula"`) into an `FBP1` v1 binary vector pack
/// using the exact freestanding C++23 kernel shared with the browser `wasm32` build.
[[nodiscard]] CompileResult compile_source_json(std::string_view source_json);

/// Low-level binary command compilation entry points (bit-identical with browser wasm32 ABI).
[[nodiscard]] CompileResult compile_sculpt_command(std::span<const std::uint8_t> bsc1_cmd);
[[nodiscard]] CompileResult compile_formula_command(std::span<const std::uint8_t> bfc1_cmd);

} // namespace fsus::backdrop
