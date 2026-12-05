export module fsus.cli;

import std;

export namespace fsus::cli {

// Entrypoint logic for offline maintenance CLI (plan, apply, verify, init-secrets, admin-identity, backup, publication-transparency, etc.)
[[nodiscard]] int run_cli(std::span<const std::string_view> args);

} // namespace fsus::cli

namespace fsus::cli {
int cmd_publication_canonical_verify_ext(std::span<const std::string_view> rest);
int cmd_publication_transparency_ext(std::span<const std::string_view> rest);
int cmd_extension_ext(std::span<const std::string_view> rest);
int cmd_comment_ext(std::span<const std::string_view> rest);
int cmd_article_public_media_ext(std::span<const std::string_view> rest);
int cmd_article_responsibility_ext(std::span<const std::string_view> rest);
int cmd_site_subscription_ext(std::span<const std::string_view> rest);
int cmd_notify_ext(std::span<const std::string_view> rest);
int cmd_backup_measure_ext(std::span<const std::string_view> rest);
int cmd_platform_plugin_render_ext(std::span<const std::string_view> rest);
int cmd_migrate_legacy_ext(std::span<const std::string_view> rest);
int cmd_keystore_ext(std::span<const std::string_view> rest);
} // namespace fsus::cli
