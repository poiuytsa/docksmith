#pragma once
#include <cstdint>
#include <string>
#include <vector>

// ── Types ─────────────────────────────────────────────────────────────────────

struct ImageConfig {
    std::vector<std::string> Env;
    std::vector<std::string> Cmd;
    std::string              WorkingDir;
};

struct LayerInfo {
    std::string digest;
    int64_t     size = 0;
    std::string createdBy;
};

struct Manifest {
    std::string            name;
    std::string            tag;
    std::string            digest;   // "sha256:<hex>" — computed by save_manifest()
    std::string            created;  // ISO-8601
    ImageConfig            config;
    std::vector<LayerInfo> layers;
};

// ── Directory helpers ─────────────────────────────────────────────────────────

std::string docksmith_dir();
std::string images_dir();
std::string layers_dir();
std::string cache_dir();
void        init_dirs();

std::string manifest_path(const std::string& name, const std::string& tag);
std::string layer_path(const std::string& digest);
std::string cache_file_path(const std::string& key);

// ── Manifest I/O ──────────────────────────────────────────────────────────────

// Loads and parses the manifest.  Returns false if not found.
bool load_manifest(const std::string& name, const std::string& tag, Manifest& out);

// Computes digest, then writes the manifest to disk.
// Sets m.digest before returning.
void save_manifest(Manifest& m);

// Returns all manifests found in images_dir().
std::vector<Manifest> list_manifests();

// ── Layer storage ─────────────────────────────────────────────────────────────

void store_layer(const std::string& digest, const std::vector<uint8_t>& data);
bool layer_exists(const std::string& digest);
int64_t layer_size(const std::string& digest);

// Returns raw layer bytes, or empty on failure.
std::vector<uint8_t> load_layer(const std::string& digest);

// ── Cache ─────────────────────────────────────────────────────────────────────

// Returns true + sets digest_out on a valid hit (entry present + layer file on disk).
bool cache_get(const std::string& key, std::string& digest_out);
void cache_set(const std::string& key, const std::string& digest);

// ── Utilities ─────────────────────────────────────────────────────────────────

[[noreturn]] void die(const std::string& msg);
