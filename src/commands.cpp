#include "commands.hpp"

#include "container.hpp"
#include "engine.hpp"
#include "store.hpp"
#include "tar.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

// ── Helpers ───────────────────────────────────────────────────────────────────

static void split_ref(const std::string& ref, std::string& name, std::string& tag) {
    auto colon = ref.rfind(':');
    if (colon == std::string::npos || colon == 0) { name = ref; tag = "latest"; }
    else { name = ref.substr(0, colon); tag = ref.substr(colon + 1); }
}

// ── build ─────────────────────────────────────────────────────────────────────

void cmd_build(int argc, char** argv) {
    // docksmith build -t name:tag [--no-cache] <context>
    std::string tag;
    bool no_cache = false;
    std::string context;

    for (int i = 0; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-t" && i + 1 < argc)       { tag = argv[++i]; }
        else if (a.substr(0,3) == "-t=")      { tag = a.substr(3); }
        else if (a == "--no-cache")            { no_cache = true; }
        else                                   { context = a; }
    }
    if (tag.empty())     die("build: -t <name:tag> is required");
    if (context.empty()) die("build: <context> argument is required");

    std::string name, img_tag;
    split_ref(tag, name, img_tag);

    run_build({name, img_tag, context, no_cache});
}

// ── images ────────────────────────────────────────────────────────────────────

void cmd_images(int /*argc*/, char** /*argv*/) {
    init_dirs();
    auto manifests = list_manifests();
    std::printf("%-24s %-12s %-14s %s\n", "NAME", "TAG", "ID", "CREATED");
    for (auto& m : manifests) {
        // ID = first 12 hex chars after "sha256:"
        std::string id = m.digest;
        if (id.substr(0, 7) == "sha256:") id = id.substr(7);
        if (id.size() > 12) id = id.substr(0, 12);
        std::printf("%-24s %-12s %-14s %s\n",
                    m.name.c_str(), m.tag.c_str(), id.c_str(), m.created.c_str());
    }
}

// ── rmi ───────────────────────────────────────────────────────────────────────

void cmd_rmi(int argc, char** argv) {
    if (argc < 1) die("rmi: requires <name:tag>");
    std::string name, tag;
    split_ref(argv[0], name, tag);

    init_dirs();
    Manifest m;
    if (!load_manifest(name, tag, m))
        die("rmi: image " + name + ":" + tag + " not found");

    // Remove all layer files belonging to this image (no ref counting per spec)
    for (auto& layer : m.layers) {
        std::string p = layer_path(layer.digest);
        if (std::remove(p.c_str()) != 0 && errno != ENOENT)
            std::fprintf(stderr, "warning: cannot remove layer %s\n", layer.digest.c_str());
    }
    // Remove manifest
    std::remove(manifest_path(name, tag).c_str());
    std::printf("Deleted %s:%s\n", name.c_str(), tag.c_str());
}

// ── run ───────────────────────────────────────────────────────────────────────

