module fsus.lua;

import std;
import fsus.types;
import fsus.json;

namespace fsus::lua {

namespace {

constexpr std::array<std::string_view, 29> kV1Hooks = {
    "markdown.render.before",
    "markdown.render.after",
    "article.publish.before",
    "article.publish.after",
    "article.update.before",
    "article.update.after",
    "article.delete.before",
    "article.delete.after",
    "article.read.before",
    "article.read.after",
    "comment.submit.before",
    "comment.submit.after",
    "comment.moderate.before",
    "comment.moderate.after",
    "comment.anonymous.before",
    "comment.anonymous.after",
    "search.query.before",
    "search.query.after",
    "feed.generate.before",
    "feed.generate.after",
    "sitemap.generate.after",
    "waf.request.inspect",
    "waf.risk.score",
    "auth.login.after",
    "auth.logout.after",
    "theme.render.head",
    "theme.render.footer",
    "telemetry.rum.ingest",
    "cron.tick",
};

constexpr std::array<std::string_view, 17> kV1Caps = {
    "markdown.read",
    "markdown.transform",
    "article.meta.read",
    "article.meta.write",
    "comment.read",
    "comment.filter",
    "comment.moderate",
    "search.query",
    "feed.transform",
    "theme.inject.head",
    "theme.inject.footer",
    "waf.inspect",
    "waf.score",
    "telemetry.read",
    "config.read",
    "cache.read",
    "audit.emit",
};

struct LuaError : std::runtime_error {
    explicit LuaError(std::string_view m) : std::runtime_error(std::string(m)) {}
};

struct LuaLimits {
    std::int64_t deadline_ns = 0;
    std::size_t steps = 0;
    std::size_t approx_bytes = 0;
    std::size_t depth = 0;

    void tick(std::size_t mem = 0) {
        if (++steps > MaxLuaInstructions) throw LuaError("Lua instruction quota exceeded");
        approx_bytes += mem;
        if (approx_bytes > MaxLuaMemoryBytes) throw LuaError("Lua memory quota exceeded");
        if ((steps & 255u) == 0 && monotonic_ns() > deadline_ns) throw LuaError("Lua timeout exceeded");
    }
};

struct LuaVal;
struct LuaTable;
struct LuaFn;

using TablePtr = std::shared_ptr<LuaTable>;
using FnPtr = std::shared_ptr<LuaFn>;

struct LuaNil {};

struct LuaVal {
    std::variant<LuaNil, bool, double, std::string, TablePtr, FnPtr> v{LuaNil{}};

    [[nodiscard]] bool is_nil() const noexcept { return std::holds_alternative<LuaNil>(v); }
    [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(v); }
    [[nodiscard]] bool is_num() const noexcept { return std::holds_alternative<double>(v); }
    [[nodiscard]] bool is_str() const noexcept { return std::holds_alternative<std::string>(v); }
    [[nodiscard]] bool is_table() const noexcept { return std::holds_alternative<TablePtr>(v); }
    [[nodiscard]] bool is_fn() const noexcept { return std::holds_alternative<FnPtr>(v); }

    [[nodiscard]] bool truthy() const noexcept {
        if (is_nil()) return false;
        if (auto* b = std::get_if<bool>(&v)) return *b;
        return true; // in Lua, 0 and "" are truthy!
    }

    [[nodiscard]] std::optional<double> try_as_num() const noexcept {
        if (auto* d = std::get_if<double>(&v)) return *d;
        if (auto* s = std::get_if<std::string>(&v)) {
            if (s->empty()) return std::nullopt;
            char* end = nullptr;
            double d = std::strtod(s->c_str(), &end);
            if (end && *end == '\0' && end != s->c_str()) return d;
        }
        return std::nullopt;
    }

    [[nodiscard]] double as_num() const {
        if (auto d = try_as_num()) return *d;
        throw LuaError("Expected number");
    }

    [[nodiscard]] std::string to_str() const {
        if (is_nil()) return "nil";
        if (auto* b = std::get_if<bool>(&v)) return *b ? "true" : "false";
        if (auto* d = std::get_if<double>(&v)) {
            if (std::floor(*d) == *d && std::abs(*d) < 1e15) {
                return std::to_string(static_cast<std::int64_t>(*d));
            }
            return std::format("{}", *d);
        }
        if (auto* s = std::get_if<std::string>(&v)) return *s;
        if (is_table()) return "table";
        return "function";
    }
};

[[nodiscard]] bool lua_eq(const LuaVal& a, const LuaVal& b) noexcept {
    if (a.v.index() != b.v.index()) return false;
    if (a.is_nil()) return true;
    if (a.is_bool()) return std::get<bool>(a.v) == std::get<bool>(b.v);
    if (a.is_num()) return std::get<double>(a.v) == std::get<double>(b.v);
    if (a.is_str()) return std::get<std::string>(a.v) == std::get<std::string>(b.v);
    if (a.is_table()) return std::get<TablePtr>(a.v).get() == std::get<TablePtr>(b.v).get();
    return std::get<FnPtr>(a.v).get() == std::get<FnPtr>(b.v).get();
}

struct LuaKeyHash {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv) ^ 0x9e3779b97f4a7c15ULL;
    }

    [[nodiscard]] std::size_t operator()(const LuaVal& k) const noexcept {
        if (auto* s = std::get_if<std::string>(&k.v)) return (*this)(std::string_view(*s));
        if (auto* d = std::get_if<double>(&k.v)) {
            double norm = (*d == 0.0) ? 0.0 : *d;
            std::uint64_t bits = std::bit_cast<std::uint64_t>(norm);
            bits ^= bits >> 33;
            bits *= 0xff51afd7ed558ccdULL;
            bits ^= bits >> 33;
            return static_cast<std::size_t>(bits) ^ 0x517cc1b727220a95ULL;
        }
        if (auto* b = std::get_if<bool>(&k.v)) return *b ? 0x10001ULL : 0x10000ULL;
        if (auto* t = std::get_if<TablePtr>(&k.v)) return std::hash<const void*>{}(t->get()) ^ 0x20000ULL;
        if (auto* f = std::get_if<FnPtr>(&k.v)) return std::hash<const void*>{}(f->get()) ^ 0x30000ULL;
        return 0;
    }
};

struct LuaKeyEq {
    using is_transparent = void;

    [[nodiscard]] bool operator()(const LuaVal& a, const LuaVal& b) const noexcept {
        return lua_eq(a, b);
    }
    [[nodiscard]] bool operator()(const LuaVal& a, std::string_view b) const noexcept {
        if (auto* s = std::get_if<std::string>(&a.v)) return *s == b;
        return false;
    }
    [[nodiscard]] bool operator()(std::string_view a, const LuaVal& b) const noexcept {
        if (auto* s = std::get_if<std::string>(&b.v)) return a == *s;
        return false;
    }
};

struct LuaTable {
    static constexpr std::size_t kMaxEntries = 65536;
    std::vector<LuaVal> array_part; // 1-indexed positive integers: key i -> array_part[i - 1]
    std::size_t array_non_nil = 0;
    std::vector<std::pair<LuaVal, LuaVal>> hash_entries;
    std::unordered_map<LuaVal, std::size_t, LuaKeyHash, LuaKeyEq> hash_index;
    TablePtr metatable;

    [[nodiscard]] static std::size_t try_array_index(const LuaVal& key) noexcept {
        if (auto* d = std::get_if<double>(&key.v)) {
            if (*d >= 1.0 && *d <= static_cast<double>(kMaxEntries) && std::floor(*d) == *d) {
                return static_cast<std::size_t>(*d);
            }
        }
        return 0;
    }

    [[nodiscard]] std::size_t total_size() const noexcept {
        return array_non_nil + hash_entries.size();
    }

    [[nodiscard]] LuaVal rawget_sv(std::string_view key) const {
        if (hash_index.empty()) return LuaVal{};
        if (auto it = hash_index.find(key); it != hash_index.end()) {
            return hash_entries[it->second].second;
        }
        return LuaVal{};
    }

    [[nodiscard]] LuaVal rawget(const LuaVal& key) const {
        if (key.is_nil()) return LuaVal{};
        if (const std::size_t idx = try_array_index(key); idx != 0 && idx <= array_part.size()) {
            return array_part[idx - 1];
        }
        if (hash_index.empty()) return LuaVal{};
        if (auto it = hash_index.find(key); it != hash_index.end()) {
            return hash_entries[it->second].second;
        }
        return LuaVal{};
    }

    void erase_hash_idx(std::size_t idx) {
        const std::size_t last = hash_entries.size() - 1;
        hash_index.erase(hash_entries[idx].first);
        if (idx != last) {
            hash_entries[idx] = std::move(hash_entries[last]);
            hash_index[hash_entries[idx].first] = idx;
        }
        hash_entries.pop_back();
    }

    void absorb_contiguous_hash_keys() {
        while (!hash_index.empty() && array_part.size() < kMaxEntries) {
            LuaVal next_k{static_cast<double>(array_part.size() + 1)};
            auto it = hash_index.find(next_k);
            if (it == hash_index.end()) break;
            std::size_t hidx = it->second;
            LuaVal moved_val = std::move(hash_entries[hidx].second);
            erase_hash_idx(hidx);
            array_part.push_back(std::move(moved_val));
            ++array_non_nil;
        }
    }

