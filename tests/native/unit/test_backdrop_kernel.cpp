import std;
import fsus.types;
import fsus.crypto;
import fsus.contracts;
import fsus.backdrop_kernel;
import fsus.test;

using namespace fsus;
using fsus::test::check;
using fsus::test::require;

namespace {

std::string bytes_to_hex(std::span<const std::uint8_t> data) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (std::uint8_t b : data) {
        out.push_back(kHex[b >> 4u]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

void test_backdrop_sculpt_native() {
    // 1. All 4 base skeletons compile natively into valid FBP1 v1 packs and render SVG cleanly
    const char* skeletons[4] = {"dual-vertical", "dual-arc", "right-wing", "diagonal-rain"};
    for (const char* skel : skeletons) {
        const std::string src = std::string(
            R"({"schema_version":1,"mode":"sculpt","tone":"neutral","intensity":0.92,"tolerance":0.65,"mobileViewBox":[1040,120,520,420],"groups":[],"sculpt":{"skeleton":")") +
            skel +
            R"(","linesPerWing":9,"wingWidth":185,"wingMargin":95,"spacing":"even","fade":"center-solid","mirrorDefault":true,"ops":[]}})";
        const auto res = backdrop::compile_source_json(src);
        require(res.ok(), std::string("Native sculpt skeleton failed: ") + skel + " (" + res.error_code + ")");
        const auto meta = contracts::validate_backdrop_pack(res.baked_pack);
        const std::uint16_t expected = std::string_view(skel) == "right-wing" ? 9u : 18u;
        check(meta.path_count == expected, "Native sculpt path count matches skeleton");
        const auto html = contracts::render_backdrop_svg_html(res.baked_pack, false);
        check(html.find("data-fsus-article-backdrop") != std::string::npos, "Native sculpt SVG renders cleanly");
    }

    // 2. Sculpt Push + Pinch + Fold (C^0) + Slice (C^-1) + Ripple + Void + Mirror
    const std::string rich_sculpt = R"({
      "schema_version": 1,
      "mode": "sculpt",
      "tone": "academic-blue",
      "intensity": 0.92,
      "tolerance": 0.65,
      "mobileViewBox": [1040, 120, 520, 420],
      "groups": [],
      "sculpt": {
        "skeleton": "dual-vertical",
        "linesPerWing": 9,
        "wingWidth": 185,
        "wingMargin": 95,
        "spacing": "inner-dense",
        "fade": "center-solid",
        "mirrorDefault": true,
        "ops": [
          {"kind":"push","points":[{"x":128,"y":240},{"x":200,"y":280},{"x":272,"y":320}],"radius":135,"strength":0.8,"mirror":true},
          {"kind":"pinch","points":[{"x":185,"y":410}],"radius":130,"strength":0.7,"mirror":true},
          {"kind":"fold","x1":80,"y1":460,"x2":336,"y2":520,"shiftX":92,"shiftY":8,"span":168,"reach":162,"mirror":true},
          {"kind":"slice","x1":80,"y1":680,"x2":352,"y2":700,"shiftX":104,"shiftY":2,"gap":20,"reach":155,"mirror":true},
          {"kind":"ripple","points":[{"x":140,"y":760},{"x":240,"y":820}],"radius":120,"amplitude":22,"wavelength":95,"mirror":true},
          {"kind":"void","points":[{"x":185,"y":900}],"radius":55,"mirror":true}
        ]
      }
    })";
    const auto r1 = backdrop::compile_source_json(rich_sculpt);
    const auto r2 = backdrop::compile_source_json(rich_sculpt);
    require(r1.ok() && r2.ok(), "Native rich sculpt compile succeeded");
    check(r1.baked_pack == r2.baked_pack, "Native sculpt compile is strictly deterministic");
    const auto rich_sha = bytes_to_hex(crypto::Sha384::hash(r1.baked_pack));
    check(
        rich_sha == "c806136f5bea9163daf1f190da529ec3be101e2e412ae2fe46d5f51272a53689b1766a4d9127852b6a0c63ee73d9d403",
        "Native C++23 sculpt SHA-384 matches browser wasm32 bit-for-bit: " + rich_sha
    );
    const auto m1 = contracts::validate_backdrop_pack(r1.baked_pack);
    check(m1.tone == 1u && m1.path_count == 18u && m1.subpath_count >= 36u, "Mirrored C^-1 slice produces >=36 disjoint subpaths");
    check(r1.baked_pack.size() <= 5120u, "Rich sculpt pack fits <= 5120 B");

    // 3. Heavy 40-beam stress sculpt stays cleanly inside 5120 B via adaptive RDP/tolerance
    std::string ops_json = "[";
    for (int i = 0; i < 8; ++i) {
        if (i > 0) ops_json += ",";
        ops_json += R"({"kind":"push","points":[{"x":100,"y":)" + std::to_string(120 + i * 95) +
            R"(},{"x":230,"y":)" + std::to_string(160 + i * 95) + R"(}],"radius":145,"strength":0.75,"mirror":true})";
    }
    ops_json += R"(,{"kind":"fold","x1":50,"y1":310,"x2":340,"y2":390,"shiftX":110,"shiftY":10,"span":175,"reach":168,"mirror":true})";
    ops_json += R"(,{"kind":"slice","x1":50,"y1":630,"x2":340,"y2":655,"shiftX":115,"shiftY":4,"gap":20,"reach":160,"mirror":true})";
    ops_json += "]";
    const std::string stress_sculpt =
        R"({"schema_version":1,"mode":"sculpt","tone":"neutral","intensity":0.95,"tolerance":0.65,"mobileViewBox":[1040,120,520,420],"groups":[],"sculpt":{"skeleton":"dual-arc","linesPerWing":20,"wingWidth":185,"wingMargin":95,"spacing":"even","fade":"center-solid","mirrorDefault":true,"ops":)" +
        ops_json + "}}";
    const auto stress_res = backdrop::compile_source_json(stress_sculpt);
    require(stress_res.ok(), "40-beam stress sculpt compiles natively within 5KB budget: " + stress_res.error_code);
    const auto sm = contracts::validate_backdrop_pack(stress_res.baked_pack);
    check(sm.path_count == 40u && stress_res.baked_pack.size() <= 5120u, "40-beam stress sculpt validates cleanly");

    std::cout << "  [PASS] Native C++23 Backdrop Sculpt Kernel (4 skeletons, 6 tools, determinism, 40-beam stress)\n";
}

