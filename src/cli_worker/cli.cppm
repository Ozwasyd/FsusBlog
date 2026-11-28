export module fsus.cli;

import std;

export namespace fsus::cli {

// Entrypoint logic for offline maintenance CLI (plan, apply, verify, init-secrets, admin-identity, backup, publication-transparency, etc.)
[[nodiscard]] int run_cli(std::span<const std::string_view> args);

} // namespace fsus::cli