    void rawset(const LuaVal& key, LuaVal val) {
        if (key.is_nil()) throw LuaError("table index is nil");
        if (auto* d = std::get_if<double>(&key.v); d && std::isnan(*d)) {
            throw LuaError("table index is NaN");
        }
        if (const std::size_t idx = try_array_index(key); idx != 0) {
            if (idx <= array_part.size()) {
                const bool was_nil = array_part[idx - 1].is_nil();
                if (val.is_nil()) {
                    if (!was_nil) {
                        array_part[idx - 1] = LuaVal{};
                        --array_non_nil;
                        while (!array_part.empty() && array_part.back().is_nil()) {
                            array_part.pop_back();
                        }
                    }
                } else {
                    if (was_nil) {
                        if (total_size() >= kMaxEntries) throw LuaError("Table size limit exceeded");
                        ++array_non_nil;
                    }
                    array_part[idx - 1] = std::move(val);
                }
                return;
            }
            if (idx == array_part.size() + 1) {
                if (val.is_nil()) return;
                if (total_size() >= kMaxEntries) throw LuaError("Table size limit exceeded");
                array_part.push_back(std::move(val));
                ++array_non_nil;
                absorb_contiguous_hash_keys();
                return;
            }
        }
        if (auto it = hash_index.find(key); it != hash_index.end()) {
            if (val.is_nil()) {
                erase_hash_idx(it->second);
            } else {
                hash_entries[it->second].second = std::move(val);
            }
            return;
        }
        if (!val.is_nil()) {
            if (total_size() >= kMaxEntries) throw LuaError("Table size limit exceeded");
            const std::size_t new_idx = hash_entries.size();
            hash_entries.emplace_back(key, std::move(val));
            hash_index.emplace(hash_entries[new_idx].first, new_idx);
        }
    }

    [[nodiscard]] std::int64_t array_len() const noexcept {
        if (array_non_nil == array_part.size()) {
            return static_cast<std::int64_t>(array_part.size());
        }
        std::size_t n = 0;
        while (n < array_part.size() && !array_part[n].is_nil()) ++n;
        return static_cast<std::int64_t>(n);
    }

    [[nodiscard]] std::pair<LuaVal, LuaVal> next_pair(const LuaVal& prev_key) const {
        auto first_hash = [&]() -> std::pair<LuaVal, LuaVal> {
            if (hash_entries.empty()) return {LuaVal{}, LuaVal{}};
            return hash_entries[0];
        };
        if (prev_key.is_nil()) {
            for (std::size_t i = 0; i < array_part.size(); ++i) {
                if (!array_part[i].is_nil()) return {LuaVal{static_cast<double>(i + 1)}, array_part[i]};
            }
            return first_hash();
        }
        if (const std::size_t idx = try_array_index(prev_key); idx != 0 && idx <= array_part.size()) {
            for (std::size_t i = idx; i < array_part.size(); ++i) {
                if (!array_part[i].is_nil()) return {LuaVal{static_cast<double>(i + 1)}, array_part[i]};
            }
            return first_hash();
        }
        if (auto it = hash_index.find(prev_key); it != hash_index.end()) {
            const std::size_t next_i = it->second + 1;
            if (next_i < hash_entries.size()) return hash_entries[next_i];
        }
        return {LuaVal{}, LuaVal{}};
    }
};

struct LuaEnv {
    std::shared_ptr<LuaEnv> parent;
    std::vector<std::pair<std::string, LuaVal>> locals;
    TablePtr globals;

    void define_local(std::string name, LuaVal val) {
        for (auto& [k, v] : locals) {
            if (k == name) {
                v = std::move(val);
                return;
            }
        }
        locals.emplace_back(std::move(name), std::move(val));
    }

    [[nodiscard]] LuaVal get(std::string_view name) const {
        for (const LuaEnv* e = this; e != nullptr; e = e->parent.get()) {
            for (const auto& [k, v] : e->locals) {
                if (k == name) return v;
            }
        }
        return globals ? globals->rawget_sv(name) : LuaVal{};
    }

    void set(const std::string& name, LuaVal val) {
        for (LuaEnv* e = this; e != nullptr; e = e->parent.get()) {
            for (auto& [k, v] : e->locals) {
                if (k == name) {
                    v = std::move(val);
                    return;
                }
            }
        }
        if (globals) globals->rawset(LuaVal{name}, std::move(val));
    }
};

// AST
struct Expr;
struct Stmt;
using ExprPtr = std::shared_ptr<Expr>;
using StmtPtr = std::shared_ptr<Stmt>;

struct LuaFn {
    std::vector<std::string> params;
    bool vararg = false;
    std::vector<StmtPtr> body;
    std::shared_ptr<LuaEnv> closure;
    std::function<std::vector<LuaVal>(LuaLimits&, std::span<const LuaVal>)> native;
};

struct Expr {
    enum class Kind {
        Lit, Ident, Vararg, Unary, Binary, Call, MethodCall, Index, TableLit, FnLit
    } kind = Kind::Lit;
    LuaVal lit;
    std::string op_or_name;
    ExprPtr lhs, rhs;
    std::vector<ExprPtr> args;
    std::vector<std::pair<ExprPtr, ExprPtr>> table_fields; // key (null => array), val
    std::vector<std::string> fn_params;
    bool fn_vararg = false;
    std::vector<StmtPtr> fn_body;
};

struct Stmt {
    enum class Kind {
        LocalAssign, Assign, ExprCall, If, While, Repeat, ForNum, ForIn, Return, Break, DoBlock
    } kind = Kind::DoBlock;
    std::vector<std::string> names;
    std::vector<ExprPtr> targets;
    std::vector<ExprPtr> values;
    ExprPtr cond, start_e, stop_e, step_e;
    std::vector<StmtPtr> body;
    std::vector<std::pair<ExprPtr, std::vector<StmtPtr>>> elseifs;
    std::vector<StmtPtr> else_body;
};

// Lexer
enum class TokKind {
    Eof, Num, Str, Ident, Punct,
    And, Break, Do, Else, Elseif, End, False, For, Function, If, In, Local, Nil, Not, Or, Repeat, Return, Then, True, Until, While
};

struct Tok {
    TokKind kind = TokKind::Eof;
    std::string text;
};

[[nodiscard]] std::vector<Tok> lex_lua(std::string_view src) {
    std::vector<Tok> out;
    std::size_t i = 0, n = src.size();
    while (i < n) {
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { ++i; continue; }
        // Comments -- or --[[ ... ]]
        if (c == '-' && i + 1 < n && src[i + 1] == '-') {
            i += 2;
            if (i + 1 < n && src[i] == '[' && src[i + 1] == '[') {
                i += 2;
                auto close = src.find("]]", i);
                i = (close == std::string_view::npos) ? n : close + 2;
            } else {
                while (i < n && src[i] != '\n') ++i;
            }
            continue;
        }
        // Long string [[ ... ]]
        if (c == '[' && i + 1 < n && src[i + 1] == '[') {
            i += 2;
            if (i < n && src[i] == '\n') ++i;
            auto close = src.find("]]", i);
            if (close == std::string_view::npos) throw LuaError("Unterminated long string");
            out.push_back({TokKind::Str, std::string(src.substr(i, close - i))});
            i = close + 2;
            continue;
        }
        if (c == '"' || c == '\'') {
            char q = c; ++i;
            std::string s;
            while (i < n && src[i] != q) {
                if (src[i] == '\\' && i + 1 < n) {
                    ++i;
                    char e = src[i++];
                    if (e == 'n') s.push_back('\n');
                    else if (e == 'r') s.push_back('\r');
                    else if (e == 't') s.push_back('\t');
                    else if (e == '\\') s.push_back('\\');
                    else if (e == '"') s.push_back('"');
                    else if (e == '\'') s.push_back('\'');
                    else s.push_back(e);
                } else {
                    s.push_back(src[i++]);
                }
            }
            if (i >= n) throw LuaError("Unterminated string");
            ++i;
            out.push_back({TokKind::Str, std::move(s)});
            continue;
        }
        if ((c >= '0' && c <= '9') || (c == '.' && i + 1 < n && src[i + 1] >= '0' && src[i + 1] <= '9')) {
            std::size_t st = i;
            if (c == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
                i += 2;
                while (i < n && std::isxdigit(static_cast<unsigned char>(src[i]))) ++i;
            } else {
                while (i < n && ((src[i] >= '0' && src[i] <= '9') || src[i] == '.')) ++i;
                if (i < n && (src[i] == 'e' || src[i] == 'E')) {
                    ++i;
                    if (i < n && (src[i] == '+' || src[i] == '-')) ++i;
                    while (i < n && src[i] >= '0' && src[i] <= '9') ++i;
                }
            }
            out.push_back({TokKind::Num, std::string(src.substr(st, i - st))});
            continue;
        }
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            std::size_t st = i;
            while (i < n && (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '_')) ++i;
            std::string id(src.substr(st, i - st));
            TokKind k = TokKind::Ident;
            if (id == "and") k = TokKind::And;
            else if (id == "break") k = TokKind::Break;
            else if (id == "do") k = TokKind::Do;
            else if (id == "else") k = TokKind::Else;
            else if (id == "elseif") k = TokKind::Elseif;
            else if (id == "end") k = TokKind::End;
            else if (id == "false") k = TokKind::False;
            else if (id == "for") k = TokKind::For;
            else if (id == "function") k = TokKind::Function;
            else if (id == "if") k = TokKind::If;
            else if (id == "in") k = TokKind::In;
            else if (id == "local") k = TokKind::Local;
            else if (id == "nil") k = TokKind::Nil;
            else if (id == "not") k = TokKind::Not;
            else if (id == "or") k = TokKind::Or;
            else if (id == "repeat") k = TokKind::Repeat;
            else if (id == "return") k = TokKind::Return;
            else if (id == "then") k = TokKind::Then;
            else if (id == "true") k = TokKind::True;
            else if (id == "until") k = TokKind::Until;
            else if (id == "while") k = TokKind::While;
            out.push_back({k, std::move(id)});
            continue;
        }
        // Multi-char punctuators
        if (i + 2 < n && src.substr(i, 3) == "...") { out.push_back({TokKind::Punct, "..."}); i += 3; continue; }
        if (i + 1 < n) {
            std::string_view two = src.substr(i, 2);
            if (two == "==" || two == "~=" || two == "<=" || two == ">=" || two == ".." || two == "//" || two == "<<" || two == ">>") {
                out.push_back({TokKind::Punct, std::string(two)});
                i += 2;
                continue;
            }
        }
        out.push_back({TokKind::Punct, std::string(1, src[i++])});
    }
    out.push_back({TokKind::Eof, ""});
    return out;
}