void test_backdrop_formula_native() {
    // 1. C^0 sharp exact weld vertex (320, 500) in single subpath
    const std::string sharp_src = R"({
      "schema_version": 1,
      "tone": "neutral",
      "intensity": 1.0,
      "tolerance": 0.45,
      "mobileViewBox": [1040, 120, 520, 420],
      "groups": [{
        "id": "g1", "label": "Sharp Weld", "beamCount": 1, "frame": "screen", "opacityExpr": "1",
        "anchors": [{"x":200,"y":0},{"x":200,"y":1000}],
        "boundaries": [{"t":0.5,"join":"sharp","smoothDelta":0.04}],
        "segments": [
          {"empty":false,"dx":"120 * s","dy":"0"},
          {"empty":false,"dx":"500 - 120 * s","dy":"0"}
        ]
      }]
    })";
    const auto sharp_res = backdrop::compile_source_json(sharp_src);
    require(sharp_res.ok(), "Formula C^0 sharp compile succeeded");
    const auto sharp_meta = contracts::validate_backdrop_pack(sharp_res.baked_pack);
    check(sharp_meta.path_count == 1u && sharp_meta.subpath_count == 1u, "C^0 sharp stays welded in 1 subpath");
    const auto sharp_svg = contracts::render_backdrop_svg_html(sharp_res.baked_pack, false);
    check(sharp_svg.find("320 500") != std::string::npos, "C^0 sharp hits exact (320, 500) vertex");

    // 2. C^-1 jump + C^2 smooth + noise2d/fbm2d + spine normal frame
    const std::string smooth_src = R"JSON({
      "schema_version": 1,
      "tone": "academic-blue",
      "intensity": 0.95,
      "tolerance": 0.55,
      "mobileViewBox": [1040, 180, 540, 430],
      "groups": [{
        "id": "g1", "label": "Laminar", "beamCount": 8, "frame": "spine",
        "opacityExpr": "0.42 + 0.58 * pow(1 - abs(v), 1.25)",
        "anchors": [{"x":195,"y":40},{"x":155,"y":310},{"x":210,"y":610},{"x":175,"y":960}],
        "boundaries": [
          {"t":0.42,"join":"smooth","smoothDelta":0.08},
          {"t":0.76,"join":"jump","smoothDelta":0.04}
        ],
        "segments": [
          {"empty":false,"dx":"v * (65 + 42 * s) + 24 * sin(s * pi * 3 + v * 1.4)","dy":"0"},
          {"empty":false,"dx":"v * (107 - 30 * s) + 18 * fbm2d(t * 3, v * 1.5, 3)","dy":"0"},
          {"empty":false,"dx":"-40 + v * 72","dy":"0"}
        ]
      }]
    })JSON";
    const auto smooth_res = backdrop::compile_source_json(smooth_src);
    require(smooth_res.ok(), "Formula C^2/C^-1 + spine + fbm2d compile succeeded");
    const auto smooth_sha = bytes_to_hex(crypto::Sha384::hash(smooth_res.baked_pack));
    check(
        smooth_sha == "6c15a1669c55d2beac4e04642be01666444fb55bf841a99b00062cb4aa6ea5829eea13b81bdbf0e353b370263bf31a66",
        "Native C++23 formula SHA-384 matches browser wasm32 bit-for-bit: " + smooth_sha
    );
    const auto sm = contracts::validate_backdrop_pack(smooth_res.baked_pack);
    check(sm.tone == 1u && sm.path_count == 8u && sm.subpath_count == 16u, "8 beams x 2 jump subpaths = 16 subpaths");

    // 3. Exact fail-closed AST & runtime error codes
    auto expect_err = [](std::string_view dx_expr, std::string_view expected_code) {
        const std::string j = std::string(
            R"({"schema_version":1,"tone":"neutral","intensity":1,"tolerance":0.5,"mobileViewBox":[1040,120,520,420],"groups":[{"id":"g1","label":"E","beamCount":1,"frame":"screen","opacityExpr":"1","anchors":[{"x":200,"y":0},{"x":200,"y":1000}],"boundaries":[],"segments":[{"empty":false,"dx":")") +
            std::string(dx_expr) + R"(","dy":"0"}]}]})";
        const auto r = backdrop::compile_source_json(j);
        check(!r.ok() && r.error_code == expected_code,
              std::string("Expected ") + std::string(expected_code) + " for " + std::string(dx_expr) + ", got " + r.error_code);
    };
    expect_err("sin(t +", "SYNTAX_ERROR");
    expect_err("window", "UNKNOWN_IDENT");
    expect_err("eval(1)", "UNKNOWN_FUNC");
    expect_err("sin(1, 2)", "BAD_ARITY");
    expect_err("1 / 0", "DIV_BY_ZERO");
    expect_err("sqrt(-1)", "NON_FINITE_VALUE");
    expect_err("exp(1000)", "NON_FINITE_VALUE");

    // Empty geometry error
    const std::string empty_src = R"({"schema_version":1,"tone":"neutral","intensity":1,"tolerance":0.5,"mobileViewBox":[1040,120,520,420],"groups":[{"id":"g1","label":"E","beamCount":1,"frame":"screen","opacityExpr":"1","anchors":[{"x":200,"y":0},{"x":200,"y":1000}],"boundaries":[],"segments":[{"empty":true,"dx":"0","dy":"0"}]}]})";
    const auto empty_res = backdrop::compile_source_json(empty_src);
    check(!empty_res.ok() && empty_res.error_code == "EMPTY_GEOMETRY", "Empty segments yield EMPTY_GEOMETRY");

    std::cout << "  [PASS] Native C++23 Backdrop Formula AST & Piecewise Kernel (C^-1/C^0/C^2 + safety error codes)\n";
}

const fsus::test::Registrar reg_backdrop_sculpt{"backdrop", "sculpt_kernel_native", fsus::test::Tier::Fast, test_backdrop_sculpt_native};
const fsus::test::Registrar reg_backdrop_formula{"backdrop", "formula_kernel_native", fsus::test::Tier::Fast, test_backdrop_formula_native};

} // namespace
