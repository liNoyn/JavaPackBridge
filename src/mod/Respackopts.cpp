#include "mod/Respackopts.h"

#include <cctype>
#include <cmath>
#include <vector>

namespace jpb::rpo {

using ojson = nlohmann::ordered_json;

std::optional<ojson> parseJson5(std::string_view in) {
    if (in.starts_with("\xEF\xBB\xBF")) in.remove_prefix(3);
    std::string out;
    out.reserve(in.size() + 64);
    size_t i = 0, n = in.size();
    auto   identStart = [](char c) { return std::isalpha((unsigned char)c) || c == '_' || c == '$'; };
    auto   identChar  = [](char c) { return std::isalnum((unsigned char)c) || c == '_' || c == '$' || c == '-'; };
    while (i < n) {
        char c = in[i];
        // comment
        if (c == '/' && i + 1 < n && in[i + 1] == '/') {
            while (i < n && in[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && in[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(in[i] == '*' && in[i + 1] == '/')) ++i;
            i += 2;
            continue;
        }
        // string (' is rewritten as ")
        if (c == '"' || c == '\'') {
            char q = c;
            out += '"';
            ++i;
            while (i < n && in[i] != q) {
                if (in[i] == '\\' && i + 1 < n) {
                    if (in[i + 1] == '\'') out += '\'';
                    else {
                        out += in[i];
                        out += in[i + 1];
                    }
                    i += 2;
                    continue;
                }
                if (in[i] == '"') out += "\\\"";
                else if (in[i] == '\n') out += "\\n";
                else out += in[i];
                ++i;
            }
            out += '"';
            ++i;
            continue;
        }
        // trailing comma
        if (c == ',') {
            size_t j = i + 1;
            while (j < n && std::isspace((unsigned char)in[j])) ++j;
            if (j < n && (in[j] == '}' || in[j] == ']')) {
                ++i;
                continue;
            }
            out += c;
            ++i;
            continue;
        }
        // unquoted key
        if (identStart(c)) {
            size_t j = i;
            while (j < n && identChar(in[j])) ++j;
            auto   word = in.substr(i, j - i);
            size_t k    = j;
            while (k < n && std::isspace((unsigned char)in[k])) ++k;
            if (k < n && in[k] == ':' && word != "true" && word != "false" && word != "null") {
                out += '"';
                out += word;
                out += '"';
            } else out += word;
            i = j;
            continue;
        }
        out += c;
        ++i;
    }
    auto j = ojson::parse(out, nullptr, false);
    if (j.is_discarded()) return std::nullopt;
    return j;
}

void flatten(ojson const& conf, std::string const& prefix, Options& out) {
    if (!conf.is_object()) return;
    for (auto& [k, v] : conf.items()) {
        auto key = prefix.empty() ? k : prefix + "." + k;
        if (v.is_object()) flatten(v, key, out);
        else if (v.is_boolean()) out[key] = v.get<bool>();
        else if (v.is_number()) out[key] = v.get<double>();
        else if (v.is_string()) out[key] = v.get<std::string>();
        else if (v.is_array() && !v.empty() && v[0].is_string()) out[key] = v[0].get<std::string>(); // choices
    }
}

ojson unflatten(ojson const& conf, Options const& values, std::string const& prefix) {
    ojson out = ojson::object();
    if (!conf.is_object()) return out;
    for (auto& [k, v] : conf.items()) {
        auto key = prefix.empty() ? k : prefix + "." + k;
        if (v.is_object()) {
            out[k] = unflatten(v, values, key);
            continue;
        }
        auto it = values.find(key);
        if (it == values.end()) continue;
        std::visit([&](auto const& x) { out[k] = x; }, it->second);
    }
    return out;
}

namespace {

struct Parser {
    std::string_view s;
    size_t           p = 0;
    Options const&   opts;
    std::string_view packId;

    void skip() {
        while (p < s.size() && std::isspace((unsigned char)s[p])) ++p;
    }
    bool eat(std::string_view t) {
        skip();
        if (s.substr(p, t.size()) == t) {
            p += t.size();
            return true;
        }
        return false;
    }
    static bool truthy(Value const& v) {
        if (auto b = std::get_if<bool>(&v)) return *b;
        if (auto d = std::get_if<double>(&v)) return *d != 0;
        return !std::get<std::string>(v).empty();
    }
    static bool equal(Value const& a, Value const& b) {
        if (a.index() == b.index()) return a == b;
        return truthy(a) == truthy(b);
    }
    Value ident(std::string const& name) {
        if (name == "true") return true;
        if (name == "false") return false;
        if (auto it = opts.find(name); it != opts.end()) return it->second;
        // Qualified dotted settings coexist with local keys of the same spelling.
        if (!packId.empty() && name.starts_with(packId) && name.size() > packId.size()
            && name[packId.size()] == '.') {
            auto unqualified = name.substr(packId.size() + 1);
            if (!unqualified.starts_with(std::string(packId) + ".")) return ident(unqualified);
        }
        // "a.b.c": whether a.b is a choice that currently selects c
        if (auto dot = name.rfind('.'); dot != std::string::npos) {
            if (auto it = opts.find(name.substr(0, dot)); it != opts.end())
                if (auto str = std::get_if<std::string>(&it->second)) return *str == name.substr(dot + 1);
        }
        return false;
    }
    Value primary() {
        skip();
        if (p >= s.size()) return false;
        char c = s[p];
        if (c == '(') {
            ++p;
            auto v = ternary();
            eat(")");
            return v;
        }
        if (c == '\'' || c == '"') {
            ++p;
            std::string str;
            while (p < s.size() && s[p] != c) str += s[p++];
            ++p;
            return str;
        }
        if (std::isdigit((unsigned char)c) || c == '-') {
            size_t q = p + 1;
            while (q < s.size() && (std::isdigit((unsigned char)s[q]) || s[q] == '.')) ++q;
            double d = std::stod(std::string(s.substr(p, q - p)));
            p        = q;
            return d;
        }
        auto scanIdentifier = [&](size_t first) {
            auto end = first;
            while (end < s.size() && (std::isalnum((unsigned char)s[end]) || s[end] == '_' || s[end] == '.' || s[end] == '-')) ++end;
            return end;
        };
        auto q = scanIdentifier(p);
        // Consume a colon only for this pack's namespace. Other colons still delimit ternaries.
        if (!packId.empty() && s.substr(p, q - p) == packId && q < s.size() && s[q] == ':') {
            auto start = q + 1;
            if (auto end = scanIdentifier(start); end != start) {
                p = end;
                return ident(std::string(s.substr(start, end - start)));
            }
        }
        if (q == p) {
            ++p; // skip characters that cannot be parsed
            return false;
        }
        auto name = std::string(s.substr(p, q - p));
        p         = q;
        return ident(name);
    }
    Value unary() {
        if (eat("!")) return !truthy(unary());
        return primary();
    }
    Value equality() {
        auto a = unary();
        while (true) {
            if (eat("==")) a = equal(a, unary());
            else if (eat("!=")) a = !equal(a, unary());
            else return a;
        }
    }
    Value conj() {
        auto a = equality();
        while (eat("&&") || eat("&")) {
            auto b = equality();
            a      = truthy(a) && truthy(b);
        }
        return a;
    }
    Value disj() {
        auto a = conj();
        while (eat("||") || eat("|")) {
            auto b = conj();
            a      = truthy(a) || truthy(b);
        }
        return a;
    }
    Value ternary() {
        auto c = disj();
        if (eat("?")) {
            auto a = ternary();
            eat(":");
            auto b = ternary();
            return truthy(c) ? a : b;
        }
        return c;
    }
};

} // namespace

bool evalCondition(std::string_view expr, Options const& opts, std::string_view packId) {
    Parser ps{expr, 0, opts, packId};
    return Parser::truthy(ps.ternary());
}

std::string evalString(std::string_view expr, Options const& opts, std::string_view packId) {
    Parser ps{expr, 0, opts, packId};
    auto   v = ps.ternary();
    if (auto str = std::get_if<std::string>(&v)) return *str;
    if (auto b = std::get_if<bool>(&v)) return *b ? "true" : "false";
    auto d = std::get<double>(v);
    return d == std::floor(d) ? std::to_string((long long)d) : std::to_string(d);
}

} // namespace jpb::rpo