class LuaParser {
public:
    explicit LuaParser(std::vector<Tok> toks) : t_(std::move(toks)) {}

    std::vector<StmtPtr> parse_chunk() {
        auto stmts = parse_block({TokKind::Eof});
        if (peek().kind != TokKind::Eof) throw LuaError("Unexpected token: " + peek().text);
        return stmts;
    }

private:
    std::vector<Tok> t_;
    std::size_t p_ = 0;

    const Tok& peek(std::size_t off = 0) const { return (p_ + off < t_.size()) ? t_[p_ + off] : t_.back(); }
    const Tok& next() { return t_[p_ < t_.size() - 1 ? p_++ : p_]; }
    bool eat(TokKind k) { if (peek().kind == k) { ++p_; return true; } return false; }
    bool eat_p(std::string_view s) { if (peek().kind == TokKind::Punct && peek().text == s) { ++p_; return true; } return false; }
    void req(TokKind k, std::string_view msg) { if (!eat(k)) throw LuaError(msg); }
    void req_p(std::string_view s) { if (!eat_p(s)) throw LuaError(std::format("Expected '{}'", s)); }

    std::vector<StmtPtr> parse_block(std::initializer_list<TokKind> stops) {
        std::vector<StmtPtr> stmts;
        while (true) {
            while (eat_p(";")) {}
            bool stop = false;
            for (auto sk : stops) if (peek().kind == sk) { stop = true; break; }
            if (stop || peek().kind == TokKind::Eof) break;
            stmts.push_back(parse_stmt());
        }
        return stmts;
    }

    ExprPtr parse_fn_body(bool inject_self = false) {
        auto fn = std::make_shared<Expr>();
        fn->kind = Expr::Kind::FnLit;
        if (inject_self) fn->fn_params.push_back("self");
        req_p("(");
        if (!eat_p(")")) {
            while (true) {
                if (eat_p("...")) { fn->fn_vararg = true; req_p(")"); break; }
                if (peek().kind != TokKind::Ident) throw LuaError("Expected parameter name");
                fn->fn_params.push_back(next().text);
                if (eat_p(")")) break;
                req_p(",");
            }
        }
        fn->fn_body = parse_block({TokKind::End});
        req(TokKind::End, "Expected 'end' to close function");
        return fn;
    }

