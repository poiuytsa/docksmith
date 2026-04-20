#include "store.hpp"
#include "sha256.hpp"
#include "json.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>

namespace fs = std::filesystem;

// ── Utilities ─────────────────────────────────────────────────────────────────

[[noreturn]] void die(const std::string& msg) {
    std::cerr << "docksmith: error: " << msg << "\n";
    std::exit(1);
}

static std::string strip_prefix(const std::string& s, const std::string& prefix) {
    if (s.substr(0, prefix.size()) == prefix) return s.substr(prefix.size());
    return s;
}

// ── Directories ───────────────────────────────────────────────────────────────

std::string docksmith_dir() {
    const char* home = std::getenv("HOME");
    if (!home) die("HOME environment variable not set");
    return std::string(home) + "/.docksmith";
}
std::string images_dir() { return docksmith_dir() + "/images"; }
std::string layers_dir() { return docksmith_dir() + "/layers"; }
std::string cache_dir()  { return docksmith_dir() + "/cache";  }

void init_dirs() {
    for (auto& d : {images_dir(), layers_dir(), cache_dir()})
        fs::create_directories(d);
}

std::string manifest_path(const std::string& name, const std::string& tag) {
    // Replace '/' with '_' in name for safe filenames
    std::string safe = name;
    std::replace(safe.begin(), safe.end(), '/', '_');
    return images_dir() + "/" + safe + "_" + tag + ".json";
}

std::string layer_path(const std::string& digest) {
    return layers_dir() + "/" + strip_prefix(digest, "sha256:") + ".tar";
}

std::string cache_file_path(const std::string& key) {
    return cache_dir() + "/" + strip_prefix(key, "sha256:");
}

// ── JSON: Manifest serialisation ──────────────────────────────────────────────

static std::string serialise_manifest(const Manifest& m) {
    std::ostringstream o;
    o << "{\n"
      << "  \"name\": "    << json::escape(m.name)    << ",\n"
      << "  \"tag\": "     << json::escape(m.tag)     << ",\n"
      << "  \"digest\": "  << json::escape(m.digest)  << ",\n"
      << "  \"created\": " << json::escape(m.created) << ",\n"
      << "  \"config\": {\n"
      << "    \"Env\": "       << json::array(m.config.Env)   << ",\n"
      << "    \"Cmd\": "       << json::array(m.config.Cmd)   << ",\n"
      << "    \"WorkingDir\": "<< json::escape(m.config.WorkingDir) << "\n"
      << "  },\n"
      << "  \"layers\": [\n";

    for (size_t i = 0; i < m.layers.size(); ++i) {
        const auto& l = m.layers[i];
        o << "    {\"digest\": " << json::escape(l.digest)
          << ", \"size\": "      << l.size
          << ", \"createdBy\": " << json::escape(l.createdBy)
          << "}";
        if (i + 1 < m.layers.size()) o << ',';
        o << '\n';
    }
    o << "  ]\n}\n";
    return o.str();
}

// ── JSON: Manifest deserialisation ───────────────────────────────────────────

static Manifest parse_manifest(const std::string& src) {
    Manifest m;
    json::Parser p(src);

    p.parse_object([&](const std::string& key) {
        if      (key == "name")    m.name    = p.parse_string();
        else if (key == "tag")     m.tag     = p.parse_string();
        else if (key == "digest")  m.digest  = p.parse_string();
        else if (key == "created") m.created = p.parse_string();
        else if (key == "config") {
            p.parse_object([&](const std::string& ckey) {
                if      (ckey == "Env")        m.config.Env        = p.parse_string_array();
                else if (ckey == "Cmd")        m.config.Cmd        = p.parse_string_array();
                else if (ckey == "WorkingDir") m.config.WorkingDir = p.parse_string();
                else p.skip_value();
            });
        }
        else if (key == "layers") {
            p.expect('[');
            p.skip_ws();
            if (p.peek() == ']') { ++p.pos; return; }
            do {
                LayerInfo l;
                p.parse_object([&](const std::string& lkey) {
                    if      (lkey == "digest")    l.digest    = p.parse_string();
                    else if (lkey == "size")      l.size      = (int64_t)p.parse_int();
                    else if (lkey == "createdBy") l.createdBy = p.parse_string();
                    else p.skip_value();
                });
                m.layers.push_back(std::move(l));
                p.skip_ws();
            } while (p.peek() == ',' && (++p.pos, true));
            p.expect(']');
        }
        else p.skip_value();
    });

    return m;
}

// ── Manifest I/O ─────────────────────────────────────────────────────────────

bool load_manifest(const std::string& name, const std::string& tag, Manifest& out) {
    std::ifstream f(manifest_path(name, tag));
    if (!f.is_open()) return false;
    std::string src((std::istreambuf_iterator<char>(f)),
                     std::istreambuf_iterator<char>());
    try {
        out = parse_manifest(src);
        return true;
    } catch (...) {
        return false;
    }
}

void save_manifest(Manifest& m) {
    // Compute digest: serialise with digest="" then SHA-256 that canonical form.
    std::string saved_digest = m.digest;
    m.digest = "";
    std::string canonical = serialise_manifest(m);
    auto d = sha256::hash_str(canonical);
    m.digest = "sha256:" + sha256::to_hex(d);

    std::string body = serialise_manifest(m);
    std::ofstream f(manifest_path(m.name, m.tag), std::ios::trunc);
    if (!f.is_open()) die("cannot write manifest for " + m.name + ":" + m.tag);
    f << body;
    (void)saved_digest;
}

std::vector<Manifest> list_manifests() {
    std::vector<Manifest> out;
    std::error_code ec;
    for (auto& entry : fs::directory_iterator(images_dir(), ec)) {
        if (entry.path().extension() != ".json") continue;
        std::ifstream f(entry.path());
        if (!f.is_open()) continue;
        std::string src((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
        try {
            out.push_back(parse_manifest(src));
        } catch (...) {}
    }
    return out;
}

// ── Layer storage ─────────────────────────────────────────────────────────────

void store_layer(const std::string& digest, const std::vector<uint8_t>& data) {
    std::ofstream f(layer_path(digest), std::ios::binary | std::ios::trunc);
    if (!f.is_open()) die("cannot write layer " + digest);
    f.write(reinterpret_cast<const char*>(data.data()), (std::streamsize)data.size());
}

bool layer_exists(const std::string& digest) {
    return fs::exists(layer_path(digest));
}

int64_t layer_size(const std::string& digest) {
    std::error_code ec;
    auto sz = fs::file_size(layer_path(digest), ec);
    return ec ? 0 : (int64_t)sz;
}

std::vector<uint8_t> load_layer(const std::string& digest) {
    std::ifstream f(layer_path(digest), std::ios::binary);
    if (!f.is_open()) return {};
    return {std::istreambuf_iterator<char>(f), {}};
}

// ── Cache ─────────────────────────────────────────────────────────────────────

bool cache_get(const std::string& key, std::string& digest_out) {
    std::ifstream f(cache_file_path(key));
    if (!f.is_open()) return false;
    std::string d;
    std::getline(f, d);
    if (d.empty() || !layer_exists(d)) return false;
    digest_out = d;
    return true;
}

void cache_set(const std::string& key, const std::string& digest) {
    std::ofstream f(cache_file_path(key), std::ios::trunc);
    if (f.is_open()) f << digest << "\n";
}
