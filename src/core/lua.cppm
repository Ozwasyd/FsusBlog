export module fsus.lua;

import std;
import fsus.types;

export namespace fsus::lua {

inline constexpr std::size_t MaxLuaSourceBytes = 131072;
inline constexpr std::size_t MaxLuaInstructions = 150'000;
inline constexpr std::size_t MaxLuaMemoryBytes = 8 * 1024 * 1024;
inline constexpr std::size_t MaxLuaRecursionDepth = 64;

// Canonical V1 29 Plugin Hooks & 17 Capability Gates
[[nodiscard]] std::span<const std::string_view> v1_plugin_hooks() noexcept;
[[nodiscard]] std::span<const std::string_view> v1_plugin_capabilities() noexcept;
[[nodiscard]] bool is_valid_plugin_hook(std::string_view hook) noexcept;
[[nodiscard]] bool is_valid_plugin_capability(std::string_view cap) noexcept;

struct LuaHookRequest {
    std::string plugin_id;
    std::string source;
    std::string hook_name;
    std::string payload_json;
    std::string config_json = "{}";
    std::vector<std::string> capabilities;
    int timeout_ms = 100;
};

struct LuaHookResult {
    bool ok = false;
    std::string result_json;
    std::string error;
    std::size_t instructions_used = 0;
};

// Executes a sandboxed pure-std Lua 5.4 plugin script against a V1 hook with strict quotas
[[nodiscard]] LuaHookResult run_lua_plugin_hook(const LuaHookRequest& req);

// Executes standalone sandboxed Lua 5.4 expression/chunk returning stringified result (for self-tests & scripting)
[[nodiscard]] LuaHookResult eval_sandboxed_lua(std::string_view source, int timeout_ms = 100);

} // namespace fsus::lua
