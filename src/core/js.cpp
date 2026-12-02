module fsus.js;

import std;
import fsus.types;
import fsus.json;

namespace fsus::js {

namespace {

struct JsError : std::runtime_error {
    explicit JsError(std::string_view m) : std::runtime_error(std::string(m)) {}
};

// Pure deterministic ES Module subset AST & Evaluator matching V2 PurePluginInterpreter.cs
struct JsVal;
struct JsObj;
struct JsArr;
struct JsFn;

using ObjPtr = std::shared_ptr<JsObj>;
using ArrPtr = std::shared_ptr<JsArr>;
using FnPtr = std::shared_ptr<JsFn>;

struct Undefined {};

struct JsVal {
    std::variant<Undefined, std::nullptr_t, bool, double, std::string, ObjPtr, ArrPtr, FnPtr> v{Undefined{}};

    [[nodiscard]] bool is_undef() const noexcept { return std::holds_alternative<Undefined>(v); }
    [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::nullptr_t>(v); }
    [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(v); }
    [[nodiscard]] bool is_num() const noexcept { return std::holds_alternative<double>(v); }
    [[nodiscard]] bool is_str() const noexcept { return std::holds_alternative<std::string>(v); }
    [[nodiscard]] bool is_obj() const noexcept { return std::holds_alternative<ObjPtr>(v); }
    [[nodiscard]] bool is_arr() const noexcept { return std::holds_alternative<ArrPtr>(v); }
    [[nodiscard]] bool is_fn() const noexcept { return std::holds_alternative<FnPtr>(v); }

    [[nodiscard]] bool truthy() const noexcept {
        if (is_undef() || is_null()) return false;
        if (auto* b = std::get_if<bool>(&v)) return *b;
        if (auto* d = std::get_if<double>(&v)) return *d != 0.0 && !std::isnan(*d);
        if (auto* s = std::get_if<std::string>(&v)) return !s->empty();
        return true;
    }

    [[nodiscard]] std::string to_str() const {
        if (is_undef()) return "undefined";
        if (is_null()) return "null";
        if (auto* b = std::get_if<bool>(&v)) return *b ? "true" : "false";
        if (auto* d = std::get_if<double>(&v)) {
            if (std::floor(*d) == *d && std::abs(*d) < 1e15) {
                return std::to_string(static_cast<std::int64_t>(*d));
            }
            return std::format("{}", *d);
        }
        if (auto* s = std::get_if<std::string>(&v)) return *s;
        return "[object Object]";
    }
};

struct JsObj {
    bool frozen = false;
    std::vector<std::pair<std::string, JsVal>> props;

    bool has_own(std::string_view k) const noexcept {
        for (const auto& [pk, _] : props) {
            if (pk == k) return true;
        }
        return false;
    }
    JsVal get(std::string_view k) const {
        for (const auto& [pk, pv] : props) {
            if (pk == k) return pv;
        }
        return JsVal{};
    }
    void set(std::string_view k, JsVal val) {
        if (frozen) throw JsError("Cannot modify frozen object");
        for (auto& [pk, pv] : props) {
            if (pk == k) { pv = std::move(val); return; }
        }
        props.emplace_back(std::string(k), std::move(val));
    }
};

struct JsArr {
    bool frozen = false;
    std::vector<JsVal> items;
};

struct Env {
    struct Slot {
        std::string name;
        JsVal val;
        bool is_const = false;
    };
    std::shared_ptr<Env> parent;
    std::vector<Slot> vars;

    void define(std::string name, JsVal val, bool is_const) {
        for (auto& s : vars) {
            if (s.name == name) {
                s.val = std::move(val);
                s.is_const = is_const;
                return;
            }
        }
        vars.push_back(Slot{std::move(name), std::move(val), is_const});
    }
    [[nodiscard]] std::optional<JsVal> try_get(std::string_view name) const {
        for (const Env* e = this; e != nullptr; e = e->parent.get()) {
            for (const auto& s : e->vars) {
                if (s.name == name) return s.val;
            }
        }
        if (name == "undefined" || name == "Date" || name == "Temporal" ||
            name == "SharedArrayBuffer" || name == "Atomics") {
            return JsVal{};
        }
        return std::nullopt;
    }
    JsVal get(std::string_view name) const {
        if (auto v = try_get(name)) return std::move(*v);
        throw JsError("ReferenceError: " + std::string(name));
    }
    void assign(std::string_view name, JsVal val) {
        for (Env* e = this; e != nullptr; e = e->parent.get()) {
            for (auto& s : e->vars) {
                if (s.name == name) {
                    if (s.is_const) throw JsError("TypeError: Assignment to constant variable");
                    s.val = std::move(val);
                    return;
                }
            }
        }
        throw JsError("ReferenceError in strict mode: " + std::string(name));
    }
};

struct Stmt;
struct Expr;
using StmtPtr = std::shared_ptr<Stmt>;
using ExprPtr = std::shared_ptr<Expr>;

struct RuntimeLimits {
    std::int64_t deadline_ns = 0;
    std::size_t statements = 0;
    std::size_t recursion = 0;
    std::size_t approx_bytes = 0;

