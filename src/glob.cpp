#include "glob.hpp"

#include <algorithm>
#include <filesystem>
#include <fnmatch.h>
#include <functional>
#include <sstream>

namespace fs = std::filesystem;

// ── Helpers ───────────────────────────────────────────────────────────────────

static std::vector<std::string> split_slash(const std::string& s) {
    std::vector<std::string> parts;
    std::istringstream ss(s);
    std::string tok;
    while (std::getline(ss, tok, '/'))
        if (!tok.empty()) parts.push_back(tok);
    return parts;
}

// Match pat_segs[pi..] against path_segs[qi..] recursively.
static bool match_segments(const std::vector<std::string>& pat,  size_t pi,
                            const std::vector<std::string>& path, size_t qi) {
    while (pi < pat.size()) {
        const std::string& seg = pat[pi];
        if (seg == "**") {
            ++pi;
            // ** matches zero or more path segments
            for (size_t k = qi; k <= path.size(); ++k)
                if (match_segments(pat, pi, path, k)) return true;
            return false;
        }
        if (qi >= path.size()) return false;
        // Use POSIX fnmatch for *, ? patterns
        if (fnmatch(seg.c_str(), path[qi].c_str(), 0) != 0) return false;
        ++pi; ++qi;
    }
    return qi == path.size();
}

bool match_doublestar(const std::string& pattern, const std::string& path) {
    return match_segments(split_slash(pattern), 0, split_slash(path), 0);
}

// ── resolve_glob ──────────────────────────────────────────────────────────────

std::vector<std::string> resolve_glob(const std::string& root, const std::string& pattern) {
    std::vector<std::string> results;

    bool is_doublestar = (pattern.find("**") != std::string::npos);

    if (!is_doublestar) {
        // Standard single-level glob — walk root and apply fnmatch on components
        // For simple "foo.txt" or "dir/*.sh" use filesystem walk
        auto pat_segs = split_slash(pattern);

        std::function<void(const fs::path&, size_t)> walk =
            [&](const fs::path& cur, size_t depth) {
                if (depth == pat_segs.size()) {
                    results.push_back(cur.string());
                    return;
                }
                const std::string& seg = pat_segs[depth];
                std::error_code ec;
                for (auto& entry : fs::directory_iterator(cur, ec)) {
                    if (fnmatch(seg.c_str(), entry.path().filename().string().c_str(), 0) == 0) {
                        if (depth + 1 == pat_segs.size())
                            results.push_back(entry.path().string());
                        else if (entry.is_directory())
                            walk(entry.path(), depth + 1);
                    }
                }
            };

        if (pat_segs.empty()) {
            results.push_back(root);
        } else {
            walk(fs::path(root), 0);
        }
    } else {
        // Double-star: walk entire tree and match each relative path
        std::error_code ec;
        for (auto& entry : fs::recursive_directory_iterator(root, ec)) {
            std::error_code ec2;
            auto rel = fs::relative(entry.path(), root, ec2).string();
            if (ec2) continue;
            // Normalize to forward slashes
            std::replace(rel.begin(), rel.end(), '\\', '/');
            if (match_doublestar(pattern, rel))
                results.push_back(entry.path().string());
        }
    }

    std::sort(results.begin(), results.end());
    return results;
}
