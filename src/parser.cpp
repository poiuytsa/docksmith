#include "parser.hpp"
#include "json.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <stdexcept>

// ── Helpers ───────────────────────────────────────────────────────────────────

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    return (a == std::string::npos) ? "" : s.substr(a, b - a + 1);
}

static std::string to_upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), ::toupper);
    return s;
}

// Split on whitespace, honouring no quoting (simple split for COPY args).
static std::vector<std::string> split_ws(const std::string& s) {
    std::vector<std::string> parts;
    std::istringstream ss(s);
    std::string tok;
    while (ss >> tok) parts.push_back(tok);
    return parts;
}

// ── Main parser ───────────────────────────────────────────────────────────────

std::vector<Instruction> parse_docksmithfile(const std::string& path) {
    std::ifstream f(path);
    if (!f.is_open())
        throw std::runtime_error("cannot open Docksmithfile: " + path);

    std::vector<Instruction> instructions;
    std::string line;
    int line_num = 0;

    while (std::getline(f, line)) {
        ++line_num;
        std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;

        // Split on first space
        size_t sp = t.find(' ');
        std::string op   = to_upper(sp == std::string::npos ? t : t.substr(0, sp));
        std::string args = sp == std::string::npos ? "" : trim(t.substr(sp + 1));

        static const std::vector<std::string> valid = {
            "FROM","COPY","RUN","WORKDIR","ENV","CMD"
        };
        bool known = false;
        for (auto& v : valid) if (op == v) { known = true; break; }
        if (!known)
            throw std::runtime_error("line " + std::to_string(line_num) +
                                     ": unrecognised instruction \"" + op + "\"");

        instructions.push_back({line_num, op, args});
    }
    return instructions;
}

// ── Per-instruction parsers ───────────────────────────────────────────────────

void parse_from(const std::string& args, std::string& name, std::string& tag) {
    auto colon = args.rfind(':');
    if (colon == std::string::npos || colon == 0) {
        name = args; tag = "latest";
    } else {
        name = args.substr(0, colon);
        tag  = args.substr(colon + 1);
    }
}

void parse_env(const std::string& args, std::string& key, std::string& val) {
    auto eq = args.find('=');
    if (eq == std::string::npos)
        throw std::runtime_error("ENV must be KEY=VALUE, got: " + args);
    key = args.substr(0, eq);
    val = args.substr(eq + 1);
}

std::vector<std::string> parse_cmd(const std::string& args) {
    // Must be a JSON array.
    std::vector<std::string> cmd;
    try {
        json::Parser p(args);
        cmd = p.parse_string_array();
    } catch (std::exception& e) {
        throw std::runtime_error(
            std::string("CMD must be a JSON array e.g. [\"/bin/sh\",\"-c\",\"echo hi\"]: ") + e.what());
    }
    return cmd;
}

void parse_copy(const std::string& args,
                std::vector<std::string>& srcs, std::string& dest) {
    auto parts = split_ws(args);
    if (parts.size() < 2)
        throw std::runtime_error("COPY requires <src> <dest>, got: " + args);
    dest = parts.back();
    srcs = {parts.begin(), parts.end() - 1};
}