    void tick(std::size_t alloc_add = 0) {
        if (++statements > MaxStatements) throw JsError("Statement budget exceeded");
        approx_bytes += alloc_add;
        if (approx_bytes > MaxMemoryBytes) throw JsError("Memory budget exceeded");
        if ((statements & 63u) == 0 && monotonic_ns() > deadline_ns) throw JsError("Execution timeout");
    }
};

struct JsFn {
    std::vector<std::pair<std::string, ExprPtr>> params;
    std::vector<StmtPtr> body;
    ExprPtr expr_body;
    std::shared_ptr<Env> closure;
    std::function<JsVal(RuntimeLimits&, std::span<const JsVal>)> native;
};

enum class TokKind : std::uint8_t {
    Eof, Ident, Num, Str, Punct, KwExport, KwDefault, KwConst, KwLet, KwVar, KwFunction,
    KwAsync, KwAwait, KwReturn, KwIf, KwElse, KwFor, KwWhile, KwDo, KwOf, KwIn,
    KwBreak, KwContinue, KwTry, KwCatch, KwFinally, KwThrow, KwNew, KwTypeof, KwTrue, KwFalse, KwNull
};

struct Tok {
    TokKind kind = TokKind::Eof;
    std::string text;
    double num = 0.0;
};

std::vector<Tok> tokenize(std::string_view src) {
    std::vector<Tok> out;
    std::size_t i = 0;
    const std::size_t n = src.size();

    while (i < n) {
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { ++i; continue; }
        if (i + 1 < n && c == '/' && src[i + 1] == '/') {
            i += 2;
            while (i < n && src[i] != '\n') ++i;
            continue;
        }
        if (i + 1 < n && c == '/' && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) ++i;
            if (i + 1 >= n) throw JsError("Unterminated comment");
            i += 2;
            continue;
        }
        if (c == '`') {
            // Template literal with ${...} interpolation desugared to ("seg" + (expr) + ...)
            ++i;
            out.push_back(Tok{TokKind::Punct, "(", 0.0});
            bool first_part = true;
            std::string seg;
            auto emit_seg = [&]() {
                if (!first_part) out.push_back(Tok{TokKind::Punct, "+", 0.0});
                out.push_back(Tok{TokKind::Str, seg, 0.0});
                seg.clear();
                first_part = false;
            };
            while (i < n && src[i] != '`') {
                if (src[i] == '\\' && i + 1 < n) {
                    ++i;
                    char e = src[i++];
                    if (e == 'n') seg.push_back('\n');
                    else if (e == 'r') seg.push_back('\r');
                    else if (e == 't') seg.push_back('\t');
                    else seg.push_back(e);
                } else if (i + 1 < n && src[i] == '$' && src[i + 1] == '{') {
                    emit_seg();
                    i += 2;
                    int depth = 1;
                    std::size_t estart = i;
                    while (i < n && depth > 0) {
                        if (src[i] == '{') ++depth;
                        else if (src[i] == '}') --depth;
                        if (depth > 0) ++i;
                    }
                    if (depth != 0) throw JsError("Unterminated template expression");
                    auto sub_toks = tokenize(src.substr(estart, i - estart));
                    if (!sub_toks.empty() && sub_toks.back().kind == TokKind::Eof) sub_toks.pop_back();
                    out.push_back(Tok{TokKind::Punct, "+", 0.0});
                    out.push_back(Tok{TokKind::Punct, "(", 0.0});
                    for (auto& st : sub_toks) out.push_back(std::move(st));
                    out.push_back(Tok{TokKind::Punct, ")", 0.0});
                    ++i; // consume '}'
                } else {
                    seg.push_back(src[i++]);
                }
            }
            if (i >= n) throw JsError("Unterminated template literal");
            ++i;
            if (!seg.empty() || first_part) emit_seg();
            out.push_back(Tok{TokKind::Punct, ")", 0.0});
            continue;
        }
        if (c == '\'' || c == '"') {
            char quote = c;
            ++i;
            std::string s;
            while (i < n && src[i] != quote) {
                if (src[i] == '\\') {
                    ++i;
                    if (i >= n) throw JsError("Unterminated string escape");
                    switch (src[i]) {
                        case 'n': s.push_back('\n'); break;
                        case 'r': s.push_back('\r'); break;
                        case 't': s.push_back('\t'); break;
                        case '\\': s.push_back('\\'); break;
                        case '\'': s.push_back('\''); break;
                        case '"': s.push_back('"'); break;
                        default: s.push_back(src[i]); break;
                    }
                    ++i;
                } else {
                    s.push_back(src[i++]);
                }
            }
            if (i >= n) throw JsError("Unterminated string literal");
            ++i;
            out.push_back(Tok{TokKind::Str, std::move(s), 0.0});
            continue;
        }
        if ((c >= '0' && c <= '9')) {
            std::size_t start = i;
            while (i < n && ((src[i] >= '0' && src[i] <= '9') || src[i] == '.')) ++i;
            std::string num_s(src.substr(start, i - start));
            char* ep = nullptr;
            double dv = std::strtod(num_s.c_str(), &ep);
            if (!ep || *ep != '\0') throw JsError("Invalid number");
            out.push_back(Tok{TokKind::Num, std::move(num_s), dv});
            continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$') {
            std::size_t start = i;
            while (i < n && ((src[i] >= 'a' && src[i] <= 'z') || (src[i] >= 'A' && src[i] <= 'Z') ||
                             (src[i] >= '0' && src[i] <= '9') || src[i] == '_' || src[i] == '$')) ++i;
            std::string id(src.substr(start, i - start));
            if (id == "eval" || id == "Function" || id == "import") {
                throw JsError("Dynamic compilation or external import forbidden");
            }
            TokKind k = TokKind::Ident;
            if (id == "export") k = TokKind::KwExport;
            else if (id == "default") k = TokKind::KwDefault;
            else if (id == "const") k = TokKind::KwConst;
            else if (id == "let") k = TokKind::KwLet;
            else if (id == "var") k = TokKind::KwVar;
            else if (id == "function") k = TokKind::KwFunction;
            else if (id == "async") k = TokKind::KwAsync;
            else if (id == "await") k = TokKind::KwAwait;
            else if (id == "return") k = TokKind::KwReturn;
            else if (id == "if") k = TokKind::KwIf;
            else if (id == "else") k = TokKind::KwElse;
            else if (id == "for") k = TokKind::KwFor;
            else if (id == "while") k = TokKind::KwWhile;
            else if (id == "do") k = TokKind::KwDo;
            else if (id == "of") k = TokKind::KwOf;
            else if (id == "in") k = TokKind::KwIn;
            else if (id == "break") k = TokKind::KwBreak;
            else if (id == "continue") k = TokKind::KwContinue;
            else if (id == "try") k = TokKind::KwTry;
            else if (id == "catch") k = TokKind::KwCatch;
            else if (id == "finally") k = TokKind::KwFinally;
            else if (id == "throw") k = TokKind::KwThrow;
            else if (id == "new") k = TokKind::KwNew;
            else if (id == "typeof") k = TokKind::KwTypeof;
            else if (id == "true") k = TokKind::KwTrue;
            else if (id == "false") k = TokKind::KwFalse;
            else if (id == "null") k = TokKind::KwNull;
            out.push_back(Tok{k, std::move(id), 0.0});
            continue;
        }
        static constexpr std::array<std::string_view, 17> MultiPunct = {
            "===", "!==", "=>", "<=", ">=", "==", "!=", "&&", "||", "??", "?.", "+=", "-=", "++", "--", "<<", ">>"
        };
        bool matched_multi = false;
        for (auto mp : MultiPunct) {
            if (src.substr(i).starts_with(mp)) {
                out.push_back(Tok{TokKind::Punct, std::string(mp), 0.0});
                i += mp.size();
                matched_multi = true;
                break;
            }
        }
        if (matched_multi) continue;
        out.push_back(Tok{TokKind::Punct, std::string(1, c), 0.0});
        ++i;
    }
    out.push_back(Tok{TokKind::Eof, "", 0.0});
    return out;
}

struct Expr {
    enum class Kind {
        Lit, Ident, ObjLit, ArrLit, Member, OptMember, Index, Call, FnExpr, Unary, Postfix, Binary, Cond, Assign
    } kind = Kind::Lit;
    JsVal lit{};
    std::string text;
    std::vector<std::pair<std::string, ExprPtr>> obj_entries;
    std::vector<ExprPtr> list;
    ExprPtr a, b, c;
    std::vector<std::pair<std::string, ExprPtr>> fn_params;
    std::vector<StmtPtr> fn_body;
};

struct Stmt {
    enum class Kind {
        Block, VarDecl, ExprStmt, ReturnStmt, IfStmt, WhileStmt, DoWhileStmt,
        ForOfStmt, ForInStmt, ForClassicStmt, BreakStmt, ContinueStmt, TryStmt, ExportDefault, ThrowStmt
    } kind = Kind::ExprStmt;
    bool is_const = false;
    std::string name;
    ExprPtr expr, expr2;
    std::vector<StmtPtr> block;
    StmtPtr init_s, then_s, else_s, finally_s;
};

class JsParser {
public:
    explicit JsParser(std::vector<Tok> toks) : toks_(std::move(toks)) {}

    std::vector<StmtPtr> parse_module() {
        std::vector<StmtPtr> stmts;
        while (peek().kind != TokKind::Eof) {
            stmts.push_back(parse_stmt());
        }
        return stmts;
    }

private:
    std::vector<Tok> toks_;
    std::size_t p_ = 0;

    const Tok& peek(std::size_t off = 0) const {
        return (p_ + off < toks_.size()) ? toks_[p_ + off] : toks_.back();
    }
    Tok next() {
        return (p_ < toks_.size()) ? toks_[p_++] : toks_.back();
    }
    bool eat_punct(std::string_view s) {
        if (peek().kind == TokKind::Punct && peek().text == s) { ++p_; return true; }
        return false;
    }
    void req_punct(std::string_view s) {
        if (!eat_punct(s)) throw JsError("Expected '" + std::string(s) + "'");
    }
    void eat_semi() { eat_punct(";"); }

    std::vector<std::pair<std::string, ExprPtr>> parse_param_list() {
        req_punct("(");
        std::vector<std::pair<std::string, ExprPtr>> params;
        if (!eat_punct(")")) {
            while (true) {
                if (peek().kind != TokKind::Ident) throw JsError("Expected parameter name");
                std::string pname = next().text;
                ExprPtr def_expr;
                if (eat_punct("=")) def_expr = parse_expr();
                params.emplace_back(std::move(pname), std::move(def_expr));
                if (eat_punct(")")) break;
                req_punct(",");
                if (eat_punct(")")) break;
            }
        }
        return params;
    }

    StmtPtr parse_stmt() {
        const auto& t = peek();
        if (t.kind == TokKind::Punct && t.text == "{") {
            ++p_;
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Block;
            while (!eat_punct("}")) {
                if (peek().kind == TokKind::Eof) throw JsError("Unterminated block");
                s->block.push_back(parse_stmt());
            }
            return s;
        }
        if (t.kind == TokKind::KwExport) {
            ++p_;
            if (next().kind != TokKind::KwDefault) throw JsError("Only export default is supported");
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ExportDefault;
            s->expr = parse_expr();
            eat_semi();
            return s;
        }
        if (t.kind == TokKind::KwConst || t.kind == TokKind::KwLet || t.kind == TokKind::KwVar) {
            bool is_c = (next().kind == TokKind::KwConst);
            if (peek().kind != TokKind::Ident) throw JsError("Expected identifier in declaration");
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::VarDecl;
            s->is_const = is_c;
            s->name = next().text;
            if (eat_punct("=")) s->expr = parse_expr();
            eat_semi();
            return s;
        }
        if ((t.kind == TokKind::KwAsync && peek(1).kind == TokKind::KwFunction) || t.kind == TokKind::KwFunction) {
            if (peek().kind == TokKind::KwAsync) ++p_;
            ++p_; // function
            if (peek().kind != TokKind::Ident) throw JsError("Expected function name");
            std::string fname = next().text;
            auto fn = std::make_shared<Expr>();
            fn->kind = Expr::Kind::FnExpr;
            fn->fn_params = parse_param_list();
            auto body_blk = parse_stmt();
            fn->fn_body = std::move(body_blk->block);
            auto decl = std::make_shared<Stmt>();
            decl->kind = Stmt::Kind::VarDecl;
            decl->is_const = true;
            decl->name = std::move(fname);
            decl->expr = std::move(fn);
            return decl;
        }
        if (t.kind == TokKind::KwReturn) {
            ++p_;
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ReturnStmt;
            if (!(peek().kind == TokKind::Punct && (peek().text == ";" || peek().text == "}")) && peek().kind != TokKind::Eof) {
                s->expr = parse_expr();
            }
            eat_semi();
            return s;
        }
        if (t.kind == TokKind::KwThrow) {
            ++p_;
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ThrowStmt;
            s->expr = parse_expr();
            eat_semi();
            return s;
        }
        if (t.kind == TokKind::KwIf) {
            ++p_;
            req_punct("(");
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::IfStmt;
            s->expr = parse_expr();
            req_punct(")");
            s->then_s = parse_stmt();
            if (peek().kind == TokKind::KwElse) {
                ++p_;
                s->else_s = parse_stmt();
            }
            return s;
        }
        if (t.kind == TokKind::KwWhile) {
            ++p_;
            req_punct("(");
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::WhileStmt;
            s->expr = parse_expr();
            req_punct(")");
            s->then_s = parse_stmt();
            return s;
        }
        if (t.kind == TokKind::KwBreak) {
            ++p_;
            eat_semi();
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::BreakStmt;
            return s;
        }
        if (t.kind == TokKind::KwContinue) {
            ++p_;
            eat_semi();
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ContinueStmt;
            return s;
        }
        if (t.kind == TokKind::KwTry) {
            ++p_;
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::TryStmt;
            s->then_s = parse_stmt();
            if (peek().kind == TokKind::KwCatch) {
                ++p_;
                if (eat_punct("(")) {
                    if (peek().kind == TokKind::Ident) s->name = next().text;
                    req_punct(")");
                }
                s->else_s = parse_stmt();
            }
            if (peek().kind == TokKind::KwFinally) {
                ++p_;
                s->finally_s = parse_stmt();
            }
            return s;
        }
        if (t.kind == TokKind::KwDo) {
            ++p_;
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::DoWhileStmt;
            s->then_s = parse_stmt();
            if (next().kind != TokKind::KwWhile) throw JsError("Expected 'while' after do-block");
            req_punct("(");
            s->expr = parse_expr();
            req_punct(")");
            eat_semi();
            return s;
        }
        if (t.kind == TokKind::KwFor) {
            ++p_;
            req_punct("(");
            // Detect for-of / for-in vs classic for(init; cond; step)
            bool is_for_iter = false;
            {
                std::size_t look = p_;
                if (look < toks_.size() && (toks_[look].kind == TokKind::KwConst || toks_[look].kind == TokKind::KwLet || toks_[look].kind == TokKind::KwVar)) ++look;
                if (look + 1 < toks_.size() && toks_[look].kind == TokKind::Ident &&
                    (toks_[look + 1].kind == TokKind::KwOf || toks_[look + 1].kind == TokKind::KwIn)) {
                    is_for_iter = true;
                }
            }
            if (is_for_iter) {
                if (peek().kind == TokKind::KwConst || peek().kind == TokKind::KwLet || peek().kind == TokKind::KwVar) ++p_;
                std::string var_name = next().text;
                bool is_in = (next().kind == TokKind::KwIn);
                auto iter_expr = parse_expr();
                req_punct(")");
                auto body = parse_stmt();
                auto s = std::make_shared<Stmt>();
                s->kind = is_in ? Stmt::Kind::ForInStmt : Stmt::Kind::ForOfStmt;
                s->name = std::move(var_name);
                s->expr = std::move(iter_expr);
                s->then_s = std::move(body);
                return s;
            }
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ForClassicStmt;
            if (!eat_punct(";")) {
                s->init_s = parse_stmt(); // consumes ';'
            }
            if (!eat_punct(";")) {
                s->expr = parse_expr();
                req_punct(";");
            }
            if (!eat_punct(")")) {
                s->expr2 = parse_expr();
                req_punct(")");
            }
            s->then_s = parse_stmt();
            return s;
        }
        auto s = std::make_shared<Stmt>();
        s->kind = Stmt::Kind::ExprStmt;
        s->expr = parse_expr();
        eat_semi();
        return s;
    }