    StmtPtr parse_stmt() {
        if (eat(TokKind::Local)) {
            if (eat(TokKind::Function)) {
                if (peek().kind != TokKind::Ident) throw LuaError("Expected local function name");
                std::string fname = next().text;
                auto s = std::make_shared<Stmt>();
                s->kind = Stmt::Kind::LocalAssign;
                s->names.push_back(fname);
                s->values.push_back(parse_fn_body(false));
                return s;
            }
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::LocalAssign;
            while (true) {
                if (peek().kind != TokKind::Ident) throw LuaError("Expected variable name");
                s->names.push_back(next().text);
                if (!eat_p(",")) break;
            }
            if (eat_p("=")) {
                while (true) {
                    s->values.push_back(parse_expr());
                    if (!eat_p(",")) break;
                }
            }
            return s;
        }
        if (eat(TokKind::Function)) {
            if (peek().kind != TokKind::Ident) throw LuaError("Expected function name");
            auto target = std::make_shared<Expr>();
            target->kind = Expr::Kind::Ident;
            target->op_or_name = next().text;
            bool is_method = false;
            while (eat_p(".")) {
                auto idx = std::make_shared<Expr>();
                idx->kind = Expr::Kind::Index;
                idx->lhs = target;
                auto k = std::make_shared<Expr>(); k->kind = Expr::Kind::Lit; k->lit = LuaVal{next().text};
                idx->rhs = k;
                target = idx;
            }
            if (eat_p(":")) {
                is_method = true;
                auto idx = std::make_shared<Expr>();
                idx->kind = Expr::Kind::Index;
                idx->lhs = target;
                auto k = std::make_shared<Expr>(); k->kind = Expr::Kind::Lit; k->lit = LuaVal{next().text};
                idx->rhs = k;
                target = idx;
            }
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Assign;
            s->targets.push_back(target);
            s->values.push_back(parse_fn_body(is_method));
            return s;
        }
        if (eat(TokKind::If)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::If;
            s->cond = parse_expr();
            req(TokKind::Then, "Expected 'then'");
            s->body = parse_block({TokKind::Elseif, TokKind::Else, TokKind::End});
            while (eat(TokKind::Elseif)) {
                auto ec = parse_expr();
                req(TokKind::Then, "Expected 'then'");
                auto eb = parse_block({TokKind::Elseif, TokKind::Else, TokKind::End});
                s->elseifs.emplace_back(std::move(ec), std::move(eb));
            }
            if (eat(TokKind::Else)) s->else_body = parse_block({TokKind::End});
            req(TokKind::End, "Expected 'end'");
            return s;
        }
        if (eat(TokKind::While)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::While;
            s->cond = parse_expr();
            req(TokKind::Do, "Expected 'do'");
            s->body = parse_block({TokKind::End});
            req(TokKind::End, "Expected 'end'");
            return s;
        }
        if (eat(TokKind::Repeat)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Repeat;
            s->body = parse_block({TokKind::Until});
            req(TokKind::Until, "Expected 'until'");
            s->cond = parse_expr();
            return s;
        }
        if (eat(TokKind::Do)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::DoBlock;
            s->body = parse_block({TokKind::End});
            req(TokKind::End, "Expected 'end'");
            return s;
        }
        if (eat(TokKind::For)) {
            if (peek().kind != TokKind::Ident) throw LuaError("Expected loop variable");
            std::string first_var = next().text;
            if (eat_p("=")) {
                auto s = std::make_shared<Stmt>();
                s->kind = Stmt::Kind::ForNum;
                s->names.push_back(first_var);
                s->start_e = parse_expr();
                req_p(",");
                s->stop_e = parse_expr();
                if (eat_p(",")) s->step_e = parse_expr();
                req(TokKind::Do, "Expected 'do'");
                s->body = parse_block({TokKind::End});
                req(TokKind::End, "Expected 'end'");
                return s;
            }
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ForIn;
            s->names.push_back(first_var);
            while (eat_p(",")) s->names.push_back(next().text);
            req(TokKind::In, "Expected 'in'");
            while (true) {
                s->values.push_back(parse_expr());
                if (!eat_p(",")) break;
            }
            req(TokKind::Do, "Expected 'do'");
            s->body = parse_block({TokKind::End});
            req(TokKind::End, "Expected 'end'");
            return s;
        }
        if (eat(TokKind::Return)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Return;
            auto k = peek().kind;
            if (k != TokKind::End && k != TokKind::Else && k != TokKind::Elseif && k != TokKind::Until && k != TokKind::Eof && !(k == TokKind::Punct && peek().text == ";")) {
                while (true) {
                    s->values.push_back(parse_expr());
                    if (!eat_p(",")) break;
                }
            }
            eat_p(";");
            return s;
        }
        if (eat(TokKind::Break)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Break;
            return s;
        }

        // Assignment or function call
        auto first = parse_suffixed();
        if (eat_p(",") || (peek().kind == TokKind::Punct && peek().text == "=")) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Assign;
            s->targets.push_back(first);
            while (peek().kind != TokKind::Punct || peek().text != "=") {
                s->targets.push_back(parse_suffixed());
                if (!eat_p(",")) break;
            }
            req_p("=");
            while (true) {
                s->values.push_back(parse_expr());
                if (!eat_p(",")) break;
            }
            return s;
        }
        auto s = std::make_shared<Stmt>();
        s->kind = Stmt::Kind::ExprCall;
        s->cond = first;
        return s;
    }

    ExprPtr parse_expr(int min_prec = 1) {
        auto left = parse_unary();
        while (true) {
            int prec = 0;
            bool right_assoc = false;
            std::string op;
            const auto& tk = peek();
            if (tk.kind == TokKind::Or) { prec = 1; op = "or"; }
            else if (tk.kind == TokKind::And) { prec = 2; op = "and"; }
            else if (tk.kind == TokKind::Punct) {
                if (tk.text == "==" || tk.text == "~=" || tk.text == "<" || tk.text == "<=" || tk.text == ">" || tk.text == ">=") { prec = 3; op = tk.text; }
                else if (tk.text == "|") { prec = 4; op = tk.text; }
                else if (tk.text == "~") { prec = 5; op = tk.text; }
                else if (tk.text == "&") { prec = 6; op = tk.text; }
                else if (tk.text == "<<" || tk.text == ">>") { prec = 7; op = tk.text; }
                else if (tk.text == "..") { prec = 8; right_assoc = true; op = tk.text; }
                else if (tk.text == "+" || tk.text == "-") { prec = 9; op = tk.text; }
                else if (tk.text == "*" || tk.text == "/" || tk.text == "//" || tk.text == "%") { prec = 10; op = tk.text; }
                else if (tk.text == "^") { prec = 12; right_assoc = true; op = tk.text; }
            }
            if (prec < min_prec) break;
            ++p_;
            auto right = parse_expr(right_assoc ? prec : prec + 1);
            auto bin = std::make_shared<Expr>();
            bin->kind = Expr::Kind::Binary;
            bin->op_or_name = std::move(op);
            bin->lhs = std::move(left);
            bin->rhs = std::move(right);
            left = std::move(bin);
        }
        return left;
    }

    ExprPtr parse_unary() {
        if (eat(TokKind::Not) || eat_p("-") || eat_p("#") || eat_p("~")) {
            std::string op = t_[p_ - 1].text;
            auto u = std::make_shared<Expr>();
            u->kind = Expr::Kind::Unary;
            u->op_or_name = std::move(op);
            u->lhs = parse_expr(11);
            return u;
        }
        return parse_suffixed();
    }

    ExprPtr parse_suffixed() {
        auto e = parse_primary();
        while (true) {
            if (eat_p(".")) {
                auto idx = std::make_shared<Expr>();
                idx->kind = Expr::Kind::Index;
                idx->lhs = std::move(e);
                auto k = std::make_shared<Expr>(); k->kind = Expr::Kind::Lit; k->lit = LuaVal{next().text};
                idx->rhs = std::move(k);
                e = std::move(idx);
            } else if (eat_p("[")) {
                auto idx = std::make_shared<Expr>();
                idx->kind = Expr::Kind::Index;
                idx->lhs = std::move(e);
                idx->rhs = parse_expr();
                req_p("]");
                e = std::move(idx);
            } else if (eat_p(":")) {
                std::string mname = next().text;
                auto call = std::make_shared<Expr>();
                call->kind = Expr::Kind::MethodCall;
                call->lhs = std::move(e);
                call->op_or_name = std::move(mname);
                call->args = parse_call_args();
                e = std::move(call);
            } else if ((peek().kind == TokKind::Punct && (peek().text == "(" || peek().text == "{")) || peek().kind == TokKind::Str) {
                auto call = std::make_shared<Expr>();
                call->kind = Expr::Kind::Call;
                call->lhs = std::move(e);
                call->args = parse_call_args();
                e = std::move(call);
            } else {
                break;
            }
        }
        return e;
    }

    std::vector<ExprPtr> parse_call_args() {
        std::vector<ExprPtr> args;
        if (eat_p("(")) {
            if (!eat_p(")")) {
                while (true) {
                    args.push_back(parse_expr());
                    if (eat_p(")")) break;
                    req_p(",");
                }
            }
        } else if (peek().kind == TokKind::Str) {
            auto s = std::make_shared<Expr>(); s->kind = Expr::Kind::Lit; s->lit = LuaVal{next().text};
            args.push_back(std::move(s));
        } else if (peek().kind == TokKind::Punct && peek().text == "{") {
            args.push_back(parse_table_lit());
        } else {
            throw LuaError("Expected call arguments");
        }
        return args;
    }

    ExprPtr parse_table_lit() {
        req_p("{");
        auto tbl = std::make_shared<Expr>();
        tbl->kind = Expr::Kind::TableLit;
        while (!eat_p("}")) {
            if (eat_p("[")) {
                auto k = parse_expr();
                req_p("]");
                req_p("=");
                auto v = parse_expr();
                tbl->table_fields.emplace_back(std::move(k), std::move(v));
            } else if (peek().kind == TokKind::Ident && peek(1).kind == TokKind::Punct && peek(1).text == "=") {
                auto k = std::make_shared<Expr>(); k->kind = Expr::Kind::Lit; k->lit = LuaVal{next().text};
                req_p("=");
                auto v = parse_expr();
                tbl->table_fields.emplace_back(std::move(k), std::move(v));
            } else {
                tbl->table_fields.emplace_back(nullptr, parse_expr());
            }
            if (!eat_p(",") && !eat_p(";")) {
                req_p("}");
                break;
            }
        }
        return tbl;
    }

    ExprPtr parse_primary() {
        const auto& tk = peek();
        if (eat(TokKind::Nil)) { auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Lit; return e; }
        if (eat(TokKind::True)) { auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Lit; e->lit = LuaVal{true}; return e; }
        if (eat(TokKind::False)) { auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Lit; e->lit = LuaVal{false}; return e; }
        if (tk.kind == TokKind::Num) {
            std::string s = next().text;
            double d = std::strtod(s.c_str(), nullptr);
            auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Lit; e->lit = LuaVal{d}; return e;
        }
        if (tk.kind == TokKind::Str) {
            auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Lit; e->lit = LuaVal{next().text}; return e;
        }
        if (eat_p("...")) { auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Vararg; return e; }
        if (eat(TokKind::Function)) return parse_fn_body(false);
        if (tk.kind == TokKind::Punct && tk.text == "{") return parse_table_lit();
        if (eat_p("(")) {
            auto inner = parse_expr();
            req_p(")");
            return inner;
        }
        if (tk.kind == TokKind::Ident) {
            auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Ident; e->op_or_name = next().text; return e;
        }
        throw LuaError("Unexpected token in Lua expression: " + tk.text);
    }
};

struct ExecFlow {
    enum class Kind : std::uint8_t { Normal, Break, Return } kind = Kind::Normal;
    std::vector<LuaVal> vals;
};

std::vector<LuaVal> eval_multi(const Expr& e, const std::shared_ptr<LuaEnv>& env, LuaLimits& lim, const std::vector<LuaVal>& varargs);
LuaVal eval_one(const Expr& e, const std::shared_ptr<LuaEnv>& env, LuaLimits& lim, const std::vector<LuaVal>& varargs);
[[nodiscard]] ExecFlow exec_block(std::span<const StmtPtr> stmts, const std::shared_ptr<LuaEnv>& env, LuaLimits& lim, const std::vector<LuaVal>& varargs);

std::vector<LuaVal> invoke_lua(const LuaVal& callee, std::span<const LuaVal> args, LuaLimits& lim) {
    lim.tick();
    if (!callee.is_fn()) throw LuaError("Attempt to call non-function value");
    if (++lim.depth > MaxLuaRecursionDepth) throw LuaError("Lua recursion depth exceeded");
    struct Guard { std::size_t& d; ~Guard() { --d; } } g{lim.depth};

    auto fn = std::get<FnPtr>(callee.v);
    if (fn->native) return fn->native(lim, args);

    auto call_env = std::make_shared<LuaEnv>();
    call_env->parent = fn->closure;
    call_env->globals = fn->closure ? fn->closure->globals : nullptr;
    call_env->locals.reserve(fn->params.size());
    for (std::size_t i = 0; i < fn->params.size(); ++i) {
        call_env->define_local(fn->params[i], i < args.size() ? args[i] : LuaVal{});
    }
    std::vector<LuaVal> vargs;
    if (fn->vararg && args.size() > fn->params.size()) {
        vargs.assign(args.begin() + static_cast<std::ptrdiff_t>(fn->params.size()), args.end());
    }
    ExecFlow flow = exec_block(fn->body, call_env, lim, vargs);
    if (flow.kind == ExecFlow::Kind::Return) return std::move(flow.vals);
    return {};
}

LuaVal table_get_sv(const LuaVal& obj, std::string_view key, LuaLimits& lim) {
    if (obj.is_table()) {
        auto t = std::get<TablePtr>(obj.v);
        LuaVal v = t->rawget_sv(key);
        if (!v.is_nil()) return v;
        if (t->metatable) {
            LuaVal idx = t->metatable->rawget_sv("__index");
            if (idx.is_table()) return table_get_sv(idx, key, lim);
            if (idx.is_fn()) {
                std::array<LuaVal, 2> a = {obj, LuaVal{std::string(key)}};
                auto r = invoke_lua(idx, a, lim);
                return r.empty() ? LuaVal{} : std::move(r[0]);
            }
        }
        return LuaVal{};
    }
    throw LuaError("Attempt to index non-table value");
}

