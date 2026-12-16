module;

#include "../../wasm/backdrop_kernel.hpp"

module fsus.backdrop_kernel;

import std;
import fsus.types;
import fsus.json;

namespace fsus::backdrop {

namespace {

namespace bk = fsus_backdrop_kernel;

void push_u8(std::vector<std::uint8_t>& out, std::uint8_t v) {
    out.push_back(v);
}

void push_u16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}

void push_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

void push_f32(std::vector<std::uint8_t>& out, double dv) {
    const float f = static_cast<float>(dv);
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    push_u32(out, bits);
}

void push_str(std::vector<std::uint8_t>& out, std::string_view sv) {
    out.insert(out.end(), sv.begin(), sv.end());
}

std::string_view status_to_code(std::int32_t s) noexcept {
    switch (s) {
        case bk::STATUS_OK: return "";
        case bk::STATUS_SYNTAX_ERROR: return "SYNTAX_ERROR";
        case bk::STATUS_UNKNOWN_IDENT: return "UNKNOWN_IDENT";
        case bk::STATUS_UNKNOWN_FUNC: return "UNKNOWN_FUNC";
        case bk::STATUS_BAD_ARITY: return "BAD_ARITY";
        case bk::STATUS_EXPR_TOO_COMPLEX: return "EXPR_TOO_COMPLEX";
        case bk::STATUS_DIV_BY_ZERO: return "DIV_BY_ZERO";
        case bk::STATUS_NON_FINITE_VALUE: return "NON_FINITE_VALUE";
        case bk::STATUS_EMPTY_GEOMETRY: return "EMPTY_GEOMETRY";
        case bk::STATUS_BUDGET_EXCEEDED: return "BUDGET_EXCEEDED";
        case bk::STATUS_PACK_TOO_LARGE: return "PACK_TOO_LARGE";
        case bk::STATUS_TIMEOUT: return "TIMEOUT";
        default: return "INVALID_SOURCE";
    }
}

std::string_view field_to_name(std::int32_t f) noexcept {
    switch (f) {
        case bk::FIELD_DX: return "dx";
        case bk::FIELD_DY: return "dy";
        case bk::FIELD_OPACITY: return "opacityExpr";
        default: return "";
    }
}

CompileResult finalize_result(const bk::KernelMeta& meta, std::span<const std::uint8_t> out_buf) {
    CompileResult r;
    r.status = meta.status;
    r.group_index = meta.group_index;
    r.segment_index = meta.segment_index;
    r.field = std::string(field_to_name(meta.field_id));
    r.column = meta.column;
    if (meta.status == bk::STATUS_OK) {
        r.baked_pack.assign(out_buf.begin(), out_buf.begin() + static_cast<std::ptrdiff_t>(meta.byte_length));
        r.stats = {meta.byte_length, meta.path_count, meta.subpath_count, meta.cubic_count, meta.sample_count};
    } else {
        r.error_code = std::string(status_to_code(meta.status));
        r.error_message = "Backdrop compilation failed (" + r.error_code + ").";
    }
    return r;
}

bk::BackdropWorkspace& tls_backdrop_workspace() {
    thread_local std::unique_ptr<bk::BackdropWorkspace> ws;
    if (!ws) [[unlikely]] ws = std::make_unique<bk::BackdropWorkspace>();
    return *ws;
}

double clamp_d(double v, double lo, double hi) noexcept {
    if (!std::isfinite(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}

void parse_mobile_viewbox(const json::Value& root, std::uint16_t& vx, std::uint16_t& vy, std::uint16_t& vw, std::uint16_t& vh) {
    vx = 1040; vy = 120; vw = 520; vh = 420;
    const auto* mv = root.find("mobileViewBox");
    if (!mv || !mv->is_array()) return;
    const auto& arr = mv->as_array();
    if (arr.size() != 4) return;
    for (const auto& item : arr) {
        if (!item.is_number() || !std::isfinite(item.as_f64())) return;
    }
    const double rw = std::round(clamp_d(arr[2].as_f64(), 80.0, 1600.0));
    const double rh = std::round(clamp_d(arr[3].as_f64(), 80.0, 1000.0));
    const double rx = std::round(clamp_d(arr[0].as_f64(), 0.0, 1600.0 - rw));
    const double ry = std::round(clamp_d(arr[1].as_f64(), 0.0, 1000.0 - rh));
    vx = static_cast<std::uint16_t>(rx);
    vy = static_cast<std::uint16_t>(ry);
    vw = static_cast<std::uint16_t>(rw);
    vh = static_cast<std::uint16_t>(rh);
}

bool encode_sculpt_json(const json::Value& root, std::vector<std::uint8_t>& cmd) {
    const auto* sc = root.find("sculpt");
    if (!sc || !sc->is_object()) return false;

    const std::string_view skel_s = sc->str_or("skeleton", "dual-vertical");
    std::uint8_t skel = 0;
    if (skel_s == "dual-arc") skel = 1;
    else if (skel_s == "right-wing") skel = 2;
    else if (skel_s == "diagonal-rain") skel = 3;

    const std::string_view sp_s = sc->str_or("spacing", "even");
    std::uint8_t spacing = 0;
    if (sp_s == "inner-dense") spacing = 1;
    else if (sp_s == "outer-dense") spacing = 2;
    else if (sp_s == "center-dense") spacing = 3;

    const std::string_view fd_s = sc->str_or("fade", "center-solid");
    std::uint8_t fade = 0;
    if (fd_s == "inner-fade") fade = 1;
    else if (fd_s == "outer-fade") fade = 2;
    else if (fd_s == "uniform") fade = 3;

    const std::uint8_t tone = root.str_or("tone", "neutral") == "academic-blue" ? 1u : 0u;
    const double intensity = clamp_d(root.f64_or("intensity", 1.0), 0.3, 1.0);
    const double tolerance = clamp_d(root.f64_or("tolerance", 0.65), 0.2, 4.0);
    std::uint16_t mvx, mvy, mvw, mvh;
    parse_mobile_viewbox(root, mvx, mvy, mvw, mvh);

    const std::uint8_t lines = static_cast<std::uint8_t>(std::round(clamp_d(sc->f64_or("linesPerWing", 9.0), 3.0, 24.0)));
    const double wing_w = std::round(clamp_d(sc->f64_or("wingWidth", 185.0), 60.0, 320.0));
    const double wing_m = std::round(clamp_d(sc->f64_or("wingMargin", 95.0), 30.0, 260.0));
    const std::uint8_t mirror_def = sc->bool_or("mirrorDefault", true) ? 1u : 0u;

    std::vector<std::uint8_t> ops_buf;
    std::uint16_t op_count = 0;
    if (const auto* raw_ops = sc->find("ops"); raw_ops && raw_ops->is_array()) {
        const auto& arr = raw_ops->as_array();
        const std::size_t lim = std::min<std::size_t>(arr.size(), bk::MAX_SCULPT_OPS);
        for (std::size_t i = 0; i < lim; ++i) {
            const auto& op = arr[i];
            if (!op.is_object()) continue;
            const std::string_view kind_s = op.str_or("kind", "");
            const std::uint8_t mirror = op.bool_or("mirror", false) ? 1u : 0u;

            auto read_pts = [&](std::vector<std::pair<double, double>>& pts) -> bool {
                const auto* pa = op.find("points");
                if (!pa || !pa->is_array()) return false;
                const auto& a = pa->as_array();
                if (a.empty() || a.size() > bk::MAX_SCULPT_STROKE_PTS) return false;
                pts.reserve(a.size());
                for (const auto& item : a) {
                    if (!item.is_object()) return false;
                    const auto* xv = item.find("x");
                    const auto* yv = item.find("y");
                    if (!xv || !yv || !xv->is_number() || !yv->is_number()) return false;
                    const double x = xv->as_f64(), y = yv->as_f64();
                    if (!std::isfinite(x) || !std::isfinite(y)) return false;
                    pts.emplace_back(
                        std::round(clamp_d(x, -160.0, 1760.0) * 10.0) / 10.0,
                        std::round(clamp_d(y, -100.0, 1100.0) * 10.0) / 10.0
                    );
                }
                return true;
            };

            if (kind_s == "push") {
                std::vector<std::pair<double, double>> pts;
                if (!read_pts(pts) || pts.size() < 2) continue;
                push_u8(ops_buf, 0u);
                push_u8(ops_buf, mirror);
                push_u16(ops_buf, static_cast<std::uint16_t>(pts.size()));
                push_f32(ops_buf, std::round(clamp_d(op.f64_or("radius", 130.0), 30.0, 360.0)));
                push_f32(ops_buf, std::round(clamp_d(op.f64_or("strength", 0.75), 0.1, 1.5) * 100.0) / 100.0);
                for (const auto& [x, y] : pts) { push_f32(ops_buf, x); push_f32(ops_buf, y); }
                ++op_count;
            } else if (kind_s == "pinch") {
                std::vector<std::pair<double, double>> pts;
                if (!read_pts(pts)) continue;
                push_u8(ops_buf, 1u);
                push_u8(ops_buf, mirror);
                push_u16(ops_buf, static_cast<std::uint16_t>(pts.size()));
                push_f32(ops_buf, std::round(clamp_d(op.f64_or("radius", 140.0), 30.0, 360.0)));
                push_f32(ops_buf, std::round(clamp_d(op.f64_or("strength", 0.7), -1.2, 1.2) * 100.0) / 100.0);
                for (const auto& [x, y] : pts) { push_f32(ops_buf, x); push_f32(ops_buf, y); }
                ++op_count;
            } else if (kind_s == "fold" || kind_s == "slice") {
                const auto* x1 = op.find("x1"); const auto* y1 = op.find("y1");
                const auto* x2 = op.find("x2"); const auto* y2 = op.find("y2");
                if (!x1 || !y1 || !x2 || !y2 || !x1->is_number() || !y1->is_number() || !x2->is_number() || !y2->is_number()) continue;
                const bool is_fold = (kind_s == "fold");
                push_u8(ops_buf, is_fold ? 2u : 3u);
                push_u8(ops_buf, mirror);
                push_u16(ops_buf, 0u);
                push_f32(ops_buf, std::round(clamp_d(x1->as_f64(), -160.0, 1760.0) * 10.0) / 10.0);
                push_f32(ops_buf, std::round(clamp_d(y1->as_f64(), -100.0, 1100.0) * 10.0) / 10.0);
                push_f32(ops_buf, std::round(clamp_d(x2->as_f64(), -160.0, 1760.0) * 10.0) / 10.0);
                push_f32(ops_buf, std::round(clamp_d(y2->as_f64(), -100.0, 1100.0) * 10.0) / 10.0);
                push_f32(ops_buf, std::round(clamp_d(op.f64_or("shiftX", is_fold ? 60.0 : 56.0), -220.0, 220.0) * 10.0) / 10.0);
                push_f32(ops_buf, std::round(clamp_d(op.f64_or("shiftY", 0.0), -120.0, 120.0) * 10.0) / 10.0);
                push_f32(ops_buf, is_fold
                    ? std::round(clamp_d(op.f64_or("span", 170.0), 50.0, 420.0))
                    : std::round(clamp_d(op.f64_or("gap", 16.0), 0.0, 48.0)));
                push_f32(ops_buf, std::round(clamp_d(op.f64_or("reach", 160.0), 40.0, 460.0)));
                ++op_count;
            } else if (kind_s == "ripple") {
                std::vector<std::pair<double, double>> pts;
                if (!read_pts(pts)) continue;
                push_u8(ops_buf, 4u);
                push_u8(ops_buf, mirror);
                push_u16(ops_buf, static_cast<std::uint16_t>(pts.size()));
                push_f32(ops_buf, std::round(clamp_d(op.f64_or("radius", 130.0), 35.0, 340.0)));
                push_f32(ops_buf, std::round(clamp_d(op.f64_or("amplitude", 24.0), 4.0, 80.0) * 10.0) / 10.0);
                push_f32(ops_buf, std::round(clamp_d(op.f64_or("wavelength", 110.0), 36.0, 260.0)));
                for (const auto& [x, y] : pts) { push_f32(ops_buf, x); push_f32(ops_buf, y); }
                ++op_count;
            } else if (kind_s == "void") {
                std::vector<std::pair<double, double>> pts;
                if (!read_pts(pts)) continue;
                push_u8(ops_buf, 5u);
                push_u8(ops_buf, mirror);
                push_u16(ops_buf, static_cast<std::uint16_t>(pts.size()));
                push_f32(ops_buf, std::round(clamp_d(op.f64_or("radius", 72.0), 20.0, 240.0)));
                for (const auto& [x, y] : pts) { push_f32(ops_buf, x); push_f32(ops_buf, y); }
                ++op_count;
            }
        }
    }

    cmd.clear();
    cmd.reserve(36u + ops_buf.size());
    push_u32(cmd, bk::BSC1_MAGIC);
    push_u8(cmd, skel);
    push_u8(cmd, lines);
    push_u8(cmd, spacing);
    push_u8(cmd, fade);
    push_u8(cmd, tone);
    push_u8(cmd, mirror_def);
    push_u16(cmd, op_count);
    push_f32(cmd, wing_w);
    push_f32(cmd, wing_m);
    push_f32(cmd, intensity);
    push_f32(cmd, tolerance);
    push_u16(cmd, mvx);
    push_u16(cmd, mvy);
    push_u16(cmd, mvw);
    push_u16(cmd, mvh);
    cmd.insert(cmd.end(), ops_buf.begin(), ops_buf.end());
    return true;
}

bool encode_formula_json(const json::Value& root, std::vector<std::uint8_t>& cmd) {
    const auto* gv = root.find("groups");
    if (!gv || !gv->is_array()) return false;
    const auto& groups = gv->as_array();
    if (groups.empty() || groups.size() > bk::MAX_GROUPS) return false;

    const std::uint8_t tone = root.str_or("tone", "neutral") == "academic-blue" ? 1u : 0u;
    const double intensity = clamp_d(root.f64_or("intensity", 1.0), 0.3, 1.0);
    const double tolerance = clamp_d(root.f64_or("tolerance", 0.45), 0.2, 4.0);
    std::uint16_t mvx, mvy, mvw, mvh;
    parse_mobile_viewbox(root, mvx, mvy, mvw, mvh);

    cmd.clear();
    push_u32(cmd, bk::BFC1_MAGIC);
    push_u8(cmd, tone);
    push_u8(cmd, static_cast<std::uint8_t>(groups.size()));
    push_u16(cmd, 0u);
    push_f32(cmd, intensity);
    push_f32(cmd, tolerance);
    push_u16(cmd, mvx);
    push_u16(cmd, mvy);
    push_u16(cmd, mvw);
    push_u16(cmd, mvh);

    for (const auto& g : groups) {
        if (!g.is_object()) return false;
        const std::uint16_t beam_count = static_cast<std::uint16_t>(std::round(clamp_d(g.f64_or("beamCount", 7.0), 1.0, bk::MAX_BEAMS_PER_GROUP)));
        const std::uint8_t frame = g.str_or("frame", "screen") == "spine" ? 1u : 0u;
        const std::string_view opacity_expr = g.str_or("opacityExpr", "1");
        if (opacity_expr.size() > bk::MAX_EXPR_LEN) return false;

        const auto* av = g.find("anchors");
        const auto* sv = g.find("segments");
        if (!av || !av->is_array() || !sv || !sv->is_array()) return false;
        const auto& anchors = av->as_array();
        const auto& segs = sv->as_array();
        if (anchors.size() < 2 || anchors.size() > bk::MAX_ANCHORS) return false;
        if (segs.empty() || segs.size() > bk::MAX_SEGMENTS) return false;

        const auto* bv = g.find("boundaries");
        const std::size_t b_expected = segs.size() - 1;
        if (b_expected > 0 && (!bv || !bv->is_array() || bv->as_array().size() != b_expected)) return false;

        push_u16(cmd, beam_count);
        push_u8(cmd, frame);
        push_u8(cmd, static_cast<std::uint8_t>(anchors.size()));
        push_u8(cmd, static_cast<std::uint8_t>(segs.size()));
        push_u8(cmd, 0u);
        push_u16(cmd, static_cast<std::uint16_t>(opacity_expr.size()));
        push_str(cmd, opacity_expr);

        for (const auto& a : anchors) {
            if (!a.is_object()) return false;
            const auto* xv = a.find("x");
            const auto* yv = a.find("y");
            if (!xv || !yv || !xv->is_number() || !yv->is_number()) return false;
            push_f32(cmd, clamp_d(xv->as_f64(), -160.0, 1760.0));
            push_f32(cmd, clamp_d(yv->as_f64(), -100.0, 1100.0));
        }

        double prev_t = 0.0;
        for (std::size_t bi = 0; bi < b_expected; ++bi) {
            const auto& b = bv->as_array()[bi];
            if (!b.is_object()) return false;
            const auto* tv = b.find("t");
            if (!tv || !tv->is_number()) return false;
            const double t_val = tv->as_f64();
            if (!std::isfinite(t_val) || t_val <= prev_t + 0.005 || t_val >= 0.995) return false;
            prev_t = t_val;
            const std::string_view j_s = b.str_or("join", "sharp");
            std::uint8_t join = 1u;
            if (j_s == "jump") join = 0u;
            else if (j_s == "smooth") join = 2u;
            const double delta = clamp_d(b.f64_or("smoothDelta", 0.04), 0.005, 0.25);
            push_f32(cmd, t_val);
            push_u8(cmd, join);
            push_u8(cmd, 0u);
            push_u16(cmd, 0u);
            push_f32(cmd, delta);
        }

        for (const auto& s : segs) {
            if (!s.is_object()) return false;
            const std::uint8_t empty = s.bool_or("empty", false) ? 1u : 0u;
            std::uint16_t samples = 0;
            if (const auto* sm = s.find("samples"); sm && sm->is_number()) {
                const auto v = sm->as_i64(0);
                if (v >= 2) samples = static_cast<std::uint16_t>(std::min<std::int64_t>(4096, v));
            }
            const std::string_view dx = s.str_or("dx", "0");
            const std::string_view dy = s.str_or("dy", "0");
            if (dx.size() > bk::MAX_EXPR_LEN || dy.size() > bk::MAX_EXPR_LEN) return false;
            push_u8(cmd, empty);
            push_u8(cmd, 0u);
            push_u16(cmd, samples);
            push_u16(cmd, static_cast<std::uint16_t>(dx.size()));
            push_u16(cmd, static_cast<std::uint16_t>(dy.size()));
            push_str(cmd, dx);
            push_str(cmd, dy);
        }
    }
    return true;
}

} // namespace

CompileResult compile_sculpt_command(std::span<const std::uint8_t> bsc1_cmd) {
    auto& ws = tls_backdrop_workspace();
    std::array<std::uint8_t, bk::FBP1_MAX_BYTES> out;
    bk::KernelMeta meta{};
    bk::sculpt_bake_fbp1(
        ws,
        bsc1_cmd.data(),
        static_cast<bk::u32>(bsc1_cmd.size()),
        out.data(),
        static_cast<bk::u32>(out.size()),
        meta
    );
    return finalize_result(meta, out);
}

CompileResult compile_formula_command(std::span<const std::uint8_t> bfc1_cmd) {
    auto& ws = tls_backdrop_workspace();
    std::array<std::uint8_t, bk::FBP1_MAX_BYTES> out;
    bk::KernelMeta meta{};
    bk::formula_bake_fbp1(
        ws,
        bfc1_cmd.data(),
        static_cast<bk::u32>(bfc1_cmd.size()),
        out.data(),
        static_cast<bk::u32>(out.size()),
        meta
    );
    return finalize_result(meta, out);
}

CompileResult compile_source_json(std::string_view source_json) {
    CompileResult invalid;
    invalid.status = bk::STATUS_INVALID_SOURCE;
    invalid.error_code = "INVALID_SOURCE";
    invalid.error_message = "Backdrop source JSON is invalid.";

    auto parsed = json::parse(source_json);
    if (!parsed || !parsed->is_object()) return invalid;
    const json::Value& root = *parsed;
    if (root.i64_or("schema_version", 0) != 1) return invalid;

    std::vector<std::uint8_t> cmd;
    if (root.str_or("mode", "formula") == "sculpt") {
        if (!encode_sculpt_json(root, cmd)) return invalid;
        return compile_sculpt_command(cmd);
    }
    if (!encode_formula_json(root, cmd)) return invalid;
    return compile_formula_command(cmd);
}

} // namespace fsus::backdrop