    ExprPtr parse_expr() { return parse_assign(); }

    bool is_arrow_ahead() const {
        if (peek().kind == TokKind::Ident && peek(1).kind == TokKind::Punct && peek(1).text == "=>") return true;
        if (peek().kind == TokKind::Punct && peek().text == "(") {
            int depth = 0;
            std::size_t k = p_;
            while (k < toks_.size()) {
                if (toks_[k].kind == TokKind::Punct && toks_[k].text == "(") ++depth;
                else if (toks_[k].kind == TokKind::Punct && toks_[k].text == ")") {
                    if (--depth == 0) {
                        return (k + 1 < toks_.size() && toks_[k + 1].kind == TokKind::Punct && toks_[k + 1].text == "=>");
                    }
                }
                ++k;
            }
        }
        return false;
    }

    ExprPtr parse_arrow() {
        auto fn = std::make_shared<Expr>();
        fn->kind = Expr::Kind::FnExpr;
        if (peek().kind == TokKind::Ident) {
            fn->fn_params.emplace_back(next().text, nullptr);
        } else {
            fn->fn_params = parse_param_list();
        }
        req_punct("=>");
        if (peek().kind == TokKind::Punct && peek().text == "{") {
            auto blk = parse_stmt();
            fn->fn_body = std::move(blk->block);
        } else {
            fn->a = parse_assign();
        }
        return fn;
    }

    ExprPtr parse_assign() {
        if (peek().kind == TokKind::KwAsync && (peek(1).kind == TokKind::Ident || (peek(1).kind == TokKind::Punct && peek(1).text == "("))) {
            std::size_t saved = p_;
            ++p_;
            if (is_arrow_ahead()) return parse_arrow();
            p_ = saved;
        }
        if (is_arrow_ahead()) return parse_arrow();

        auto lhs = parse_cond();
        if (peek().kind == TokKind::Punct && (peek().text == "=" || peek().text == "+=" || peek().text == "-=")) {
            std::string op = next().text;
            auto rhs = parse_assign();
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Assign;
            e->text = std::move(op);
            e->a = std::move(lhs);
            e->b = std::move(rhs);
            return e;
        }
        return lhs;
    }

    ExprPtr parse_cond() {
        auto c = parse_nullish();
        if (eat_punct("?")) {
            auto t = parse_assign();
            req_punct(":");
            auto f = parse_assign();
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Cond;
            e->a = std::move(c);
            e->b = std::move(t);
            e->c = std::move(f);
            return e;
        }
        return c;
    }

    ExprPtr parse_bin_level(auto next_level, std::initializer_list<std::string_view> ops) {
        auto left = (this->*next_level)();
        while (peek().kind == TokKind::Punct) {
            bool hit = false;
            for (auto op : ops) {
                if (peek().text == op) { hit = true; break; }
            }
            if (!hit) break;
            std::string op = next().text;
            auto right = (this->*next_level)();
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Binary;
            e->text = std::move(op);
            e->a = std::move(left);
            e->b = std::move(right);
            left = std::move(e);
        }
        return left;
    }

    ExprPtr parse_nullish() { return parse_bin_level(&JsParser::parse_or, {"??"}); }
    ExprPtr parse_or()      { return parse_bin_level(&JsParser::parse_and, {"||"}); }
    ExprPtr parse_and()     { return parse_bin_level(&JsParser::parse_eq, {"&&"}); }
    ExprPtr parse_eq()      { return parse_bin_level(&JsParser::parse_rel, {"===", "!==", "==", "!="}); }
    ExprPtr parse_rel()     { return parse_bin_level(&JsParser::parse_add, {"<", "<=", ">", ">="}); }
    ExprPtr parse_add()     { return parse_bin_level(&JsParser::parse_mul, {"+", "-"}); }
    ExprPtr parse_mul()     { return parse_bin_level(&JsParser::parse_unary, {"*", "/", "%"}); }

    ExprPtr parse_unary() {
        if (peek().kind == TokKind::KwAwait) {
            ++p_;
            return parse_unary(); // Synchronous deterministic resolution
        }
        if (peek().kind == TokKind::KwTypeof) {
            ++p_;
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Unary;
            e->text = "typeof";
            e->a = parse_unary();
            return e;
        }
        if (peek().kind == TokKind::KwNew) {
            ++p_;
            auto target = parse_postfix();
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Unary;
            e->text = "new";
            e->a = std::move(target);
            return e;
        }
        if (peek().kind == TokKind::Punct && (peek().text == "!" || peek().text == "-" || peek().text == "+")) {
            std::string op = next().text;
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Unary;
            e->text = std::move(op);
            e->a = parse_unary();
            return e;
        }
        return parse_postfix();
    }

    ExprPtr parse_postfix() {
        auto cur = parse_primary();
        while (true) {
            if (eat_punct(".") || eat_punct("?.")) {
                bool opt = (toks_[p_ - 1].text == "?.");
                const auto& m = next();
                if (m.text.empty()) throw JsError("Expected property name");
                auto e = std::make_shared<Expr>();
                e->kind = opt ? Expr::Kind::OptMember : Expr::Kind::Member;
                e->a = std::move(cur);
                e->text = m.text;
                cur = std::move(e);
            } else if (eat_punct("++") || eat_punct("--")) {
                auto e = std::make_shared<Expr>();
                e->kind = Expr::Kind::Postfix;
                e->text = toks_[p_ - 1].text;
                e->a = std::move(cur);
                cur = std::move(e);
            } else if (eat_punct("[")) {
                auto idx = parse_expr();
                req_punct("]");
                auto e = std::make_shared<Expr>();
                e->kind = Expr::Kind::Index;
                e->a = std::move(cur);
                e->b = std::move(idx);
                cur = std::move(e);
            } else if (eat_punct("(")) {
                auto e = std::make_shared<Expr>();
                e->kind = Expr::Kind::Call;
                e->a = std::move(cur);
                if (!eat_punct(")")) {
                    while (true) {
                        e->list.push_back(parse_expr());
                        if (eat_punct(")")) break;
                        req_punct(",");
                        if (eat_punct(")")) break;
                    }
                }
                cur = std::move(e);
            } else {
                break;
            }
        }
        return cur;
    }