LuaVal table_get(const LuaVal& obj, const LuaVal& key, LuaLimits& lim) {
    if (obj.is_table()) {
        auto t = std::get<TablePtr>(obj.v);
        LuaVal v = t->rawget(key);
        if (!v.is_nil()) return v;
        if (t->metatable) {
            LuaVal idx = t->metatable->rawget_sv("__index");
            if (idx.is_table()) return table_get(idx, key, lim);
            if (idx.is_fn()) {
                std::array<LuaVal, 2> a = {obj, key};
                auto r = invoke_lua(idx, a, lim);
                return r.empty() ? LuaVal{} : std::move(r[0]);
            }
        }
        return LuaVal{};
    }
    throw LuaError("Attempt to index non-table value");
}

void table_set(const LuaVal& obj, const LuaVal& key, LuaVal val, LuaLimits& lim) {
    if (!obj.is_table()) throw LuaError("Attempt to index non-table value");
    auto t = std::get<TablePtr>(obj.v);
    if (t->metatable && t->rawget(key).is_nil()) {
        LuaVal ni = t->metatable->rawget_sv("__newindex");
        if (ni.is_fn()) {
            std::array<LuaVal, 3> a = {obj, key, std::move(val)};
            (void)invoke_lua(ni, a, lim);
            return;
        }
    }
    t->rawset(key, std::move(val));
}

[[nodiscard]] bool is_multi_expr(const Expr& e) noexcept {
    return e.kind == Expr::Kind::Call || e.kind == Expr::Kind::MethodCall || e.kind == Expr::Kind::Vararg;
}

std::vector<LuaVal> eval_call_expr(const Expr& e, const std::shared_ptr<LuaEnv>& env, LuaLimits& lim, const std::vector<LuaVal>& varargs) {
    auto fn = eval_one(*e.lhs, env, lim, varargs);
    const std::size_t n = e.args.size();
    if (n == 0) return invoke_lua(fn, {}, lim);
    if (n <= 6 && !is_multi_expr(*e.args[n - 1])) {
        std::array<LuaVal, 6> sargs;
        for (std::size_t i = 0; i < n; ++i) sargs[i] = eval_one(*e.args[i], env, lim, varargs);
        return invoke_lua(fn, std::span<const LuaVal>(sargs.data(), n), lim);
    }
    std::vector<LuaVal> args;
    args.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        if (i + 1 == n) {
            auto mv = eval_multi(*e.args[i], env, lim, varargs);
            for (auto& v : mv) args.push_back(std::move(v));
        } else {
            args.push_back(eval_one(*e.args[i], env, lim, varargs));
        }
    }
    return invoke_lua(fn, args, lim);
}

std::vector<LuaVal> eval_method_call_expr(const Expr& e, const std::shared_ptr<LuaEnv>& env, LuaLimits& lim, const std::vector<LuaVal>& varargs) {
    auto recv = eval_one(*e.lhs, env, lim, varargs);
    LuaVal fn = recv.is_str()
        ? table_get_sv(env->globals->rawget_sv("string"), e.op_or_name, lim)
        : table_get_sv(recv, e.op_or_name, lim);
    const std::size_t n = e.args.size();
    if (n <= 5 && (n == 0 || !is_multi_expr(*e.args[n - 1]))) {
        std::array<LuaVal, 6> sargs;
        sargs[0] = std::move(recv);
        for (std::size_t i = 0; i < n; ++i) sargs[i + 1] = eval_one(*e.args[i], env, lim, varargs);
        return invoke_lua(fn, std::span<const LuaVal>(sargs.data(), n + 1), lim);
    }
    std::vector<LuaVal> args;
    args.reserve(n + 1);
    args.push_back(std::move(recv));
    for (std::size_t i = 0; i < n; ++i) {
        if (i + 1 == n) {
            auto mv = eval_multi(*e.args[i], env, lim, varargs);
            for (auto& v : mv) args.push_back(std::move(v));
        } else {
            args.push_back(eval_one(*e.args[i], env, lim, varargs));
        }
    }
    return invoke_lua(fn, args, lim);
}

LuaVal eval_one(const Expr& e, const std::shared_ptr<LuaEnv>& env, LuaLimits& lim, const std::vector<LuaVal>& varargs) {
    lim.tick();
    switch (e.kind) {
        case Expr::Kind::Lit: return e.lit;
        case Expr::Kind::Ident: return env->get(e.op_or_name);
        case Expr::Kind::Vararg: return varargs.empty() ? LuaVal{} : varargs[0];
        case Expr::Kind::FnLit: {
            auto fn = std::make_shared<LuaFn>();
            fn->params = e.fn_params;
            fn->vararg = e.fn_vararg;
            fn->body = e.fn_body;
            fn->closure = env;
            return LuaVal{std::move(fn)};
        }
        case Expr::Kind::TableLit: {
            auto tbl = std::make_shared<LuaTable>();
            std::int64_t arr_idx = 1;
            for (const auto& [k, v] : e.table_fields) {
                if (!k) {
                    tbl->rawset(LuaVal{static_cast<double>(arr_idx++)}, eval_one(*v, env, lim, varargs));
                } else {
                    tbl->rawset(eval_one(*k, env, lim, varargs), eval_one(*v, env, lim, varargs));
                }
            }
            lim.tick(tbl->total_size() * 32);
            return LuaVal{std::move(tbl)};
        }
        case Expr::Kind::Index: {
            auto obj = eval_one(*e.lhs, env, lim, varargs);
            if (e.rhs->kind == Expr::Kind::Lit && e.rhs->lit.is_str()) {
                const auto& ks = std::get<std::string>(e.rhs->lit.v);
                if (obj.is_str()) {
                    return table_get_sv(env->globals->rawget_sv("string"), ks, lim);
                }
                return table_get_sv(obj, ks, lim);
            }
            auto key = eval_one(*e.rhs, env, lim, varargs);
            if (obj.is_str()) {
                return table_get(env->globals->rawget_sv("string"), key, lim);
            }
            return table_get(obj, key, lim);
        }
        case Expr::Kind::Call: {
            auto mv = eval_call_expr(e, env, lim, varargs);
            return mv.empty() ? LuaVal{} : std::move(mv[0]);
        }
        case Expr::Kind::MethodCall: {
            auto mv = eval_method_call_expr(e, env, lim, varargs);
            return mv.empty() ? LuaVal{} : std::move(mv[0]);
        }
        case Expr::Kind::Unary: {
            auto v = eval_one(*e.lhs, env, lim, varargs);
            if (e.op_or_name == "not") return LuaVal{!v.truthy()};
            if (e.op_or_name == "-") return LuaVal{-v.as_num()};
            if (e.op_or_name == "~") return LuaVal{static_cast<double>(~static_cast<std::int64_t>(v.as_num()))};
            if (e.op_or_name == "#") {
                if (v.is_str()) return LuaVal{static_cast<double>(std::get<std::string>(v.v).size())};
                if (v.is_table()) return LuaVal{static_cast<double>(std::get<TablePtr>(v.v)->array_len())};
                throw LuaError("Attempt to get length of unsupported type");
            }
            return LuaVal{};
        }
        case Expr::Kind::Binary: {
            const auto& op = e.op_or_name;
            if (op == "and") {
                auto l = eval_one(*e.lhs, env, lim, varargs);
                return l.truthy() ? eval_one(*e.rhs, env, lim, varargs) : l;
            }
            if (op == "or") {
                auto l = eval_one(*e.lhs, env, lim, varargs);
                return l.truthy() ? l : eval_one(*e.rhs, env, lim, varargs);
            }
            auto l = eval_one(*e.lhs, env, lim, varargs);
            auto r = eval_one(*e.rhs, env, lim, varargs);
            if (op == "==") return LuaVal{lua_eq(l, r)};
            if (op == "~=") return LuaVal{!lua_eq(l, r)};
            if (op == "..") {
                std::string s = l.to_str();
                s += r.to_str();
                lim.tick(s.size());
                return LuaVal{std::move(s)};
            }
            if (op == "<" || op == "<=" || op == ">" || op == ">=") {
                if (l.is_str() && r.is_str()) {
                    const auto& ls = std::get<std::string>(l.v);
                    const auto& rs = std::get<std::string>(r.v);
                    bool b = (op == "<") ? (ls < rs) : (op == "<=") ? (ls <= rs) : (op == ">") ? (ls > rs) : (ls >= rs);
                    return LuaVal{b};
                }
                double ld = l.as_num(), rd = r.as_num();
                bool b = (op == "<") ? (ld < rd) : (op == "<=") ? (ld <= rd) : (op == ">") ? (ld > rd) : (ld >= rd);
                return LuaVal{b};
            }
            double ld = l.as_num(), rd = r.as_num();
            if (op == "+") return LuaVal{ld + rd};
            if (op == "-") return LuaVal{ld - rd};
            if (op == "*") return LuaVal{ld * rd};
            if (op == "/") return LuaVal{ld / rd};
            if (op == "//") return LuaVal{std::floor(ld / rd)};
            if (op == "%") return LuaVal{ld - std::floor(ld / rd) * rd};
            if (op == "^") return LuaVal{std::pow(ld, rd)};
            auto li = static_cast<std::int64_t>(ld);
            auto ri = static_cast<std::int64_t>(rd);
            if (op == "&") return LuaVal{static_cast<double>(li & ri)};
            if (op == "|") return LuaVal{static_cast<double>(li | ri)};
            if (op == "~") return LuaVal{static_cast<double>(li ^ ri)};
            if (op == "<<") return LuaVal{static_cast<double>(li << (ri & 63))};
            if (op == ">>") return LuaVal{static_cast<double>(static_cast<std::uint64_t>(li) >> (ri & 63))};
            throw LuaError("Unsupported binary operator: " + op);
        }
    }
    return LuaVal{};
}