void cmd_run(int argc, char** argv) {
    // docksmith run [-e KEY=VALUE]... <name:tag> [cmd...]
    std::vector<std::string> env_overrides;
    int i = 0;
    for (; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-e" && i + 1 < argc)      env_overrides.push_back(argv[++i]);
        else if (a.substr(0,3) == "-e=")     env_overrides.push_back(a.substr(3));
        else break;
    }
    if (i >= argc) die("run: requires <name:tag>");

    std::string name, tag;
    split_ref(argv[i++], name, tag);

    std::vector<std::string> cmd_override;
    for (; i < argc; ++i) cmd_override.push_back(argv[i]);

    init_dirs();
    Manifest m;
    if (!load_manifest(name, tag, m))
        die("run: image " + name + ":" + tag + " not found");

    // Determine command
    std::vector<std::string> cmd = cmd_override.empty() ? m.config.Cmd : cmd_override;
    if (cmd.empty()) die("run: no CMD defined in image and no command provided");

    // Merge env: image ENV, then apply -e overrides
    std::vector<std::string> env = m.config.Env;
    for (auto& kv : env_overrides) {
        auto eq = kv.find('=');
        if (eq == std::string::npos) die("run: -e requires KEY=VALUE, got: " + kv);
        std::string key = kv.substr(0, eq);
        bool replaced = false;
        for (auto& e : env) {
            if (e.substr(0, key.size() + 1) == key + "=") { e = kv; replaced = true; break; }
        }
        if (!replaced) env.push_back(kv);
    }

    // Extract layers into a temp rootfs
    auto tmpdir = fs::temp_directory_path() / ("docksmith-run-" + std::to_string(getpid()));
    fs::create_directories(tmpdir);
    struct Cleanup { fs::path p; ~Cleanup(){ std::error_code ec; fs::remove_all(p,ec); } } cl{tmpdir};

    for (auto& layer : m.layers) {
        auto data = load_layer(layer.digest);
        if (data.empty()) die("run: missing layer " + layer.digest);
        extract_tar(data, tmpdir.string());
    }

    ContainerConfig ccfg;
    ccfg.rootfs  = tmpdir.string();
    ccfg.env     = env;
    ccfg.workdir = m.config.WorkingDir.empty() ? "/" : m.config.WorkingDir;
    ccfg.cmd     = cmd;

    int code = run_in_container(ccfg);
    std::printf("Container exited with code %d\n", code);
    std::exit(code);
}

// ── import ────────────────────────────────────────────────────────────────────

void cmd_import(int argc, char** argv) {
    if (argc < 2) die("import: requires <name:tag> <tarfile>");

    std::string name, tag;
    split_ref(argv[0], name, tag);
    std::string tarfile = argv[1];

    init_dirs();

    // Read the file, auto-detect gzip by magic bytes.
    std::ifstream f(tarfile, std::ios::binary);
    if (!f.is_open()) die("import: cannot open " + tarfile);
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), {});

    // Detect gzip: magic 0x1f 0x8b
    std::vector<uint8_t> tar_data;
    if (raw.size() >= 2 && raw[0] == 0x1f && raw[1] == 0x8b) {
        // Decompress gzip via zcat (avoids linking zlib)
        std::string tmpgz = "/tmp/docksmith_import_" + std::to_string(getpid()) + ".tar.gz";
        std::string tmptmp = "/tmp/docksmith_import_" + std::to_string(getpid()) + ".tar";
        {
            std::ofstream out(tmpgz, std::ios::binary);
            out.write(reinterpret_cast<const char*>(raw.data()), (std::streamsize)raw.size());
        }
        std::string cmd = "gzip -dc " + tmpgz + " > " + tmptmp;
        if (std::system(cmd.c_str()) != 0) die("import: gzip decompression failed");
        std::ifstream tin(tmptmp, std::ios::binary);
        if (!tin.is_open()) die("import: cannot read decompressed tar");
        tar_data = {std::istreambuf_iterator<char>(tin), {}};
        std::remove(tmpgz.c_str());
        std::remove(tmptmp.c_str());
    } else {
        tar_data = std::move(raw);
    }

    // Normalise: sort entries, zero timestamps → deterministic digest.
    auto normed = normalize_tar(tar_data);
    auto dg     = digest_bytes(normed);
    store_layer(dg, normed);

    // Build manifest
    auto now_str = []{
        auto t = std::time(nullptr);
        std::tm tm{};
        gmtime_r(&t, &tm);
        char buf[32]; strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
        return std::string(buf);
    };

    Manifest m;
    m.name    = name;
    m.tag     = tag;
    m.created = now_str();
    m.config.Env = {"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"};
    m.layers  = {{dg, layer_size(dg), "import " + tarfile}};
    save_manifest(m);

    std::printf("Imported %s:%s\n  Digest : %s\n  Layer  : %s (%lld bytes)\n",
                name.c_str(), tag.c_str(), m.digest.c_str(),
                dg.c_str(), (long long)layer_size(dg));
}