    ExprPtr parse_primary() {
        const auto& t = peek();
        if (t.kind == TokKind::Num) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Lit;
            e->lit.v = next().num;
            return e;
        }
        if (t.kind == TokKind::Str) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Lit;
            e->lit.v = next().text;
            return e;
        }
        if (t.kind == TokKind::KwTrue || t.kind == TokKind::KwFalse) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Lit;
            e->lit.v = (next().kind == TokKind::KwTrue);
            return e;
        }
        if (t.kind == TokKind::KwNull) {
            ++p_;
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Lit;
            e->lit.v = nullptr;
            return e;
        }
        if ((t.kind == TokKind::KwAsync && peek(1).kind == TokKind::KwFunction) || t.kind == TokKind::KwFunction) {
            if (peek().kind == TokKind::KwAsync) ++p_;
            ++p_;
            if (peek().kind == TokKind::Ident) ++p_; // optional name
            auto fn = std::make_shared<Expr>();
            fn->kind = Expr::Kind::FnExpr;
            fn->fn_params = parse_param_list();
            auto blk = parse_stmt();
            fn->fn_body = std::move(blk->block);
            return fn;
        }
        if (t.kind == TokKind::Ident) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Ident;
            e->text = next().text;
            return e;
        }
        if (eat_punct("(")) {
            auto inner = parse_expr();
            req_punct(")");
            return inner;
        }
        if (eat_punct("[")) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::ArrLit;
            if (!eat_punct("]")) {
                while (true) {
                    e->list.push_back(parse_expr());
                    if (eat_punct("]")) break;
                    req_punct(",");
                    if (eat_punct("]")) break;
                }
            }
            return e;
        }
        if (eat_punct("{")) {
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::ObjLit;
            if (!eat_punct("}")) {
                while (true) {
                    bool is_async_m = false;
                    if (peek().kind == TokKind::KwAsync && peek(1).kind == TokKind::Ident) {
                        is_async_m = true;
                        ++p_;
                    }
                    std::string key;
                    if (peek().kind == TokKind::Ident || peek().kind == TokKind::Str) {
                        key = next().text;
                    } else {
                        throw JsError("Invalid object key");
                    }
                    if (peek().kind == TokKind::Punct && peek().text == "(") {
                        auto mfn = std::make_shared<Expr>();
                        mfn->kind = Expr::Kind::FnExpr;
                        mfn->fn_params = parse_param_list();
                        auto blk = parse_stmt();
                        mfn->fn_body = std::move(blk->block);
                        e->obj_entries.emplace_back(std::move(key), std::move(mfn));
                    } else if (!is_async_m && eat_punct(":")) {
                        e->obj_entries.emplace_back(std::move(key), parse_expr());
                    } else if (!is_async_m) {
                        auto id_e = std::make_shared<Expr>();
                        id_e->kind = Expr::Kind::Ident;
                        id_e->text = key;
                        e->obj_entries.emplace_back(std::move(key), std::move(id_e));
                    } else {
                        throw JsError("Invalid method syntax");
                    }
                    if (eat_punct("}")) break;
                    req_punct(",");
                    if (eat_punct("}")) break;
                }
            }
            return e;
        }
        throw JsError("Unexpected token in expression: " + t.text);
    }
};

struct ExecFlow {
    enum class Kind : std::uint8_t { Normal, Break, Continue, Return } kind = Kind::Normal;
    JsVal value{};
};

JsVal eval_expr(const Expr& e, const std::shared_ptr<Env>& env, RuntimeLimits& lim);
[[nodiscard]] ExecFlow exec_stmts(std::span<const StmtPtr> stmts, const std::shared_ptr<Env>& env, RuntimeLimits& lim, std::optional<JsVal>* out_export = nullptr);

JsVal invoke_fn(const FnPtr& fn, std::span<const JsVal> args, RuntimeLimits& lim) {
    lim.tick();
    if (++lim.recursion > MaxRecursionDepth) throw JsError("Recursion depth exceeded");
    struct Guard { std::size_t& r; ~Guard() { --r; } } guard{lim.recursion};

    if (fn->native) return fn->native(lim, args);
    auto call_env = std::make_shared<Env>();
    call_env->parent = fn->closure;
    call_env->vars.reserve(fn->params.size());
    for (std::size_t i = 0; i < fn->params.size(); ++i) {
        JsVal pval{};
        if (i < args.size() && !args[i].is_undef()) {
            pval = args[i];
        } else if (fn->params[i].second) {
            pval = eval_expr(*fn->params[i].second, call_env, lim);
        }
        call_env->define(fn->params[i].first, std::move(pval), false);
    }
    if (fn->expr_body) return eval_expr(*fn->expr_body, call_env, lim);
    ExecFlow flow = exec_stmts(fn->body, call_env, lim);
    if (flow.kind == ExecFlow::Kind::Return) return std::move(flow.value);
    return JsVal{};
}

JsVal call_string_method(const std::string& s, std::string_view prop, std::span<const JsVal> args, RuntimeLimits& l) {
    if (prop == "trim") {
        std::size_t a = 0, b = s.size();
        while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
        return JsVal{s.substr(a, b - a)};
    }
    if (prop == "toLowerCase") {
        std::string r = s;
        for (char& c : r) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return JsVal{std::move(r)};
    }
    if (prop == "toUpperCase") {
        std::string r = s;
        for (char& c : r) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        return JsVal{std::move(r)};
    }
    auto arg_sv = [&](std::size_t idx, std::string& storage) -> std::string_view {
        if (idx >= args.size()) return {};
        if (auto* ps = std::get_if<std::string>(&args[idx].v)) return *ps;
        storage = args[idx].to_str();
        return storage;
    };
    if (prop == "startsWith") {
        std::string tmp;
        return JsVal{s.starts_with(arg_sv(0, tmp))};
    }
    if (prop == "endsWith") {
        std::string tmp;
        return JsVal{s.ends_with(arg_sv(0, tmp))};
    }
    if (prop == "includes") {
        std::string tmp;
        return JsVal{s.find(arg_sv(0, tmp)) != std::string::npos};
    }
    if (prop == "indexOf") {
        std::string tmp;
        auto idx = s.find(arg_sv(0, tmp));
        return JsVal{idx == std::string::npos ? -1.0 : static_cast<double>(idx)};
    }
    if (prop == "slice" || prop == "substring") {
        int len = static_cast<int>(s.size());
        int st = args.empty() ? 0 : static_cast<int>(std::get_if<double>(&args[0].v) ? *std::get_if<double>(&args[0].v) : 0.0);
        int ed = (args.size() < 2 || args[1].is_undef()) ? len : static_cast<int>(std::get_if<double>(&args[1].v) ? *std::get_if<double>(&args[1].v) : 0.0);
        if (st < 0) st = std::max(0, len + st);
        if (ed < 0) ed = std::max(0, len + ed);
        st = std::clamp(st, 0, len);
        ed = std::clamp(ed, st, len);
        return JsVal{s.substr(static_cast<std::size_t>(st), static_cast<std::size_t>(ed - st))};
    }
    if (prop == "replace" || prop == "replaceAll") {
        if (args.size() < 2) return JsVal{s};
        std::string tmp_from, tmp_to;
        std::string_view from = arg_sv(0, tmp_from);
        std::string_view to = arg_sv(1, tmp_to);
        if (from.empty()) {
            if (prop != "replace") return JsVal{s};
            std::string out;
            out.reserve(to.size() + s.size());
            out.append(to);
            out.append(s);
            return JsVal{std::move(out)};
        }
        std::string out;
        out.reserve(s.size());
        std::size_t pos = 0;
        while (true) {
            auto f = s.find(from, pos);
            if (f == std::string::npos) {
                out.append(s.data() + pos, s.size() - pos);
                break;
            }
            out.append(s.data() + pos, f - pos);
            out.append(to);
            pos = f + from.size();
            l.tick(to.size());
            if (prop == "replace") {
                out.append(s.data() + pos, s.size() - pos);
                break;
            }
        }
        return JsVal{std::move(out)};
    }
    if (prop == "split") {
        std::string tmp_sep;
        std::string_view sep = arg_sv(0, tmp_sep);
        auto arr = std::make_shared<JsArr>();
        if (sep.empty()) {
            arr->items.reserve(std::min<std::size_t>(s.size(), 65536));
            for (char c : s) {
                if (arr->items.size() >= 65536) throw JsError("MaxArraySize exceeded");
                arr->items.push_back(JsVal{std::string(1, c)});
            }
        } else {
            std::size_t pos = 0;
            while (true) {
                if (arr->items.size() >= 65536) throw JsError("MaxArraySize exceeded");
                auto f = s.find(sep, pos);
                if (f == std::string::npos) {
                    arr->items.push_back(JsVal{s.substr(pos)});
                    break;
                }
                arr->items.push_back(JsVal{s.substr(pos, f - pos)});
                pos = f + sep.size();
            }
        }
        l.tick(arr->items.size() * 16);
        return JsVal{std::move(arr)};
    }
    throw JsError("Unsupported string method: " + std::string(prop));
}

JsVal call_array_method(const ArrPtr& arr, std::string_view prop, std::span<const JsVal> args, RuntimeLimits& l) {
    if (prop == "join") {
        std::string sep = (args.empty() || args[0].is_undef()) ? "," : args[0].to_str();
        std::string out;
        for (std::size_t i = 0; i < arr->items.size(); ++i) {
            if (i > 0) out += sep;
            if (!arr->items[i].is_undef() && !arr->items[i].is_null()) out += arr->items[i].to_str();
            l.tick(8);
        }
        return JsVal{std::move(out)};
    }
    if (prop == "push") {
        if (arr->frozen) throw JsError("Frozen array");
        for (const auto& a : args) {
            if (arr->items.size() >= 65536) throw JsError("MaxArraySize exceeded");
            arr->items.push_back(a);
        }
        return JsVal{static_cast<double>(arr->items.size())};
    }
    if (prop == "map") {
        if (args.empty() || !args[0].is_fn()) throw JsError("map expects function");
        auto fn = std::get<FnPtr>(args[0].v);
        auto mapped = std::make_shared<JsArr>();
        mapped->items.reserve(arr->items.size());
        for (std::size_t i = 0; i < arr->items.size(); ++i) {
            std::array<JsVal, 2> cb_args = {arr->items[i], JsVal{static_cast<double>(i)}};
            mapped->items.push_back(invoke_fn(fn, cb_args, l));
        }
        return JsVal{std::move(mapped)};
    }
    if (prop == "filter") {
        if (args.empty() || !args[0].is_fn()) throw JsError("filter expects function");
        auto fn = std::get<FnPtr>(args[0].v);
        auto filtered = std::make_shared<JsArr>();
        for (std::size_t i = 0; i < arr->items.size(); ++i) {
            std::array<JsVal, 2> cb_args = {arr->items[i], JsVal{static_cast<double>(i)}};
            if (invoke_fn(fn, cb_args, l).truthy()) filtered->items.push_back(arr->items[i]);
        }
        return JsVal{std::move(filtered)};
    }
    if (prop == "every") {
        if (args.empty() || !args[0].is_fn()) throw JsError("every expects function");
        auto fn = std::get<FnPtr>(args[0].v);
        for (std::size_t i = 0; i < arr->items.size(); ++i) {
            std::array<JsVal, 2> cb_args = {arr->items[i], JsVal{static_cast<double>(i)}};
            if (!invoke_fn(fn, cb_args, l).truthy()) return JsVal{false};
        }
        return JsVal{true};
    }
    throw JsError("Unsupported array method: " + std::string(prop));
}

