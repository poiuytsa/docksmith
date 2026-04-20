#include "engine.hpp"

#include "container.hpp"
#include "glob.hpp"
#include "parser.hpp"
#include "sha256.hpp"
#include "store.hpp"
#include "tar.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
using Clock  = std::chrono::steady_clock;

// ── ISO-8601 timestamp ────────────────────────────────────────────────────────

static std::string now_iso8601() {
    auto t = std::time(nullptr);
    std::tm tm_utc{};
    gmtime_r(&t, &tm_utc);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    return buf;
}

// ── Elapsed seconds ───────────────────────────────────────────────────────────

static double elapsed(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// ── Build state ───────────────────────────────────────────────────────────────

struct BuildState {
    std::vector<LayerInfo> layers;
    ImageConfig            config;
    std::string            last_digest; // for cache key computation
    bool                   cache_broken = false;
    bool                   all_hits     = true;
};

// ── Env helpers ───────────────────────────────────────────────────────────────

static void upsert_env(std::vector<std::string>& env,
                       const std::string& key, const std::string& val) {
    std::string kv = key + "=" + val;
    for (auto& e : env) {
        if (e.substr(0, key.size() + 1) == key + "=") { e = kv; return; }
    }
    env.push_back(kv);
}

// ── Cache key ─────────────────────────────────────────────────────────────────

static std::string compute_cache_key(const std::string& prev_digest,
                                     const std::string& instr_text,
                                     const std::string& workdir,
                                     const std::vector<std::string>& env,
                                     const std::string& file_hashes) {
    std::vector<std::string> sorted_env = env;
    std::sort(sorted_env.begin(), sorted_env.end());

    std::string input;
    input += "prev:" + prev_digest + '\0';
    input += "instr:" + instr_text + '\0';
    input += "workdir:" + workdir + '\0';
    for (auto& e : sorted_env) input += e + '\n';
    input += '\0';
    if (!file_hashes.empty()) input += "files:" + file_hashes + '\0';

    return "sha256:" + sha256::to_hex(sha256::hash_str(input));
}

// ── Source file hashes (for COPY cache key) ───────────────────────────────────

static std::string source_file_hashes(const std::vector<std::string>& files,
                                      const std::string& context_dir) {
    std::vector<std::string> sorted = files;
    std::sort(sorted.begin(), sorted.end());

    std::string combined;
    for (auto& f : sorted) {
        // Use relative path for cross-machine determinism
        std::error_code ec;
        auto rel = fs::relative(f, context_dir, ec).string();
        if (ec) rel = f;
        combined += rel + ":" + digest_file(f) + "\n";
    }
    return sha256::to_hex(sha256::hash_str(combined));
}

// ── Record a new layer into build state ───────────────────────────────────────

static void record_layer(BuildState& state, const std::string& digest,
                         const std::string& created_by) {
    state.layers.push_back({digest, layer_size(digest), created_by});
    state.last_digest = digest;
}

// ── Resolve all source patterns for COPY ─────────────────────────────────────

static std::vector<std::string>
resolve_sources(const std::string& ctx, const std::vector<std::string>& patterns) {
    std::set<std::string> seen;
    std::vector<std::string> result;

    for (auto& pat : patterns) {
        std::vector<std::string> matches;
        if (pat == ".") {
            // Walk entire context directory
            std::error_code ec;
            for (auto& entry : fs::recursive_directory_iterator(ctx, ec))
                matches.push_back(entry.path().string());
        } else {
            matches = resolve_glob(ctx, pat);
        }
        if (matches.empty())
            die("COPY: no files match \"" + pat + "\"");

        // Expand any directories
        for (auto& m : matches) {
            std::error_code ec;
            if (fs::is_directory(m, ec)) {
                for (auto& e : fs::recursive_directory_iterator(m, ec))
                    if (!seen.count(e.path().string())) {
                        seen.insert(e.path().string());
                        result.push_back(e.path().string());
                    }
            } else {
                if (!seen.count(m)) { seen.insert(m); result.push_back(m); }
            }
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

// ── Build COPY tar entries ────────────────────────────────────────────────────

static std::vector<TarEntry>
build_copy_entries(const std::string& ctx,
                   const std::vector<std::string>& source_files,
                   const std::string& dest) {
    // Normalise dest: must be absolute
    std::string d = dest;
    if (d.empty() || d[0] != '/') d = "/" + d;
    // Remove trailing slash unless it's root
    while (d.size() > 1 && d.back() == '/') d.pop_back();

    // Count regular files
    size_t reg_count = 0;
    for (auto& sf : source_files) {
        std::error_code ec;
        if (fs::is_regular_file(sf, ec)) ++reg_count;
    }
    bool single = (reg_count == 1 && source_files.size() == 1);

    std::vector<TarEntry> entries;
    for (auto& src : source_files) {
        std::error_code ec;
        bool is_dir = fs::is_directory(fs::symlink_status(src, ec));

        std::string rel;
        {
            std::error_code ec2;
            auto rp = fs::relative(src, ctx, ec2);
            rel = ec2 ? fs::path(src).filename().string() : rp.string();
        }

        std::string arc;
        if (single && !is_dir) {
            arc = d; // exact destination
        } else if (is_dir) {
            arc = d + "/" + rel + "/";
        } else {
            arc = d + "/" + rel;
        }
        // Clean up path
        {
            fs::path p(arc);
            arc = p.lexically_normal().string();
            if (is_dir && arc.back() != '/') arc += '/';
        }
        entries.push_back({arc, src});
    }
    return entries;
}

// ── FS snapshot ───────────────────────────────────────────────────────────────

struct FileRecord {
    std::string digest;  // sha256 for regular files; empty for dirs/symlinks
    std::string symlink; // link target for symlinks
    bool        is_dir;
};

static std::map<std::string, FileRecord> snapshot_fs(const std::string& dir) {
    std::map<std::string, FileRecord> snap;
    std::error_code ec;
    fs::path base(dir);
    // Use skip_permission_denied to avoid crashes on unreadable dirs
    auto opts = fs::directory_options::skip_permission_denied;
    for (auto& entry : fs::recursive_directory_iterator(dir, opts, ec)) {
        // lexically_relative: pure string op, does NOT follow symlinks
        auto rel = entry.path().lexically_relative(base).string();
        if (rel.empty() || rel == ".") continue;

        FileRecord r;
        auto status = entry.symlink_status();
        r.is_dir = fs::is_directory(status);

        if (fs::is_symlink(status)) {
            r.symlink = fs::read_symlink(entry.path(), ec).string();
        } else if (fs::is_regular_file(status)) {
            try { r.digest = digest_file(entry.path().string()); }
            catch (...) {}
        }
        snap[rel] = r;
    }
    return snap;
}

// ── FS delta ─────────────────────────────────────────────────────────────────

static std::vector<TarEntry>
fs_delta(const std::string& rootfs, const std::map<std::string, FileRecord>& before) {
    std::vector<TarEntry> entries;
    std::error_code ec;

    fs::path dbase(rootfs);
    auto dopts = fs::directory_options::skip_permission_denied;
    for (auto& entry : fs::recursive_directory_iterator(rootfs, dopts, ec)) {
        auto rel = entry.path().lexically_relative(dbase).string();
        if (rel.empty() || rel == ".") continue;

        auto status = entry.symlink_status();
        auto it = before.find(rel);
        bool existed = (it != before.end());

        if (!existed) {
            entries.push_back({rel, entry.path().string()});
            continue;
        }

        if (fs::is_regular_file(status)) {
            try {
                std::string d = digest_file(entry.path().string());
                if (d != it->second.digest)
                    entries.push_back({rel, entry.path().string()});
            } catch (...) {}
        } else if (fs::is_symlink(status)) {
            std::string lnk = fs::read_symlink(entry.path(), ec).string();
            if (lnk != it->second.symlink)
                entries.push_back({rel, entry.path().string()});
        }
    }
    return entries;
}

// ── COPY handler ─────────────────────────────────────────────────────────────

static void build_copy(int step, int total, const Instruction& instr,
                       BuildState& state, const BuildOptions& opts) {
    auto t0 = Clock::now();
    std::string instr_text = "COPY " + instr.args;

    std::vector<std::string> srcs;
    std::string dest;
    parse_copy(instr.args, srcs, dest);

    // Resolve dest relative to WORKDIR if not absolute
    if (dest[0] != '/') {
        dest = (state.config.WorkingDir.empty() ? "/" : state.config.WorkingDir)
               + "/" + dest;
    }

    auto source_files = resolve_sources(opts.context, srcs);
    auto fhash        = source_file_hashes(source_files, opts.context);
    auto key = compute_cache_key(state.last_digest, instr_text,
                                 state.config.WorkingDir, state.config.Env, fhash);

    // Cache lookup
    if (!opts.no_cache && !state.cache_broken) {
        std::string hit_digest;
        if (cache_get(key, hit_digest)) {
            record_layer(state, hit_digest, instr_text);
            std::printf("Step %d/%d : %s [CACHE HIT] %.2fs\n",
                        step, total, instr_text.c_str(), elapsed(t0));
            return;
        }
    }

    // Cache miss
    state.cache_broken = true;
    state.all_hits     = false;

    auto entries = build_copy_entries(opts.context, source_files, dest);
    auto tar_data = build_tar(entries);
    auto dg = digest_bytes(tar_data);

    store_layer(dg, tar_data);
    if (!opts.no_cache) cache_set(key, dg);

    record_layer(state, dg, instr_text);
    std::printf("Step %d/%d : %s [CACHE MISS] %.2fs\n",
                step, total, instr_text.c_str(), elapsed(t0));
}

// ── RUN handler ───────────────────────────────────────────────────────────────

static void build_run(int step, int total, const Instruction& instr,
                      BuildState& state, const BuildOptions& opts) {
    auto t0 = Clock::now();
    std::string instr_text = "RUN " + instr.args;

    auto key = compute_cache_key(state.last_digest, instr_text,
                                 state.config.WorkingDir, state.config.Env, "");

    // Cache lookup
    if (!opts.no_cache && !state.cache_broken) {
        std::string hit_digest;
        if (cache_get(key, hit_digest)) {
            record_layer(state, hit_digest, instr_text);
            std::printf("Step %d/%d : %s [CACHE HIT] %.2fs\n",
                        step, total, instr_text.c_str(), elapsed(t0));
            return;
        }
    }

    // Cache miss
    state.cache_broken = true;
    state.all_hits     = false;

    // Assemble rootfs from all current layers
    auto tmpdir = fs::temp_directory_path() / ("docksmith-build-" + std::to_string(getpid()));
    fs::create_directories(tmpdir);

    // RAII cleanup
    struct Cleanup {
        fs::path p;
        ~Cleanup() { std::error_code ec; fs::remove_all(p, ec); }
    } cleanup{tmpdir};

    for (auto& layer : state.layers) {
        auto data = load_layer(layer.digest);
        if (data.empty()) die("RUN: missing layer " + layer.digest);
        extract_tar(data, tmpdir.string());
    }

    // Create WORKDIR in rootfs if needed (silent, not part of delta)
    if (!state.config.WorkingDir.empty()) {
        std::error_code ec;
        fs::create_directories(tmpdir.string() + state.config.WorkingDir, ec);
    }

    // Snapshot before
    auto before = snapshot_fs(tmpdir.string());

    // Run in isolated container
    ContainerConfig ccfg;
    ccfg.rootfs  = tmpdir.string();
    ccfg.env     = state.config.Env;
    ccfg.workdir = state.config.WorkingDir.empty() ? "/" : state.config.WorkingDir;
    ccfg.cmd     = {"/bin/sh", "-c", instr.args};

    int code = run_in_container(ccfg);
    if (code != 0) die("RUN: command exited with code " + std::to_string(code));

    // Compute delta
    auto delta   = fs_delta(tmpdir.string(), before);
    auto tar_data = build_tar(delta);
    auto dg      = digest_bytes(tar_data);

    store_layer(dg, tar_data);
    if (!opts.no_cache) cache_set(key, dg);

    record_layer(state, dg, instr_text);
    std::printf("Step %d/%d : %s [CACHE MISS] %.2fs\n",
                step, total, instr_text.c_str(), elapsed(t0));
}

// ── run_build ─────────────────────────────────────────────────────────────────

void run_build(const BuildOptions& opts) {
    init_dirs();

    auto instructions = parse_docksmithfile(opts.context + "/Docksmithfile");
    int total = (int)instructions.size();

    // Remember existing created timestamp for full-cache-hit rebuilds
    std::string existing_created;
    {
        Manifest existing;
        if (load_manifest(opts.name, opts.tag, existing))
            existing_created = existing.created;
    }

    BuildState state;
    state.all_hits = true;
    auto build_start = Clock::now();
    int step = 0;

    for (auto& instr : instructions) {
        ++step;
        if (instr.op == "FROM") {
            std::string img_name, img_tag;
            parse_from(instr.args, img_name, img_tag);
            std::printf("Step %d/%d : FROM %s:%s\n", step, total,
                        img_name.c_str(), img_tag.c_str());

            Manifest base;
            if (!load_manifest(img_name, img_tag, base))
                die("FROM: image " + img_name + ":" + img_tag +
                    " not found. Run: docksmith import " + img_name + ":" + img_tag + " <file>");

            state.layers      = base.layers;
            state.config      = base.config;
            state.last_digest = base.digest;

        } else if (instr.op == "WORKDIR") {
            state.config.WorkingDir = instr.args;
            std::printf("Step %d/%d : WORKDIR %s\n", step, total, instr.args.c_str());

        } else if (instr.op == "ENV") {
            std::string k, v;
            parse_env(instr.args, k, v);
            upsert_env(state.config.Env, k, v);
            std::printf("Step %d/%d : ENV %s\n", step, total, instr.args.c_str());

        } else if (instr.op == "CMD") {
            state.config.Cmd = parse_cmd(instr.args);
            std::printf("Step %d/%d : CMD %s\n", step, total, instr.args.c_str());

        } else if (instr.op == "COPY") {
            build_copy(step, total, instr, state, opts);

        } else if (instr.op == "RUN") {
            build_run(step, total, instr, state, opts);
        }
    }

    // Determine created timestamp
    std::string created = now_iso8601();
    if (state.all_hits && !existing_created.empty() && !opts.no_cache)
        created = existing_created; // preserve for identical digest

    Manifest m;
    m.name    = opts.name;
    m.tag     = opts.tag;
    m.created = created;
    m.config  = state.config;
    m.layers  = state.layers;
    save_manifest(m);

    std::string short_id = m.digest.size() > 19 ? m.digest.substr(0, 19) : m.digest;
    std::printf("Successfully built %s %s:%s (%.2fs)\n",
                short_id.c_str(), opts.name.c_str(), opts.tag.c_str(), elapsed(build_start));
}