std::vector<LuaVal> eval_multi(const Expr& e, const std::shared_ptr<LuaEnv>& env, LuaLimits& lim, const std::vector<LuaVal>& varargs) {
    if (e.kind == Expr::Kind::Vararg) {
        lim.tick();
        return varargs;
    }
    if (e.kind == Expr::Kind::Call) {
        lim.tick();
        return eval_call_expr(e, env, lim, varargs);
    }
    if (e.kind == Expr::Kind::MethodCall) {
        lim.tick();
        return eval_method_call_expr(e, env, lim, varargs);
    }
    if (e.kind == Expr::Kind::Binary && (e.op_or_name == "and" || e.op_or_name == "or")) {
        lim.tick();
        auto l = eval_one(*e.lhs, env, lim, varargs);
        if (e.op_or_name == "and") {
            return l.truthy() ? eval_multi(*e.rhs, env, lim, varargs) : std::vector<LuaVal>{std::move(l)};
        }
        return l.truthy() ? std::vector<LuaVal>{std::move(l)} : eval_multi(*e.rhs, env, lim, varargs);
    }
    return {eval_one(e, env, lim, varargs)};
}

ExecFlow exec_block(std::span<const StmtPtr> stmts, const std::shared_ptr<LuaEnv>& env, LuaLimits& lim, const std::vector<LuaVal>& varargs) {
    for (const auto& s : stmts) {
        lim.tick();
        switch (s->kind) {
            case Stmt::Kind::LocalAssign: {
                if (s->names.size() == 1 && s->values.size() <= 1) {
                    LuaVal v = s->values.empty() ? LuaVal{} : eval_one(*s->values[0], env, lim, varargs);
                    env->define_local(s->names[0], std::move(v));
                    break;
                }
                std::vector<LuaVal> vals;
                vals.reserve(s->values.size());
                for (std::size_t i = 0; i < s->values.size(); ++i) {
                    if (i + 1 == s->values.size()) {
                        auto mv = eval_multi(*s->values[i], env, lim, varargs);
                        for (auto& v : mv) vals.push_back(std::move(v));
                    } else {
                        vals.push_back(eval_one(*s->values[i], env, lim, varargs));
                    }
                }
                for (std::size_t i = 0; i < s->names.size(); ++i) {
                    env->define_local(s->names[i], i < vals.size() ? std::move(vals[i]) : LuaVal{});
                }
                break;
            }
            case Stmt::Kind::Assign: {
                if (s->targets.size() == 1 && s->values.size() == 1) {
                    LuaVal v = eval_one(*s->values[0], env, lim, varargs);
                    const auto& tgt = s->targets[0];
                    if (tgt->kind == Expr::Kind::Ident) {
                        env->set(tgt->op_or_name, std::move(v));
                    } else if (tgt->kind == Expr::Kind::Index) {
                        auto obj = eval_one(*tgt->lhs, env, lim, varargs);
                        auto key = eval_one(*tgt->rhs, env, lim, varargs);
                        table_set(obj, key, std::move(v), lim);
                    } else {
                        throw LuaError("Invalid assignment target");
                    }
                    break;
                }
                std::vector<LuaVal> vals;
                vals.reserve(s->values.size());
                for (std::size_t i = 0; i < s->values.size(); ++i) {
                    if (i + 1 == s->values.size()) {
                        auto mv = eval_multi(*s->values[i], env, lim, varargs);
                        for (auto& v : mv) vals.push_back(std::move(v));
                    } else {
                        vals.push_back(eval_one(*s->values[i], env, lim, varargs));
                    }
                }
                for (std::size_t i = 0; i < s->targets.size(); ++i) {
                    LuaVal v = i < vals.size() ? std::move(vals[i]) : LuaVal{};
                    const auto& tgt = s->targets[i];
                    if (tgt->kind == Expr::Kind::Ident) {
                        env->set(tgt->op_or_name, std::move(v));
                    } else if (tgt->kind == Expr::Kind::Index) {
                        auto obj = eval_one(*tgt->lhs, env, lim, varargs);
                        auto key = eval_one(*tgt->rhs, env, lim, varargs);
                        table_set(obj, key, std::move(v), lim);
                    } else {
                        throw LuaError("Invalid assignment target");
                    }
                }
                break;
            }
            case Stmt::Kind::ExprCall:
                (void)eval_multi(*s->cond, env, lim, varargs);
                break;
            case Stmt::Kind::DoBlock: {
                auto sub = std::make_shared<LuaEnv>();
                sub->parent = env; sub->globals = env->globals;
                auto flow = exec_block(s->body, sub, lim, varargs);
                if (flow.kind != ExecFlow::Kind::Normal) return flow;
                break;
            }
            case Stmt::Kind::If: {
                if (eval_one(*s->cond, env, lim, varargs).truthy()) {
                    auto sub = std::make_shared<LuaEnv>(); sub->parent = env; sub->globals = env->globals;
                    auto flow = exec_block(s->body, sub, lim, varargs);
                    if (flow.kind != ExecFlow::Kind::Normal) return flow;
                } else {
                    bool matched = false;
                    for (const auto& [ec, eb] : s->elseifs) {
                        if (eval_one(*ec, env, lim, varargs).truthy()) {
                            auto sub = std::make_shared<LuaEnv>(); sub->parent = env; sub->globals = env->globals;
                            auto flow = exec_block(eb, sub, lim, varargs);
                            if (flow.kind != ExecFlow::Kind::Normal) return flow;
                            matched = true;
                            break;
                        }
                    }
                    if (!matched && !s->else_body.empty()) {
                        auto sub = std::make_shared<LuaEnv>(); sub->parent = env; sub->globals = env->globals;
                        auto flow = exec_block(s->else_body, sub, lim, varargs);
                        if (flow.kind != ExecFlow::Kind::Normal) return flow;
                    }
                }
                break;
            }
            case Stmt::Kind::While: {
                while (eval_one(*s->cond, env, lim, varargs).truthy()) {
                    auto sub = std::make_shared<LuaEnv>(); sub->parent = env; sub->globals = env->globals;
                    auto flow = exec_block(s->body, sub, lim, varargs);
                    if (flow.kind == ExecFlow::Kind::Break) break;
                    if (flow.kind == ExecFlow::Kind::Return) return flow;
                }
                break;
            }
            case Stmt::Kind::Repeat: {
                while (true) {
                    auto sub = std::make_shared<LuaEnv>(); sub->parent = env; sub->globals = env->globals;
                    auto flow = exec_block(s->body, sub, lim, varargs);
                    if (flow.kind == ExecFlow::Kind::Break) break;
                    if (flow.kind == ExecFlow::Kind::Return) return flow;
                    if (eval_one(*s->cond, sub, lim, varargs).truthy()) break;
                }
                break;
            }
            case Stmt::Kind::ForNum: {
                double cur = eval_one(*s->start_e, env, lim, varargs).as_num();
                double stop = eval_one(*s->stop_e, env, lim, varargs).as_num();
                double step = s->step_e ? eval_one(*s->step_e, env, lim, varargs).as_num() : 1.0;
                if (step == 0.0) throw LuaError("'for' step is zero");
                while ((step > 0 && cur <= stop) || (step < 0 && cur >= stop)) {
                    auto sub = std::make_shared<LuaEnv>(); sub->parent = env; sub->globals = env->globals;
                    sub->locals.reserve(1);
                    sub->define_local(s->names[0], LuaVal{cur});
                    auto flow = exec_block(s->body, sub, lim, varargs);
                    if (flow.kind == ExecFlow::Kind::Break) break;
                    if (flow.kind == ExecFlow::Kind::Return) return flow;
                    cur += step;
                }
                break;
            }
            case Stmt::Kind::ForIn: {
                std::vector<LuaVal> iter_vals;
                for (const auto& ve : s->values) {
                    auto mv = eval_multi(*ve, env, lim, varargs);
                    for (auto& v : mv) iter_vals.push_back(std::move(v));
                }
                LuaVal iter_fn = iter_vals.size() > 0 ? iter_vals[0] : LuaVal{};
                LuaVal state = iter_vals.size() > 1 ? iter_vals[1] : LuaVal{};
                LuaVal ctrl = iter_vals.size() > 2 ? iter_vals[2] : LuaVal{};
                while (true) {
                    std::array<LuaVal, 2> ia = {state, ctrl};
                    auto res = invoke_lua(iter_fn, ia, lim);
                    if (res.empty() || res[0].is_nil()) break;
                    ctrl = res[0];
                    auto sub = std::make_shared<LuaEnv>(); sub->parent = env; sub->globals = env->globals;
                    sub->locals.reserve(s->names.size());
                    for (std::size_t i = 0; i < s->names.size(); ++i) {
                        sub->define_local(s->names[i], i < res.size() ? res[i] : LuaVal{});
                    }
                    auto flow = exec_block(s->body, sub, lim, varargs);
                    if (flow.kind == ExecFlow::Kind::Break) break;
                    if (flow.kind == ExecFlow::Kind::Return) return flow;
                }
                break;
            }
            case Stmt::Kind::Return: {
                ExecFlow sig;
                sig.kind = ExecFlow::Kind::Return;
                sig.vals.reserve(s->values.size());
                for (std::size_t i = 0; i < s->values.size(); ++i) {
                    if (i + 1 == s->values.size()) {
                        auto mv = eval_multi(*s->values[i], env, lim, varargs);
                        for (auto& v : mv) sig.vals.push_back(std::move(v));
                    } else {
                        sig.vals.push_back(eval_one(*s->values[i], env, lim, varargs));
                    }
                }
                return sig;
            }
            case Stmt::Kind::Break:
                return ExecFlow{ExecFlow::Kind::Break, {}};
        }
    }
    return ExecFlow{};
}