JsVal eval_member_or_method(const JsVal& recv, const std::string& prop, RuntimeLimits& lim) {
    if (recv.is_str()) {
        const auto& s = std::get<std::string>(recv.v);
        if (prop == "length") return JsVal{static_cast<double>(utf16_length(s))};
        auto mfn = std::make_shared<JsFn>();
        mfn->native = [s, prop](RuntimeLimits& l, std::span<const JsVal> args) -> JsVal {
            return call_string_method(s, prop, args, l);
        };
        return JsVal{std::move(mfn)};
    }
    if (recv.is_arr()) {
        auto arr = std::get<ArrPtr>(recv.v);
        if (prop == "length") return JsVal{static_cast<double>(arr->items.size())};
        auto mfn = std::make_shared<JsFn>();
        mfn->native = [arr, prop](RuntimeLimits& l, std::span<const JsVal> args) -> JsVal {
            return call_array_method(arr, prop, args, l);
        };
        return JsVal{std::move(mfn)};
    }
    if (recv.is_obj()) {
        return std::get<ObjPtr>(recv.v)->get(prop);
    }
    (void)lim;
    throw JsError("Cannot read property '" + prop + "' of primitive/undefined");
}

JsVal eval_expr(const Expr& e, const std::shared_ptr<Env>& env, RuntimeLimits& lim) {
    lim.tick();
    switch (e.kind) {
        case Expr::Kind::Lit:
            return e.lit;
        case Expr::Kind::Ident:
            return env->get(e.text);
        case Expr::Kind::ObjLit: {
            auto o = std::make_shared<JsObj>();
            o->props.reserve(e.obj_entries.size());
            for (const auto& [k, ve] : e.obj_entries) {
                o->set(k, eval_expr(*ve, env, lim));
            }
            lim.tick(o->props.size() * 32);
            return JsVal{std::move(o)};
        }
        case Expr::Kind::ArrLit: {
            if (e.list.size() > 65536) throw JsError("MaxArraySize exceeded");
            auto a = std::make_shared<JsArr>();
            a->items.reserve(e.list.size());
            for (const auto& ie : e.list) a->items.push_back(eval_expr(*ie, env, lim));
            lim.tick(a->items.size() * 16);
            return JsVal{std::move(a)};
        }
        case Expr::Kind::FnExpr: {
            auto fn = std::make_shared<JsFn>();
            fn->params = e.fn_params;
            fn->body = e.fn_body;
            fn->expr_body = e.a;
            fn->closure = env;
            return JsVal{std::move(fn)};
        }
        case Expr::Kind::Member: {
            auto recv = eval_expr(*e.a, env, lim);
            return eval_member_or_method(recv, e.text, lim);
        }
        case Expr::Kind::OptMember: {
            auto recv = eval_expr(*e.a, env, lim);
            if (recv.is_undef() || recv.is_null()) return JsVal{};
            return eval_member_or_method(recv, e.text, lim);
        }
        case Expr::Kind::Postfix: {
            if (e.a->kind != Expr::Kind::Ident) throw JsError("Invalid postfix target");
            auto cur = env->get(e.a->text);
            double v = cur.is_num() ? std::get<double>(cur.v) : 0.0;
            double nv = (e.text == "++") ? (v + 1.0) : (v - 1.0);
            env->assign(e.a->text, JsVal{nv});
            return JsVal{v};
        }
        case Expr::Kind::Index: {
            auto recv = eval_expr(*e.a, env, lim);
            auto idx = eval_expr(*e.b, env, lim);
            if (recv.is_arr() && idx.is_num()) {
                int i = static_cast<int>(std::get<double>(idx.v));
                const auto& items = std::get<ArrPtr>(recv.v)->items;
                if (i >= 0 && static_cast<std::size_t>(i) < items.size()) return items[static_cast<std::size_t>(i)];
                return JsVal{};
            }
            if (recv.is_obj()) return std::get<ObjPtr>(recv.v)->get(idx.to_str());
            return JsVal{};
        }
        case Expr::Kind::Call: {
            const std::size_t nargs = e.list.size();
            auto eval_call_args_and = [&](auto&& fn_call) -> JsVal {
                if (nargs <= 6) {
                    std::array<JsVal, 6> sargs;
                    for (std::size_t i = 0; i < nargs; ++i) sargs[i] = eval_expr(*e.list[i], env, lim);
                    return fn_call(std::span<const JsVal>(sargs.data(), nargs));
                }
                std::vector<JsVal> args;
                args.reserve(nargs);
                for (const auto& ae : e.list) args.push_back(eval_expr(*ae, env, lim));
                return fn_call(std::span<const JsVal>(args));
            };
            // Direct dispatch for string/array/object method calls without allocating a bound JsFn closure!
            if (e.a->kind == Expr::Kind::Member || e.a->kind == Expr::Kind::OptMember) {
                lim.tick();
                auto recv = eval_expr(*e.a->a, env, lim);
                if (e.a->kind == Expr::Kind::OptMember && (recv.is_undef() || recv.is_null())) {
                    throw JsError("Value is not callable");
                }
                if (recv.is_str()) {
                    const auto& s = std::get<std::string>(recv.v);
                    if (e.a->text == "length") throw JsError("Value is not callable");
                    return eval_call_args_and([&](std::span<const JsVal> args) -> JsVal {
                        lim.tick();
                        return call_string_method(s, e.a->text, args, lim);
                    });
                }
                if (recv.is_arr()) {
                    const auto& arr = std::get<ArrPtr>(recv.v);
                    if (e.a->text == "length") throw JsError("Value is not callable");
                    return eval_call_args_and([&](std::span<const JsVal> args) -> JsVal {
                        lim.tick();
                        return call_array_method(arr, e.a->text, args, lim);
                    });
                }
                auto callee = eval_member_or_method(recv, e.a->text, lim);
                if (!callee.is_fn()) throw JsError("Value is not callable");
                const auto& fn_ptr = std::get<FnPtr>(callee.v);
                return eval_call_args_and([&](std::span<const JsVal> args) -> JsVal {
                    return invoke_fn(fn_ptr, args, lim);
                });
            }
            auto callee = eval_expr(*e.a, env, lim);
            if (!callee.is_fn()) throw JsError("Value is not callable");
            const auto& fn_ptr = std::get<FnPtr>(callee.v);
            return eval_call_args_and([&](std::span<const JsVal> args) -> JsVal {
                return invoke_fn(fn_ptr, args, lim);
            });
        }
        case Expr::Kind::Unary: {
            if (e.text == "typeof") {
                JsVal v{};
                if (e.a->kind == Expr::Kind::Ident) {
                    auto opt = env->try_get(e.a->text);
                    if (!opt) return JsVal{std::string("undefined")};
                    v = std::move(*opt);
                } else {
                    v = eval_expr(*e.a, env, lim);
                }
                if (v.is_undef()) return JsVal{std::string("undefined")};
                if (v.is_bool()) return JsVal{std::string("boolean")};
                if (v.is_num()) return JsVal{std::string("number")};
                if (v.is_str()) return JsVal{std::string("string")};
                if (v.is_fn()) return JsVal{std::string("function")};
                return JsVal{std::string("object")};
            }
            if (e.text == "new") {
                // e.g., new Error('msg') -> invokes Error
                return eval_expr(*e.a, env, lim);
            }
            auto v = eval_expr(*e.a, env, lim);
            if (e.text == "!") return JsVal{!v.truthy()};
            if (e.text == "-") return JsVal{-(v.is_num() ? std::get<double>(v.v) : 0.0)};
            if (e.text == "+") return JsVal{v.is_num() ? std::get<double>(v.v) : 0.0};
            throw JsError("Unknown unary op");
        }
        case Expr::Kind::Binary: {
            if (e.text == "&&") {
                auto l = eval_expr(*e.a, env, lim);
                return l.truthy() ? eval_expr(*e.b, env, lim) : l;
            }
            if (e.text == "||") {
                auto l = eval_expr(*e.a, env, lim);
                return l.truthy() ? l : eval_expr(*e.b, env, lim);
            }
            if (e.text == "??") {
                auto l = eval_expr(*e.a, env, lim);
                return (l.is_undef() || l.is_null()) ? eval_expr(*e.b, env, lim) : l;
            }
            auto l = eval_expr(*e.a, env, lim);
            auto r = eval_expr(*e.b, env, lim);
            auto strict_eq = [](const JsVal& a, const JsVal& b) -> bool {
                if (a.v.index() != b.v.index()) return false;
                if (a.is_undef() || a.is_null()) return true;
                if (a.is_bool()) return std::get<bool>(a.v) == std::get<bool>(b.v);
                if (a.is_num()) return std::get<double>(a.v) == std::get<double>(b.v);
                if (a.is_str()) return std::get<std::string>(a.v) == std::get<std::string>(b.v);
                if (a.is_obj()) return std::get<ObjPtr>(a.v).get() == std::get<ObjPtr>(b.v).get();
                if (a.is_arr()) return std::get<ArrPtr>(a.v).get() == std::get<ArrPtr>(b.v).get();
                if (a.is_fn()) return std::get<FnPtr>(a.v).get() == std::get<FnPtr>(b.v).get();
                return false;
            };
            if (e.text == "===" || e.text == "==") return JsVal{strict_eq(l, r)};
            if (e.text == "!==" || e.text == "!=") return JsVal{!strict_eq(l, r)};
            if (e.text == "+") {
                if (l.is_str() || r.is_str()) {
                    std::string cat = l.to_str();
                    cat += r.to_str();
                    lim.tick(cat.size());
                    return JsVal{std::move(cat)};
                }
                return JsVal{(l.is_num() ? std::get<double>(l.v) : 0.0) + (r.is_num() ? std::get<double>(r.v) : 0.0)};
            }
            double ln = l.is_num() ? std::get<double>(l.v) : 0.0;
            double rn = r.is_num() ? std::get<double>(r.v) : 0.0;
            if (e.text == "-") return JsVal{ln - rn};
            if (e.text == "*") return JsVal{ln * rn};
            if (e.text == "/") return JsVal{ln / rn};
            if (e.text == "%") return JsVal{std::fmod(ln, rn)};
            if (e.text == "<") return JsVal{ln < rn};
            if (e.text == "<=") return JsVal{ln <= rn};
            if (e.text == ">") return JsVal{ln > rn};
            if (e.text == ">=") return JsVal{ln >= rn};
            throw JsError("Unknown binary operator: " + e.text);
        }
        case Expr::Kind::Cond: {
            auto c = eval_expr(*e.a, env, lim);
            return c.truthy() ? eval_expr(*e.b, env, lim) : eval_expr(*e.c, env, lim);
        }
        case Expr::Kind::Assign: {
            auto rhs = eval_expr(*e.b, env, lim);
            if (e.a->kind == Expr::Kind::Ident) {
                if (e.text == "+=") {
                    auto cur = env->get(e.a->text);
                    if (cur.is_str() || rhs.is_str()) {
                        std::string cat = cur.to_str();
                        cat += rhs.to_str();
                        lim.tick(cat.size());
                        rhs = JsVal{std::move(cat)};
                    } else {
                        rhs = JsVal{(cur.is_num() ? std::get<double>(cur.v) : 0.0) + (rhs.is_num() ? std::get<double>(rhs.v) : 0.0)};
                    }
                } else if (e.text == "-=") {
                    auto cur = env->get(e.a->text);
                    rhs = JsVal{(cur.is_num() ? std::get<double>(cur.v) : 0.0) - (rhs.is_num() ? std::get<double>(rhs.v) : 0.0)};
                }
                env->assign(e.a->text, rhs);
                return rhs;
            }
            if (e.a->kind == Expr::Kind::Member) {
                auto recv = eval_expr(*e.a->a, env, lim);
                if (!recv.is_obj()) throw JsError("Cannot set property on non-object");
                std::get<ObjPtr>(recv.v)->set(e.a->text, rhs);
                return rhs;
            }
            throw JsError("Invalid assignment target");
        }
    }
    return JsVal{};
}

