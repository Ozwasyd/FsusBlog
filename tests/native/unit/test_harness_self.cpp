import std;
import fsus.test;

namespace {

void test_glob_matching() {
    using fsus::test::glob_match;
    using fsus::test::require;

    require(glob_match("*", "http2.hpack"), "wildcard matches anything");
    require(glob_match("http2.*", "http2.hpack"), "prefix wildcard match");
    require(!glob_match("http2.*", "http3.qpack"), "prefix wildcard mismatch");
    require(glob_match("*quic*", "net.quic_handshake"), "infix wildcard match");
    require(glob_match("a?c", "abc"), "single-char ? match");
    require(!glob_match("a?c", "abbc"), "single-char ? mismatch");
    require(glob_match("exact", "exact"), "exact match");
    require(!glob_match("exact", "exact2"), "exact mismatch");
}

void test_assertion_captures_source_location() {
    using fsus::test::AssertionFailure;
    using fsus::test::require;

    bool caught = false;
    try {
        require(false, "deliberate failure");
    } catch (const AssertionFailure& ex) {
        caught = true;
        require(ex.line() > 0, "AssertionFailure captures non-zero source line");
        require(std::string_view(ex.what()).contains("deliberate failure"), "AssertionFailure includes message");
    }
    require(caught, "AssertionFailure was thrown");
}

void test_tier_parsing() {
    using fsus::test::Tier;
    using fsus::test::parse_tier_filter;
    using fsus::test::require;
    using fsus::test::tier_name;

    bool all = false;
    require(parse_tier_filter("fast", all) == Tier::Fast && !all, "parse fast");
    require(parse_tier_filter("full", all) == Tier::Full && !all, "parse full");
    require(parse_tier_filter("soak", all) == Tier::Soak && !all, "parse soak");
    require(parse_tier_filter("all", all) == Tier::Soak && all, "parse all");
    require(!parse_tier_filter("invalid", all).has_value(), "reject invalid tier");
    require(tier_name(Tier::Fast) == "fast" && tier_name(Tier::Full) == "full" && tier_name(Tier::Soak) == "soak",
            "tier_name strings");
}

const fsus::test::Registrar reg_glob{"harness", "glob_matching", fsus::test::Tier::Fast, test_glob_matching};
const fsus::test::Registrar reg_loc{"harness", "source_location", fsus::test::Tier::Fast, test_assertion_captures_source_location};
const fsus::test::Registrar reg_tier{"harness", "tier_parsing", fsus::test::Tier::Fast, test_tier_parsing};

} // namespace