LuaVal json_to_lua(const json::Value& jv) {
    if (jv.is_null()) return LuaVal{};
    if (jv.is_bool()) return LuaVal{jv.as_bool()};
    if (jv.is_number()) return LuaVal{jv.as_f64()};
    if (jv.is_string()) return LuaVal{std::string(jv.as_str())};
    if (jv.is_array()) {
        auto t = std::make_shared<LuaTable>();
        const auto& arr = jv.as_array();
        t->array_part.reserve(arr.size());
        std::int64_t idx = 1;
        for (const auto& el : arr) t->rawset(LuaVal{static_cast<double>(idx++)}, json_to_lua(el));
        return LuaVal{t};
    }
    auto t = std::make_shared<LuaTable>();
    for (const auto& [k, v] : jv.as_object()) t->rawset(LuaVal{k}, json_to_lua(v));
    return LuaVal{t};
}

json::Value lua_to_json(const LuaVal& lv, int depth = 0) {
    if (depth > 16 || lv.is_nil()) return json::Value(nullptr);
    if (lv.is_bool()) return json::Value(std::get<bool>(lv.v));
    if (lv.is_num()) {
        double d = std::get<double>(lv.v);
        if (std::floor(d) == d && std::abs(d) < 1e15) return json::Value(static_cast<std::int64_t>(d));
        return json::Value(d);
    }
    if (lv.is_str()) return json::Value(std::get<std::string>(lv.v));
    if (lv.is_table()) {
        auto t = std::get<TablePtr>(lv.v);
        std::int64_t alen = t->array_len();
        if (alen > 0 && static_cast<std::size_t>(alen) == t->total_size()) {
            json::Array arr;
            arr.reserve(static_cast<std::size_t>(alen));
            for (std::size_t i = 0; i < static_cast<std::size_t>(alen); ++i) {
                arr.push_back(lua_to_json(t->array_part[i], depth + 1));
            }
            return json::Value(std::move(arr));
        }
        json::Object obj;
        obj.reserve(t->total_size());
        for (std::size_t i = 0; i < t->array_part.size(); ++i) {
            if (!t->array_part[i].is_nil()) {
                obj.emplace_back(std::to_string(i + 1), lua_to_json(t->array_part[i], depth + 1));
            }
        }
        for (const auto& [k, v] : t->hash_entries) obj.emplace_back(k.to_str(), lua_to_json(v, depth + 1));
        return json::Value(std::move(obj));
    }
    return json::Value(nullptr);
}

LuaVal make_native(std::function<std::vector<LuaVal>(LuaLimits&, std::span<const LuaVal>)> f) {
    auto fn = std::make_shared<LuaFn>();
    fn->native = std::move(f);
    return LuaVal{fn};
}

TablePtr build_sandbox_globals() {
    auto g = std::make_shared<LuaTable>();

    g->rawset(LuaVal{std::string("type")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.empty() || a[0].is_nil()) return {LuaVal{std::string("nil")}};
        if (a[0].is_bool()) return {LuaVal{std::string("boolean")}};
        if (a[0].is_num()) return {LuaVal{std::string("number")}};
        if (a[0].is_str()) return {LuaVal{std::string("string")}};
        if (a[0].is_table()) return {LuaVal{std::string("table")}};
        return {LuaVal{std::string("function")}};
    }));
    g->rawset(LuaVal{std::string("tostring")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        return {LuaVal{a.empty() ? std::string("nil") : a[0].to_str()}};
    }));
    g->rawset(LuaVal{std::string("tonumber")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.empty()) return {LuaVal{}};
        if (auto n = a[0].try_as_num()) return {LuaVal{*n}};
        return {LuaVal{}};
    }));
    g->rawset(LuaVal{std::string("error")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        throw LuaError(a.empty() ? "Lua error" : a[0].to_str());
    }));
    g->rawset(LuaVal{std::string("assert")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.empty() || !a[0].truthy()) throw LuaError(a.size() >= 2 ? a[1].to_str() : "assertion failed!");
        return std::vector<LuaVal>(a.begin(), a.end());
    }));
    g->rawset(LuaVal{std::string("pcall")}, make_native([](LuaLimits& l, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.empty()) return {LuaVal{false}, LuaVal{std::string("missing function")}};
        try {
            auto r = invoke_lua(a[0], a.subspan(1), l);
            std::vector<LuaVal> out; out.reserve(r.size() + 1);
            out.push_back(LuaVal{true});
            for (auto& v : r) out.push_back(std::move(v));
            return out;
        } catch (const std::exception& ex) {
            return {LuaVal{false}, LuaVal{std::string(ex.what())}};
        }
    }));
    g->rawset(LuaVal{std::string("setmetatable")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.size() < 2 || !a[0].is_table()) throw LuaError("setmetatable expects table");
        std::get<TablePtr>(a[0].v)->metatable = a[1].is_table() ? std::get<TablePtr>(a[1].v) : nullptr;
        return {a[0]};
    }));
    g->rawset(LuaVal{std::string("getmetatable")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.empty() || !a[0].is_table() || !std::get<TablePtr>(a[0].v)->metatable) return {LuaVal{}};
        return {LuaVal{std::get<TablePtr>(a[0].v)->metatable}};
    }));
    g->rawset(LuaVal{std::string("ipairs")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        auto iter = make_native([](LuaLimits&, std::span<const LuaVal> ia) -> std::vector<LuaVal> {
            if (ia.size() < 2 || !ia[0].is_table()) return {LuaVal{}};
            double next_i = ia[1].as_num() + 1.0;
            LuaVal v = std::get<TablePtr>(ia[0].v)->rawget(LuaVal{next_i});
            if (v.is_nil()) return {LuaVal{}};
            return {LuaVal{next_i}, std::move(v)};
        });
        return {std::move(iter), a.empty() ? LuaVal{} : a[0], LuaVal{0.0}};
    }));
    g->rawset(LuaVal{std::string("pairs")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        auto next_fn = make_native([](LuaLimits&, std::span<const LuaVal> ia) -> std::vector<LuaVal> {
            if (ia.empty() || !ia[0].is_table()) return {LuaVal{}};
            auto t = std::get<TablePtr>(ia[0].v);
            LuaVal prev = (ia.size() >= 2) ? ia[1] : LuaVal{};
            auto [k, v] = t->next_pair(prev);
            if (k.is_nil()) return {LuaVal{}};
            return {std::move(k), std::move(v)};
        });
        return {std::move(next_fn), a.empty() ? LuaVal{} : a[0], LuaVal{}};
    }));

    // string.* library
    auto str_lib = std::make_shared<LuaTable>();
    str_lib->rawset(LuaVal{std::string("len")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        return {LuaVal{static_cast<double>(a.empty() ? 0 : a[0].to_str().size())}};
    }));
    str_lib->rawset(LuaVal{std::string("lower")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        std::string s = a.empty() ? "" : a[0].to_str();
        for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return {LuaVal{std::move(s)}};
    }));
    str_lib->rawset(LuaVal{std::string("upper")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        std::string s = a.empty() ? "" : a[0].to_str();
        for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        return {LuaVal{std::move(s)}};
    }));
    str_lib->rawset(LuaVal{std::string("sub")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.size() < 2) return {LuaVal{std::string()}};
        std::string s = a[0].to_str();
        int len = static_cast<int>(s.size());
        int i = static_cast<int>(a[1].as_num());
        int j = (a.size() >= 3 && !a[2].is_nil()) ? static_cast<int>(a[2].as_num()) : len;
        if (i < 0) i = len + i + 1;
        if (j < 0) j = len + j + 1;
        i = std::max(1, i);
        j = std::min(len, j);
        if (i > j) return {LuaVal{std::string()}};
        return {LuaVal{s.substr(static_cast<std::size_t>(i - 1), static_cast<std::size_t>(j - i + 1))}};
    }));
    str_lib->rawset(LuaVal{std::string("find")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.size() < 2) return {LuaVal{}};
        std::string s = a[0].to_str();
        std::string pat = a[1].to_str();
        std::size_t init = (a.size() >= 3 && !a[2].is_nil()) ? static_cast<std::size_t>(std::max(1, static_cast<int>(a[2].as_num())) - 1) : 0;
        auto pos = s.find(pat, init);
        if (pos == std::string::npos) return {LuaVal{}};
        return {LuaVal{static_cast<double>(pos + 1)}, LuaVal{static_cast<double>(pos + pat.size())}};
    }));
    str_lib->rawset(LuaVal{std::string("gsub")}, make_native([](LuaLimits& l, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.size() < 3) return {a.empty() ? LuaVal{std::string()} : a[0], LuaVal{0.0}};
        std::string s = a[0].to_str(), from = a[1].to_str(), to = a[2].to_str();
        if (from.empty()) return {LuaVal{s}, LuaVal{0.0}};
        std::string out; std::size_t pos = 0; int cnt = 0;
        while (true) {
            auto f = s.find(from, pos);
            if (f == std::string::npos) { out.append(s.substr(pos)); break; }
            out.append(s.substr(pos, f - pos)); out.append(to);
            pos = f + from.size(); ++cnt; l.tick(to.size());
        }
        return {LuaVal{std::move(out)}, LuaVal{static_cast<double>(cnt)}};
    }));
    g->rawset(LuaVal{std::string("string")}, LuaVal{str_lib});

    // table.* library
    auto tbl_lib = std::make_shared<LuaTable>();
    tbl_lib->rawset(LuaVal{std::string("insert")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.size() < 2 || !a[0].is_table()) throw LuaError("table.insert expects table");
        auto t = std::get<TablePtr>(a[0].v);
        std::int64_t len = t->array_len();
        if (a.size() == 2) {
            t->rawset(LuaVal{static_cast<double>(len + 1)}, a[1]);
        } else {
            std::int64_t pos = static_cast<std::int64_t>(a[1].as_num());
            for (std::int64_t i = len; i >= pos; --i) t->rawset(LuaVal{static_cast<double>(i + 1)}, t->rawget(LuaVal{static_cast<double>(i)}));
            t->rawset(LuaVal{static_cast<double>(pos)}, a[2]);
        }
        return {};
    }));
    tbl_lib->rawset(LuaVal{std::string("concat")}, make_native([](LuaLimits& l, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.empty() || !a[0].is_table()) return {LuaVal{std::string()}};
        auto t = std::get<TablePtr>(a[0].v);
        std::string sep = (a.size() >= 2 && !a[1].is_nil()) ? a[1].to_str() : "";
        std::int64_t len = t->array_len();
        std::string out;
        for (std::int64_t i = 1; i <= len; ++i) {
            if (i > 1) out += sep;
            out += t->rawget(LuaVal{static_cast<double>(i)}).to_str();
            l.tick(8);
        }
        return {LuaVal{std::move(out)}};
    }));
    g->rawset(LuaVal{std::string("table")}, LuaVal{tbl_lib});

    // math.* library (deterministic — no math.random!)
    auto math_lib = std::make_shared<LuaTable>();
    math_lib->rawset(LuaVal{std::string("floor")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> { return {LuaVal{std::floor(a[0].as_num())}}; }));
    math_lib->rawset(LuaVal{std::string("ceil")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> { return {LuaVal{std::ceil(a[0].as_num())}}; }));
    math_lib->rawset(LuaVal{std::string("abs")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> { return {LuaVal{std::abs(a[0].as_num())}}; }));
    math_lib->rawset(LuaVal{std::string("sqrt")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> { return {LuaVal{std::sqrt(a[0].as_num())}}; }));
    math_lib->rawset(LuaVal{std::string("min")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        double m = a[0].as_num(); for (std::size_t i = 1; i < a.size(); ++i) m = std::min(m, a[i].as_num()); return {LuaVal{m}};
    }));
    math_lib->rawset(LuaVal{std::string("max")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        double m = a[0].as_num(); for (std::size_t i = 1; i < a.size(); ++i) m = std::max(m, a[i].as_num()); return {LuaVal{m}};
    }));
    g->rawset(LuaVal{std::string("math")}, LuaVal{math_lib});

    // json.* helper library
    auto json_lib = std::make_shared<LuaTable>();
    json_lib->rawset(LuaVal{std::string("encode")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        return {LuaVal{a.empty() ? std::string("null") : json::stringify(lua_to_json(a[0]))}};
    }));
    json_lib->rawset(LuaVal{std::string("decode")}, make_native([](LuaLimits&, std::span<const LuaVal> a) -> std::vector<LuaVal> {
        if (a.empty() || !a[0].is_str()) return {LuaVal{}};
        auto p = json::parse(std::get<std::string>(a[0].v));
        return {p ? json_to_lua(*p) : LuaVal{}};
    }));
    g->rawset(LuaVal{std::string("json")}, LuaVal{json_lib});

    return g;
}

} // namespace