[[nodiscard]] ExecFlow exec_stmt(const Stmt& s, const std::shared_ptr<Env>& env, RuntimeLimits& lim, std::optional<JsVal>* out_export) {
    lim.tick();
    switch (s.kind) {
        case Stmt::Kind::Block: {
            auto blk_env = std::make_shared<Env>();
            blk_env->parent = env;
            return exec_stmts(s.block, blk_env, lim, nullptr);
        }
        case Stmt::Kind::VarDecl: {
            JsVal init = s.expr ? eval_expr(*s.expr, env, lim) : JsVal{};
            env->define(s.name, std::move(init), s.is_const);
            return ExecFlow{};
        }
        case Stmt::Kind::ExprStmt:
            if (s.expr) (void)eval_expr(*s.expr, env, lim);
            return ExecFlow{};
        case Stmt::Kind::ReturnStmt:
            return ExecFlow{ExecFlow::Kind::Return, s.expr ? eval_expr(*s.expr, env, lim) : JsVal{}};
        case Stmt::Kind::BreakStmt:
            return ExecFlow{ExecFlow::Kind::Break, {}};
        case Stmt::Kind::ContinueStmt:
            return ExecFlow{ExecFlow::Kind::Continue, {}};
        case Stmt::Kind::ThrowStmt: {
            auto ex = s.expr ? eval_expr(*s.expr, env, lim) : JsVal{};
            throw JsError(ex.to_str());
        }
        case Stmt::Kind::IfStmt:
            if (eval_expr(*s.expr, env, lim).truthy()) return exec_stmt(*s.then_s, env, lim, nullptr);
            if (s.else_s) return exec_stmt(*s.else_s, env, lim, nullptr);
            return ExecFlow{};
        case Stmt::Kind::WhileStmt:
            while (eval_expr(*s.expr, env, lim).truthy()) {
                auto flow = exec_stmt(*s.then_s, env, lim, nullptr);
                if (flow.kind == ExecFlow::Kind::Break) break;
                if (flow.kind == ExecFlow::Kind::Return) return flow;
            }
            return ExecFlow{};
        case Stmt::Kind::DoWhileStmt:
            do {
                auto flow = exec_stmt(*s.then_s, env, lim, nullptr);
                if (flow.kind == ExecFlow::Kind::Break) break;
                if (flow.kind == ExecFlow::Kind::Return) return flow;
            } while (eval_expr(*s.expr, env, lim).truthy());
            return ExecFlow{};
        case Stmt::Kind::ForClassicStmt: {
            auto loop_env = std::make_shared<Env>();
            loop_env->parent = env;
            if (s.init_s) {
                auto iflow = exec_stmt(*s.init_s, loop_env, lim, nullptr);
                if (iflow.kind != ExecFlow::Kind::Normal) return iflow;
            }
            while (!s.expr || eval_expr(*s.expr, loop_env, lim).truthy()) {
                auto flow = exec_stmt(*s.then_s, loop_env, lim, nullptr);
                if (flow.kind == ExecFlow::Kind::Break) break;
                if (flow.kind == ExecFlow::Kind::Return) return flow;
                if (s.expr2) (void)eval_expr(*s.expr2, loop_env, lim);
            }
            return ExecFlow{};
        }
        case Stmt::Kind::ForOfStmt: {
            auto seq = eval_expr(*s.expr, env, lim);
            if (!seq.is_arr()) throw JsError("for-of requires iterable array");
            for (const auto& item : std::get<ArrPtr>(seq.v)->items) {
                auto loop_env = std::make_shared<Env>();
                loop_env->parent = env;
                loop_env->vars.reserve(1);
                loop_env->define(s.name, item, true);
                auto flow = exec_stmt(*s.then_s, loop_env, lim, nullptr);
                if (flow.kind == ExecFlow::Kind::Break) break;
                if (flow.kind == ExecFlow::Kind::Return) return flow;
            }
            return ExecFlow{};
        }
        case Stmt::Kind::ForInStmt: {
            auto obj = eval_expr(*s.expr, env, lim);
            if (obj.is_obj()) {
                for (const auto& [k, _] : std::get<ObjPtr>(obj.v)->props) {
                    auto loop_env = std::make_shared<Env>();
                    loop_env->parent = env;
                    loop_env->vars.reserve(1);
                    loop_env->define(s.name, JsVal{k}, true);
                    auto flow = exec_stmt(*s.then_s, loop_env, lim, nullptr);
                    if (flow.kind == ExecFlow::Kind::Break) break;
                    if (flow.kind == ExecFlow::Kind::Return) return flow;
                }
            }
            return ExecFlow{};
        }
        case Stmt::Kind::TryStmt: {
            ExecFlow flow{};
            std::exception_ptr uncaught;
            try {
                flow = exec_stmt(*s.then_s, env, lim, nullptr);
            } catch (const JsError& err) {
                if (s.else_s) {
                    auto catch_env = std::make_shared<Env>();
                    catch_env->parent = env;
                    if (!s.name.empty()) {
                        auto eobj = std::make_shared<JsObj>();
                        eobj->set("message", JsVal{std::string(err.what())});
                        catch_env->define(s.name, JsVal{std::move(eobj)}, false);
                    }
                    flow = exec_stmt(*s.else_s, catch_env, lim, nullptr);
                } else {
                    uncaught = std::current_exception();
                }
            }
            if (s.finally_s) {
                auto fflow = exec_stmt(*s.finally_s, env, lim, nullptr);
                if (fflow.kind != ExecFlow::Kind::Normal) return fflow;
            }
            if (uncaught) std::rethrow_exception(uncaught);
            return flow;
        }
        case Stmt::Kind::ExportDefault:
            if (!out_export || out_export->has_value()) throw JsError("Invalid export default");
            *out_export = eval_expr(*s.expr, env, lim);
            return ExecFlow{};
    }
    return ExecFlow{};
}

