export module fsus.js;

import std;
import fsus.types;

export namespace fsus::js {

inline constexpr std::size_t MaxMarkdownBytes = 1048576;
inline constexpr std::size_t MaxSourceBytes = 65536;
inline constexpr std::size_t MaxMemoryBytes = 8 * 1024 * 1024;
inline constexpr std::size_t MaxStatements = 50'000;
inline constexpr std::size_t MaxRecursionDepth = 32;
inline constexpr std::string_view PureRenderHook = "markdown.render.before";

struct PurePluginRequest {
    std::string id;
    std::string source;
    std::string markdown;
    int timeout_ms = 50;
};

[[nodiscard]] std::optional<std::string> run_pure_plugin(const PurePluginRequest& req);
[[nodiscard]] int execute_pure_plugin_stdio(std::span<const std::uint8_t> json_request_bytes, std::vector<std::uint8_t>& out_markdown);

struct JsHookRequest {
    std::string plugin_id;
    std::string source;
    std::string hook_name;
    std::string payload_json;
    std::string config_json = "{}";
    std::vector<std::string> capabilities;
    int timeout_ms = 100;
};

struct JsHookResult {
    bool ok = false;
    std::string result_json;
    std::string error;
};

// Executes an ES module V1 plugin against any of the 29 V1 hooks in the deterministic sandbox
[[nodiscard]] JsHookResult run_v1_plugin_hook(const JsHookRequest& req);

} // namespace fsus::js
