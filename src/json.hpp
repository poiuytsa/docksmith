#pragma once
// Minimal JSON helpers — only what we need for manifests.
// No external dependencies.

#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace json {

// ── Serialisation ─────────────────────────────────────────────────────────────

inline std::string escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out += '"';
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:   out += c;
        }
    }
    out += '"';
    return out;
}

inline std::string array(const std::vector<std::string>& v) {
    std::string s = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) s += ',';
        s += escape(v[i]);
    }
    return s + "]";
}

// ── Parser ────────────────────────────────────────────────────────────────────

struct Parser {
    const std::string& src;
    size_t pos = 0;

    explicit Parser(const std::string& s) : src(s) {}

    void skip_ws() {
        while (pos < src.size() && (src[pos]==' '||src[pos]=='\t'||src[pos]=='\n'||src[pos]=='\r'))
            ++pos;
    }

    char peek() { skip_ws(); return pos < src.size() ? src[pos] : '\0'; }
    char next() { skip_ws(); return pos < src.size() ? src[pos++] : '\0'; }

    void expect(char c) {
        char got = next();
        if (got != c)
            throw std::runtime_error(
                std::string("JSON: expected '") + c + "' got '" + got + "' at pos " + std::to_string(pos));
    }

    std::string parse_string() {
        expect('"');
        std::string out;
        while (pos < src.size() && src[pos] != '"') {
            if (src[pos] == '\\') {
                ++pos;
                switch (src[pos++]) {
                    case '"':  out += '"';  break;
                    case '\\': out += '\\'; break;
                    case '/':  out += '/';  break;
                    case 'n':  out += '\n'; break;
                    case 'r':  out += '\r'; break;
                    case 't':  out += '\t'; break;
                    default:   out += src[pos-1];
                }
            } else {
                out += src[pos++];
            }
        }
        expect('"');
        return out;
    }

    long long parse_int() {
        skip_ws();
        bool neg = false;
        if (pos < src.size() && src[pos] == '-') { neg = true; ++pos; }
        long long v = 0;
        while (pos < src.size() && isdigit(src[pos]))
            v = v * 10 + (src[pos++] - '0');
        return neg ? -v : v;
    }

    std::vector<std::string> parse_string_array() {
        expect('[');
        std::vector<std::string> out;
        skip_ws();
        if (peek() == ']') { ++pos; return out; }
        do {
            skip_ws();
            out.push_back(parse_string());
            skip_ws();
        } while (peek() == ',' && (++pos, true));
        expect(']');
        return out;
    }

    // Skip any JSON value (for keys we don't recognise)
    void skip_value() {
        char c = peek();
        if (c == '"') { parse_string(); return; }
        if (c == '{') { skip_object(); return; }
        if (c == '[') { skip_array(); return; }
        // number, bool, null
        while (pos < src.size()) {
            char d = src[pos];
            if (d==','||d=='}'||d==']'||d==' '||d=='\n'||d=='\r'||d=='\t') break;
            ++pos;
        }
    }
    void skip_object() {
        expect('{'); skip_ws();
        if (peek()=='}'){++pos;return;}
        do{ skip_ws(); parse_string(); expect(':'); skip_value(); skip_ws(); }
        while(peek()==','&&(++pos,true));
        expect('}');
    }
    void skip_array() {
        expect('['); skip_ws();
        if (peek()==']'){++pos;return;}
        do{ skip_ws(); skip_value(); skip_ws(); }
        while(peek()==','&&(++pos,true));
        expect(']');
    }

    // Parse object — calls callback(key) for each key;
    // callback should parse the value itself via *this.
    template<typename F>
    void parse_object(F&& callback) {
        expect('{');
        skip_ws();
        if (peek() == '}') { ++pos; return; }
        do {
            skip_ws();
            std::string key = parse_string();
            expect(':');
            callback(key);
            skip_ws();
        } while (peek() == ',' && (++pos, true));
        expect('}');
    }
};

} // namespace json