ExecFlow exec_stmts(std::span<const StmtPtr> stmts, const std::shared_ptr<Env>& env, RuntimeLimits& lim, std::optional<JsVal>* out_export) {
    for (const auto& st : stmts) {
        auto flow = exec_stmt(*st, env, lim, out_export);
        if (flow.kind != ExecFlow::Kind::Normal) return flow;
    }
    return ExecFlow{};
}

JsVal json_to_js(const json::Value& jv) {
    if (jv.is_null()) return JsVal{nullptr};
    if (jv.is_bool()) return JsVal{jv.as_bool()};
    if (jv.is_number()) return JsVal{jv.as_f64()};
    if (jv.is_string()) return JsVal{std::string(jv.as_str())};
    if (jv.is_array()) {
        auto a = std::make_shared<JsArr>();
        for (const auto& el : jv.as_array()) a->items.push_back(json_to_js(el));
        return JsVal{a};
    }
    auto o = std::make_shared<JsObj>();
    for (const auto& [k, v] : jv.as_object()) o->set(k, json_to_js(v));
    return JsVal{o};
}

json::Value js_to_json(const JsVal& v, int depth = 0) {
    if (depth > 16 || v.is_undef() || v.is_null()) return json::Value(nullptr);
    if (v.is_bool()) return json::Value(std::get<bool>(v.v));
    if (v.is_num()) {
        double d = std::get<double>(v.v);
        if (std::floor(d) == d && std::abs(d) < 1e15) return json::Value(static_cast<std::int64_t>(d));
        return json::Value(d);
    }
    if (v.is_str()) return json::Value(std::get<std::string>(v.v));
    if (v.is_arr()) {
        json::Array arr;
        for (const auto& el : std::get<ArrPtr>(v.v)->items) arr.push_back(js_to_json(el, depth + 1));
        return json::Value(std::move(arr));
    }
    if (v.is_obj()) {
        json::Object obj;
        for (const auto& [k, val] : std::get<ObjPtr>(v.v)->props) obj.emplace_back(k, js_to_json(val, depth + 1));
        return json::Value(std::move(obj));
    }
    return json::Value(nullptr);
}

std::shared_ptr<Env> build_deterministic_globals() {
    auto g = std::make_shared<Env>();

    auto err_fn = std::make_shared<JsFn>();
    err_fn->native = [](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
        return JsVal{args.empty() ? std::string("Error") : args[0].to_str()};
    };
    g->define("Error", JsVal{err_fn}, true);

    auto str_fn = std::make_shared<JsFn>();
    str_fn->native = [](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
        return JsVal{args.empty() ? std::string() : args[0].to_str()};
    };
    g->define("String", JsVal{str_fn}, true);

    auto num_fn = std::make_shared<JsFn>();
    num_fn->native = [](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
        if (args.empty()) return JsVal{0.0};
        if (args[0].is_num()) return args[0];
        if (args[0].is_bool()) return JsVal{std::get<bool>(args[0].v) ? 1.0 : 0.0};
        return JsVal{std::strtod(args[0].to_str().c_str(), nullptr)};
    };
    g->define("Number", JsVal{num_fn}, true);

    auto regex_fn = std::make_shared<JsFn>();
    regex_fn->native = [](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
        std::string pat = args.empty() ? "" : args[0].to_str();
        std::string flags = args.size() >= 2 ? args[1].to_str() : "";
        if (pat.size() > 1024) throw JsError("RegExp pattern too long");
        auto opt = std::regex::ECMAScript;
        if (flags.find('i') != std::string::npos) opt |= std::regex::icase;
        std::shared_ptr<const std::regex> compiled;
        try {
            compiled = std::make_shared<std::regex>(pat, opt);
        } catch (const std::regex_error&) {
            throw JsError("Invalid RegExp pattern");
        }
        auto re_obj = std::make_shared<JsObj>();
        auto test_fn = std::make_shared<JsFn>();
        test_fn->native = [compiled = std::move(compiled)](RuntimeLimits& l, std::span<const JsVal> ta) -> JsVal {
            if (ta.empty()) {
                l.tick(0);
                return JsVal{std::regex_search(std::string_view{}.begin(), std::string_view{}.end(), *compiled)};
            }
            if (auto* ps = std::get_if<std::string>(&ta[0].v)) {
                if (ps->size() > 16384) throw JsError("RegExp input too long");
                l.tick(ps->size());
                return JsVal{std::regex_search(*ps, *compiled)};
            }
            std::string input = ta[0].to_str();
            if (input.size() > 16384) throw JsError("RegExp input too long");
            l.tick(input.size());
            return JsVal{std::regex_search(input, *compiled)};
        };
        re_obj->set("test", JsVal{std::move(test_fn)});
        re_obj->set("source", JsVal{std::move(pat)});
        return JsVal{std::move(re_obj)};
    };
    g->define("RegExp", JsVal{regex_fn}, true);

    auto json_ns = std::make_shared<JsObj>();
    auto jparse = std::make_shared<JsFn>();
    jparse->native = [](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
        if (args.empty()) throw JsError("JSON.parse requires input");
        auto p = json::parse(args[0].to_str());
        if (!p) throw JsError("Invalid JSON");
        return json_to_js(*p);
    };
    auto jstr = std::make_shared<JsFn>();
    jstr->native = [](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
        return JsVal{args.empty() ? std::string("null") : json::stringify(js_to_json(args[0]))};
    };
    json_ns->set("parse", JsVal{jparse});
    json_ns->set("stringify", JsVal{jstr});
    json_ns->frozen = true;
    g->define("JSON", JsVal{json_ns}, true);

    auto obj_ns = std::make_shared<JsObj>();
    auto freeze_fn = std::make_shared<JsFn>();
    freeze_fn->native = [](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
        if (args.empty()) return JsVal{};
        if (args[0].is_obj()) std::get<ObjPtr>(args[0].v)->frozen = true;
        else if (args[0].is_arr()) std::get<ArrPtr>(args[0].v)->frozen = true;
        return args[0];
    };
    obj_ns->set("freeze", JsVal{freeze_fn});

    auto has_own_fn = std::make_shared<JsFn>();
    has_own_fn->native = [](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
        if (args.size() < 2 || !args[0].is_obj()) return JsVal{false};
        return JsVal{std::get<ObjPtr>(args[0].v)->has_own(args[1].to_str())};
    };
    obj_ns->set("hasOwn", JsVal{has_own_fn});

    auto keys_fn = std::make_shared<JsFn>();
    keys_fn->native = [](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
        auto arr = std::make_shared<JsArr>();
        if (!args.empty() && args[0].is_obj()) {
            for (const auto& [k, _] : std::get<ObjPtr>(args[0].v)->props) {
                arr->items.push_back(JsVal{k});
            }
        }
        return JsVal{arr};
    };
    obj_ns->set("keys", JsVal{keys_fn});
    obj_ns->frozen = true;
    g->define("Object", JsVal{obj_ns}, true);

    auto reflect_ns = std::make_shared<JsObj>();
    reflect_ns->set("ownKeys", JsVal{keys_fn});
    reflect_ns->frozen = true;
    g->define("Reflect", JsVal{reflect_ns}, true);

    // Deterministic Math: Math.random throws 'unavailable' matching V2 PurePluginInterpreter Bootstrap
    auto math_ns = std::make_shared<JsObj>();
    auto add_math1 = [&](std::string_view name, double (*fn)(double)) {
        auto f = std::make_shared<JsFn>();
        f->native = [fn](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
            return JsVal{fn(a.empty() || !a[0].is_num() ? 0.0 : std::get<double>(a[0].v))};
        };
        math_ns->set(name, JsVal{f});
    };
    add_math1("floor", std::floor);
    add_math1("ceil", std::ceil);
    add_math1("round", std::round);
    add_math1("trunc", std::trunc);
    add_math1("abs", std::fabs);
    add_math1("sqrt", std::sqrt);
    auto mmin = std::make_shared<JsFn>();
    mmin->native = [](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
        double m = a.empty() ? 0.0 : (a[0].is_num() ? std::get<double>(a[0].v) : 0.0);
        for (std::size_t i = 1; i < a.size(); ++i) if (a[i].is_num()) m = std::min(m, std::get<double>(a[i].v));
        return JsVal{m};
    };
    auto mmax = std::make_shared<JsFn>();
    mmax->native = [](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
        double m = a.empty() ? 0.0 : (a[0].is_num() ? std::get<double>(a[0].v) : 0.0);
        for (std::size_t i = 1; i < a.size(); ++i) if (a[i].is_num()) m = std::max(m, std::get<double>(a[i].v));
        return JsVal{m};
    };
    math_ns->set("min", JsVal{mmin});
    math_ns->set("max", JsVal{mmax});
    auto math_rand = std::make_shared<JsFn>();
    math_rand->native = [](RuntimeLimits&, std::span<const JsVal>) -> JsVal {
        throw JsError("unavailable");
    };
    math_ns->set("random", JsVal{math_rand});
    math_ns->frozen = true;
    g->define("Math", JsVal{math_ns}, true);

    return g;
}

} // namespace

