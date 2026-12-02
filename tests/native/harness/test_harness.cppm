export module fsus.test;

import std;

export namespace fsus::test {

enum class Tier : std::uint8_t {
    Fast = 0,
    Full = 1,
    Soak = 2,
};

[[nodiscard]] constexpr std::string_view tier_name(Tier tier) noexcept {
    switch (tier) {
        case Tier::Fast: return "fast";
        case Tier::Full: return "full";
        case Tier::Soak: return "soak";
    }
    return "fast";
}

[[nodiscard]] inline std::optional<Tier> parse_tier_filter(std::string_view raw, bool& include_all) noexcept {
    include_all = false;
    if (raw == "fast") return Tier::Fast;
    if (raw == "full") return Tier::Full;
    if (raw == "soak") return Tier::Soak;
    if (raw == "all") {
        include_all = true;
        return Tier::Soak;
    }
    return std::nullopt;
}

class SkipException : public std::runtime_error {
public:
    explicit SkipException(std::string reason) : std::runtime_error(std::move(reason)) {}
};

class AssertionFailure : public std::runtime_error {
public:
    AssertionFailure(std::string message, std::string file, std::uint_least32_t line)
        : std::runtime_error(std::move(message)), file_(std::move(file)), line_(line) {}

    [[nodiscard]] std::string_view file() const noexcept { return file_; }
    [[nodiscard]] std::uint_least32_t line() const noexcept { return line_; }

private:
    std::string file_;
    std::uint_least32_t line_ = 0;
};

[[noreturn]] inline void skip(std::string_view reason) {
    throw SkipException(std::string(reason));
}

inline void require(
    bool cond,
    std::string_view msg,
    std::source_location loc = std::source_location::current()) {
    if (!cond) {
        throw AssertionFailure(
            std::format("ASSERTION FAILED at {}:{}: {}", loc.file_name(), loc.line(), msg),
            std::string(loc.file_name()),
            loc.line());
    }
}

inline void check(
    bool cond,
    std::string_view msg,
    std::source_location loc = std::source_location::current()) {
    require(cond, msg, loc);
}

[[nodiscard]] inline bool glob_match(std::string_view pattern, std::string_view text) noexcept {
    std::size_t pi = 0;
    std::size_t ti = 0;
    std::size_t star_p = std::string_view::npos;
    std::size_t star_t = 0;
    while (ti < text.size()) {
        if (pi < pattern.size() && (pattern[pi] == '?' || pattern[pi] == text[ti])) {
            ++pi;
            ++ti;
        } else if (pi < pattern.size() && pattern[pi] == '*') {
            star_p = pi++;
            star_t = ti;
        } else if (star_p != std::string_view::npos) {
            pi = star_p + 1;
            ti = ++star_t;
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '*') ++pi;
    return pi == pattern.size();
}

struct TestCase {
    std::string suite;
    std::string name;
    Tier tier = Tier::Fast;
    void (*fn)() = nullptr;
    std::size_t order = 0;

    [[nodiscard]] std::string full_name() const {
        return suite.empty() ? name : std::format("{}.{}", suite, name);
    }
};

struct RuntimeConfig {
    std::string pg_conn;
    bool strict_skip = false;
    bool require_h3_interop = false;
};

namespace detail {

inline std::vector<TestCase>& mutable_registry() {
    static std::vector<TestCase> cases;
    return cases;
}

inline RuntimeConfig& mutable_config() {
    static RuntimeConfig cfg;
    return cfg;
}

inline std::string xml_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char ch : s) {
        switch (ch) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:
                if (static_cast<unsigned char>(ch) < 0x20 && ch != '\n' && ch != '\r' && ch != '\t') {
                    out += '?';
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    return out;
}

} // namespace detail

[[nodiscard]] inline const std::vector<TestCase>& registry() noexcept {
    return detail::mutable_registry();
}

[[nodiscard]] inline std::string_view pg_conn_string() noexcept {
    return detail::mutable_config().pg_conn;
}

[[nodiscard]] inline bool strict_skip_enabled() noexcept {
    return detail::mutable_config().strict_skip;
}

[[nodiscard]] inline bool require_h3_interop() noexcept {
    return detail::mutable_config().require_h3_interop;
}

struct Registrar {
    Registrar(std::string_view suite, std::string_view name, Tier tier, void (*fn)()) {
        auto& reg = detail::mutable_registry();
        reg.push_back(TestCase{
            .suite = std::string(suite),
            .name = std::string(name),
            .tier = tier,
            .fn = fn,
            .order = reg.size(),
        });
    }
};

struct CaseOutcome {
    std::string suite;
    std::string name;
    std::string full_name;
    Tier tier = Tier::Fast;
    std::string status; // "passed", "failed", "skipped"
    std::string message;
    double elapsed_ms = 0.0;
};

inline void write_junit_xml(
    const std::filesystem::path& path,
    std::string_view suite_name,
    const std::vector<CaseOutcome>& results,
    double total_ms) {
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path());
    }
    std::size_t failures = 0;
    std::size_t skipped = 0;
    for (const auto& r : results) {
        if (r.status == "failed") ++failures;
        else if (r.status == "skipped") ++skipped;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error(std::format("Failed to open JUnit output path: {}", path.string()));
    }
    out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    out << std::format(
        "<testsuite name=\"{}\" tests=\"{}\" failures=\"{}\" skipped=\"{}\" time=\"{:.3f}\">\n",
        detail::xml_escape(suite_name), results.size(), failures, skipped, total_ms / 1000.0);
    for (const auto& r : results) {
        out << std::format(
            "  <testcase classname=\"{}\" name=\"{}\" time=\"{:.3f}\"",
            detail::xml_escape(r.suite.empty() ? suite_name : std::string_view(r.suite)),
            detail::xml_escape(r.name),
            r.elapsed_ms / 1000.0);
        if (r.status == "passed") {
            out << " />\n";
        } else if (r.status == "skipped") {
            out << std::format(">\n    <skipped message=\"{}\" />\n  </testcase>\n", detail::xml_escape(r.message));
        } else {
            out << std::format(
                ">\n    <failure message=\"{}\">{}</failure>\n  </testcase>\n",
                detail::xml_escape(r.message),
                detail::xml_escape(r.message));
        }
    }
    out << "</testsuite>\n";
}