std::span<const std::string_view> v1_plugin_hooks() noexcept { return kV1Hooks; }
std::span<const std::string_view> v1_plugin_capabilities() noexcept { return kV1Caps; }

bool is_valid_plugin_hook(std::string_view hook) noexcept {
    return std::find(kV1Hooks.begin(), kV1Hooks.end(), hook) != kV1Hooks.end();
}

bool is_valid_plugin_capability(std::string_view cap) noexcept {
    return std::find(kV1Caps.begin(), kV1Caps.end(), cap) != kV1Caps.end();
}

LuaHookResult eval_sandboxed_lua(std::string_view source, int timeout_ms) {
    LuaHookResult out{};
    if (source.empty() || source.size() > MaxLuaSourceBytes) {
        out.error = "Invalid Lua source length.";
        return out;
    }
    try {
        LuaLimits lim{};
        lim.deadline_ns = monotonic_ns() + static_cast<std::int64_t>(std::clamp(timeout_ms, 1, 2000)) * 1'000'000LL;
        auto toks = lex_lua(source);
        LuaParser parser(std::move(toks));
        auto stmts = parser.parse_chunk();

        auto env = std::make_shared<LuaEnv>();
        env->globals = build_sandbox_globals();
        auto flow = exec_block(stmts, env, lim, {});
        std::vector<LuaVal> ret;
        if (flow.kind == ExecFlow::Kind::Return) ret = std::move(flow.vals);
        out.ok = true;
        out.instructions_used = lim.steps;
        out.result_json = ret.empty() ? "null" : json::stringify(lua_to_json(ret[0]));
        return out;
    } catch (const std::exception& ex) {
        out.error = ex.what();
        return out;
    }
}

LuaHookResult run_lua_plugin_hook(const LuaHookRequest& req) {
    LuaHookResult out{};
    if (req.source.empty() || req.source.size() > MaxLuaSourceBytes || !is_valid_plugin_hook(req.hook_name)) {
        out.error = "Invalid Lua plugin source or hook name.";
        return out;
    }
    try {
        LuaLimits lim{};
        lim.deadline_ns = monotonic_ns() + static_cast<std::int64_t>(std::clamp(req.timeout_ms, 1, 1000)) * 1'000'000LL;
        auto toks = lex_lua(req.source);
        LuaParser parser(std::move(toks));
        auto stmts = parser.parse_chunk();

        auto env = std::make_shared<LuaEnv>();
        env->globals = build_sandbox_globals();

        // Expose ctx = { hook, payload, config, capabilities }
        auto ctx = std::make_shared<LuaTable>();
        ctx->rawset(LuaVal{std::string("pluginId")}, LuaVal{req.plugin_id});
        ctx->rawset(LuaVal{std::string("hook")}, LuaVal{req.hook_name});
        if (auto pdoc = json::parse(req.payload_json)) ctx->rawset(LuaVal{std::string("payload")}, json_to_lua(*pdoc));
        else ctx->rawset(LuaVal{std::string("payload")}, LuaVal{req.payload_json});
        if (auto cdoc = json::parse(req.config_json)) ctx->rawset(LuaVal{std::string("config")}, json_to_lua(*cdoc));
        auto cap_tbl = std::make_shared<LuaTable>();
        for (const auto& c : req.capabilities) cap_tbl->rawset(LuaVal{c}, LuaVal{true});
        ctx->rawset(LuaVal{std::string("capabilities")}, LuaVal{cap_tbl});
        env->globals->rawset(LuaVal{std::string("ctx")}, LuaVal{ctx});

        auto flow = exec_block(stmts, env, lim, {});
        std::vector<LuaVal> ret;
        if (flow.kind == ExecFlow::Kind::Return) ret = std::move(flow.vals);

        // If module returned a table with hooks[hook_name] or on_hook(ctx), invoke it
        LuaVal final_val;
        if (!ret.empty() && ret[0].is_table()) {
            auto mod = std::get<TablePtr>(ret[0].v);
            LuaVal hfn;
            LuaVal htbl = mod->rawget_sv("hooks");
            if (htbl.is_table()) hfn = std::get<TablePtr>(htbl.v)->rawget_sv(req.hook_name);
            if (hfn.is_nil()) hfn = mod->rawget_sv("on_hook");
            if (hfn.is_fn()) {
                std::array<LuaVal, 1> args = {LuaVal{ctx}};
                auto hr = invoke_lua(hfn, args, lim);
                if (!hr.empty()) final_val = std::move(hr[0]);
            } else {
                final_val = std::move(ret[0]);
            }
        } else if (!ret.empty()) {
            final_val = std::move(ret[0]);
        } else {
            LuaVal gfn = env->globals->rawget_sv("on_hook");
            if (gfn.is_fn()) {
                std::array<LuaVal, 1> args = {LuaVal{ctx}};
                auto hr = invoke_lua(gfn, args, lim);
                if (!hr.empty()) final_val = std::move(hr[0]);
            }
        }

        out.ok = true;
        out.instructions_used = lim.steps;
        out.result_json = json::stringify(lua_to_json(final_val));
        return out;
    } catch (const std::exception& ex) {
        out.error = ex.what();
        return out;
    }
}

} // namespace fsus::lua