std::optional<std::string> run_pure_plugin(const PurePluginRequest& req) {
    if (req.id.empty() || req.id.size() > 128 || req.source.empty() ||
        req.source.size() > MaxSourceBytes || req.markdown.size() > MaxMarkdownBytes ||
        req.timeout_ms < 1 || req.timeout_ms > 250 ||
        !is_valid_utf8(req.id) || !is_valid_utf8(req.source) || !is_valid_utf8(req.markdown)) {
        return std::nullopt;
    }

    try {
        RuntimeLimits lim{};
        lim.deadline_ns = monotonic_ns() + static_cast<std::int64_t>(req.timeout_ms) * 1'000'000LL;
        lim.approx_bytes = req.source.size() + req.markdown.size();

        auto toks = tokenize(req.source);
        JsParser parser(std::move(toks));
        auto stmts = parser.parse_module();

        auto env = build_deterministic_globals();
        std::optional<JsVal> default_export;
        (void)exec_stmts(stmts, env, lim, &default_export);

        if (!default_export || !default_export->is_obj()) return std::nullopt;
        auto def = std::get<ObjPtr>(default_export->v);

        // Exact V2 PurePluginInterpreter.__fsusRun contract enforcement:
        if (!def->has_own("id")) return std::nullopt;
        auto id_val = def->get("id");
        if (!id_val.is_str() || std::get<std::string>(id_val.v) != req.id) return std::nullopt;
        for (const auto& [k, _] : def->props) {
            if (k != "id" && k != "hooks" && k != "activate") return std::nullopt;
        }

        FnPtr registered_handler;
        auto register_on = [&](const std::string& hook_name, const JsVal& handler) {
            if (hook_name != PureRenderHook || !handler.is_fn() || registered_handler) {
                throw JsError("registration");
            }
            registered_handler = std::get<FnPtr>(handler.v);
        };

        if (def->has_own("hooks")) {
            auto hooks_val = def->get("hooks");
            if (!hooks_val.is_obj()) return std::nullopt;
            for (const auto& [hk, hv] : std::get<ObjPtr>(hooks_val.v)->props) {
                register_on(hk, hv);
            }
        }
        if (def->has_own("activate")) {
            auto act_val = def->get("activate");
            if (!act_val.is_fn()) return std::nullopt;
            auto hooks_api = std::make_shared<JsObj>();
            auto on_fn = std::make_shared<JsFn>();
            on_fn->native = [&](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
                if (args.size() < 2 || !args[0].is_str()) throw JsError("registration");
                register_on(std::get<std::string>(args[0].v), args[1]);
                return JsVal{};
            };
            hooks_api->set("on", JsVal{on_fn});
            hooks_api->frozen = true;
            auto cfg_obj = std::make_shared<JsObj>();
            cfg_obj->frozen = true;
            auto act_ctx = std::make_shared<JsObj>();
            act_ctx->set("hooks", JsVal{hooks_api});
            act_ctx->set("config", JsVal{cfg_obj});
            act_ctx->frozen = true;
            std::array<JsVal, 1> act_args = {JsVal{act_ctx}};
            (void)invoke_fn(std::get<FnPtr>(act_val.v), act_args, lim);
        }
        if (!registered_handler) return std::nullopt;

        auto next_fn = std::make_shared<JsFn>();
        next_fn->native = [md = req.markdown](RuntimeLimits&, std::span<const JsVal> args) -> JsVal {
            JsVal val = (args.empty() || args[0].is_undef()) ? JsVal{md} : args[0];
            auto res = std::make_shared<JsObj>();
            res->set("continue", JsVal{true});
            res->set("value", std::move(val));
            return JsVal{res};
        };

        auto empty_items = std::make_shared<JsObj>();
        empty_items->frozen = true;
        auto cur_hooks = std::make_shared<JsObj>();
        cur_hooks->set("current", JsVal{std::string(PureRenderHook)});
        cur_hooks->frozen = true;

        auto hook_ctx = std::make_shared<JsObj>();
        hook_ctx->set("hookName", JsVal{std::string(PureRenderHook)});
        hook_ctx->set("payload", JsVal{req.markdown});
        hook_ctx->set("items", JsVal{empty_items});
        hook_ctx->set("hooks", JsVal{cur_hooks});
        hook_ctx->set("next", JsVal{next_fn});
        hook_ctx->frozen = true;

        std::array<JsVal, 1> run_args = {JsVal{hook_ctx}};
        JsVal raw = invoke_fn(registered_handler, run_args, lim);

        std::string final_md;
        if (raw.is_undef()) {
            final_md = req.markdown;
        } else if (raw.is_str()) {
            final_md = std::get<std::string>(raw.v);
        } else if (raw.is_obj()) {
            auto ro = std::get<ObjPtr>(raw.v);
            auto cont = ro->get("continue");
            auto val = ro->get("value");
            if (!cont.is_bool() || !std::get<bool>(cont.v) || !val.is_str()) return std::nullopt;
            final_md = std::get<std::string>(val.v);
        } else {
            return std::nullopt;
        }

        if (final_md.size() > MaxMarkdownBytes || final_md.find('\0') != std::string::npos || !is_valid_utf8(final_md)) {
            return std::nullopt;
        }
        return final_md;
    } catch (...) {
        return std::nullopt;
    }
}

int execute_pure_plugin_stdio(std::span<const std::uint8_t> json_request_bytes, std::vector<std::uint8_t>& out_markdown) {
    constexpr std::size_t MaximumRequest = (MaxMarkdownBytes + MaxSourceBytes) * 6 + 4096;
    if (json_request_bytes.empty() || json_request_bytes.size() > MaximumRequest) return 2;

    auto parsed = json::parse(json_request_bytes, json::ParseOptions{.max_depth = 4, .reject_duplicate_keys = true});
    if (!parsed || !parsed->is_object()) return 2;

    const auto& obj = parsed->as_object();
    if (obj.size() != 4) return 2; // Disallow unmapped or missing members

    PurePluginRequest req{};
    bool has_id = false, has_source = false, has_md = false, has_timeout = false;
    for (const auto& [k, v] : obj) {
        if ((k == "id" || k == "Id") && v.is_string()) { req.id = std::string(v.as_str()); has_id = true; }
        else if ((k == "source" || k == "Source") && v.is_string()) { req.source = std::string(v.as_str()); has_source = true; }
        else if ((k == "markdown" || k == "Markdown") && v.is_string()) { req.markdown = std::string(v.as_str()); has_md = true; }
        else if ((k == "timeoutMs" || k == "TimeoutMs") && v.is_int()) { req.timeout_ms = static_cast<int>(v.as_i64()); has_timeout = true; }
        else return 2;
    }
    if (!has_id || !has_source || !has_md || !has_timeout) return 2;

    auto res = run_pure_plugin(req);
    if (!res) return 2;
    out_markdown.assign(res->begin(), res->end());
    return 0;
}

JsHookResult run_v1_plugin_hook(const JsHookRequest& req) {
    JsHookResult out{};
    if (req.source.empty() || req.source.size() > MaxSourceBytes || req.hook_name.empty()) {
        out.error = "Invalid JS plugin source or hook name.";
        return out;
    }
    try {
        RuntimeLimits lim{};
        lim.deadline_ns = monotonic_ns() + static_cast<std::int64_t>(std::clamp(req.timeout_ms, 1, 1000)) * 1'000'000LL;
        lim.approx_bytes = req.source.size() + req.payload_json.size();

        auto toks = tokenize(req.source);
        JsParser parser(std::move(toks));
        auto stmts = parser.parse_module();

        auto env = build_deterministic_globals();
        std::optional<JsVal> default_export;
        (void)exec_stmts(stmts, env, lim, &default_export);

        if (!default_export || !default_export->is_obj()) {
            out.error = "JS plugin must export default object.";
            return out;
        }
        auto def = std::get<ObjPtr>(default_export->v);
        FnPtr handler;
        if (def->has_own("hooks")) {
            auto hv = def->get("hooks");
            if (hv.is_obj()) {
                auto fnv = std::get<ObjPtr>(hv.v)->get(req.hook_name);
                if (fnv.is_fn()) handler = std::get<FnPtr>(fnv.v);
            }
        }
        if (!handler && def->has_own("activate")) {
            auto act = def->get("activate");
            if (act.is_fn()) {
                auto hapi = std::make_shared<JsObj>();
                auto on_fn = std::make_shared<JsFn>();
                on_fn->native = [&](RuntimeLimits&, std::span<const JsVal> a) -> JsVal {
                    if (a.size() >= 2 && a[0].is_str() && std::get<std::string>(a[0].v) == req.hook_name && a[1].is_fn()) {
                        handler = std::get<FnPtr>(a[1].v);
                    }
                    return JsVal{};
                };
                hapi->set("on", JsVal{on_fn});
                auto act_ctx = std::make_shared<JsObj>();
                act_ctx->set("hooks", JsVal{hapi});
                std::array<JsVal, 1> aa = {JsVal{act_ctx}};
                (void)invoke_fn(std::get<FnPtr>(act.v), aa, lim);
            }
        }
        if (!handler) {
            out.ok = true;
            out.result_json = req.payload_json.empty() ? "null" : req.payload_json;
            return out;
        }

        auto hctx = std::make_shared<JsObj>();
        hctx->set("pluginId", JsVal{req.plugin_id});
        hctx->set("hook", JsVal{req.hook_name});
        if (auto pdoc = json::parse(req.payload_json)) hctx->set("payload", json_to_js(*pdoc));
        else hctx->set("payload", JsVal{req.payload_json});
        if (auto cdoc = json::parse(req.config_json)) hctx->set("config", json_to_js(*cdoc));
        auto cap_obj = std::make_shared<JsObj>();
        for (const auto& c : req.capabilities) cap_obj->set(c, JsVal{true});
        hctx->set("capabilities", JsVal{cap_obj});

        std::array<JsVal, 1> hargs = {JsVal{hctx}};
        JsVal res = invoke_fn(handler, hargs, lim);
        out.ok = true;
        out.result_json = json::stringify(js_to_json(res));
        return out;
    } catch (const std::exception& ex) {
        out.error = ex.what();
        return out;
    }
}

} // namespace fsus::js