inline int run_cli(int argc, char** argv, std::string_view banner) {
    bool list_only = false;
    bool fail_fast = false;
    bool include_all = false;
    Tier max_tier = Tier::Fast;
    std::vector<std::string> filters;
    std::string junit_path;

    auto& cfg = detail::mutable_config();
    cfg = RuntimeConfig{};

    auto print_usage = [&](std::ostream& os) {
        os << "Usage: " << (argc > 0 ? argv[0] : "fsusblog-test")
           << " [--list] [--tier fast|full|soak|all] [--filter GLOB]..."
           << " [--fail-fast] [--strict-skip] [--require-h3-interop]"
           << " [--pg-conn DSN] [--junit PATH]\n";
    };

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto need_val = [&](std::string_view flag) -> std::string {
            if (i + 1 >= argc) {
                throw std::runtime_error(std::format("Missing value for {}", flag));
            }
            return std::string(argv[++i]);
        };
        if (arg == "-h" || arg == "--help") {
            print_usage(std::cout);
            return 0;
        }
        if (arg == "--list") {
            list_only = true;
        } else if (arg == "--fail-fast") {
            fail_fast = true;
        } else if (arg == "--strict-skip") {
            cfg.strict_skip = true;
        } else if (arg == "--require-h3-interop") {
            cfg.require_h3_interop = true;
        } else if (arg == "--tier") {
            const auto val = need_val(arg);
            auto parsed = parse_tier_filter(val, include_all);
            if (!parsed) {
                std::cerr << "Invalid --tier value: " << val << " (expected fast|full|soak|all)\n";
                return 2;
            }
            max_tier = *parsed;
        } else if (arg.starts_with("--tier=")) {
            const auto val = arg.substr(7);
            auto parsed = parse_tier_filter(val, include_all);
            if (!parsed) {
                std::cerr << "Invalid --tier value: " << val << " (expected fast|full|soak|all)\n";
                return 2;
            }
            max_tier = *parsed;
        } else if (arg == "--filter") {
            filters.push_back(need_val(arg));
        } else if (arg.starts_with("--filter=")) {
            filters.emplace_back(arg.substr(9));
        } else if (arg == "--junit") {
            junit_path = need_val(arg);
        } else if (arg.starts_with("--junit=")) {
            junit_path = std::string(arg.substr(8));
        } else if (arg == "--pg-conn") {
            cfg.pg_conn = need_val(arg);
        } else if (arg.starts_with("--pg-conn=")) {
            cfg.pg_conn = std::string(arg.substr(10));
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            print_usage(std::cerr);
            return 2;
        }
    }

    std::vector<const TestCase*> selected;
    const auto& all_cases = registry();
    selected.reserve(all_cases.size());
    for (const auto& tc : all_cases) {
        if (!include_all && static_cast<std::uint8_t>(tc.tier) > static_cast<std::uint8_t>(max_tier)) {
            continue;
        }
        const auto full = tc.full_name();
        if (!filters.empty()) {
            bool matched = false;
            for (const auto& pat : filters) {
                if (glob_match(pat, full) || glob_match(pat, tc.name) || glob_match(pat, tc.suite)) {
                    matched = true;
                    break;
                }
            }
            if (!matched) continue;
        }
        selected.push_back(&tc);
    }

    std::ranges::sort(selected, [](const TestCase* a, const TestCase* b) {
        const auto fa = a->full_name();
        const auto fb = b->full_name();
        if (fa != fb) return fa < fb;
        return a->order < b->order;
    });

    if (list_only) {
        for (const auto* tc : selected) {
            std::cout << std::format("{}\t{}\n", tier_name(tc->tier), tc->full_name());
        }
        return 0;
    }

    if (selected.empty()) {
        std::cerr << "No tests matched selection";
        if (!filters.empty()) {
            std::cerr << " (filters:";
            for (const auto& f : filters) std::cerr << ' ' << f;
            std::cerr << ')';
        }
        std::cerr << ".\n";
        return 2;
    }

    std::cout << std::format("{} ({} test(s), tier={})\n",
                             banner, selected.size(), include_all ? "all" : tier_name(max_tier));

    const auto suite_t0 = std::chrono::steady_clock::now();
    std::vector<CaseOutcome> outcomes;
    outcomes.reserve(selected.size());
    std::size_t passed = 0;
    std::size_t failed = 0;
    std::size_t skipped = 0;

    for (const auto* tc : selected) {
        const auto full = tc->full_name();
        const auto t0 = std::chrono::steady_clock::now();
        CaseOutcome out{
            .suite = tc->suite,
            .name = tc->name,
            .full_name = full,
            .tier = tc->tier,
            .status = {},
            .message = {},
            .elapsed_ms = 0.0,
        };
        try {
            tc->fn();
            out.status = "passed";
            ++passed;
        } catch (const SkipException& ex) {
            if (cfg.strict_skip) {
                out.status = "failed";
                out.message = std::format("SKIPPED under --strict-skip: {}", ex.what());
                ++failed;
            } else {
                out.status = "skipped";
                out.message = ex.what();
                ++skipped;
            }
        } catch (const std::exception& ex) {
            out.status = "failed";
            out.message = ex.what();
            ++failed;
        } catch (...) {
            out.status = "failed";
            out.message = "Unknown non-std exception";
            ++failed;
        }
        const auto t1 = std::chrono::steady_clock::now();
        out.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

        if (out.status == "passed") {
            std::cout << std::format("  [PASS] {:<48} ({:.1f} ms)\n", full, out.elapsed_ms);
        } else if (out.status == "skipped") {
            std::cout << std::format("  [SKIP] {:<48} ({:.1f} ms) - {}\n", full, out.elapsed_ms, out.message);
        } else {
            std::cerr << std::format("  [FAIL] {:<48} ({:.1f} ms)\n         {}\n", full, out.elapsed_ms, out.message);
        }
        outcomes.push_back(std::move(out));
        if (fail_fast && failed > 0) break;
    }

    const double total_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - suite_t0).count();

    if (!junit_path.empty()) {
        write_junit_xml(junit_path, banner, outcomes, total_ms);
    }

    std::cout << std::format(
        "\nSummary: {} passed, {} failed, {} skipped ({:.1f} ms total)\n",
        passed, failed, skipped, total_ms);
    return failed == 0 ? 0 : 1;
}

} // namespace fsus::test
