#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct TarEntry {
    std::string arc_path;  // path inside the archive
    std::string host_path; // absolute path on the host filesystem
};

// Build a reproducible tar archive:
//   - entries sorted by arc_path
//   - all timestamps zeroed (epoch)
//   - uid/gid zeroed
std::vector<uint8_t> build_tar(std::vector<TarEntry> entries);

// Extract tarData into dest_dir.
// Later entries overwrite earlier ones (layer semantics).
// Path traversal attempts are silently skipped.
void extract_tar(const std::vector<uint8_t>& tar_data, const std::string& dest_dir);

// Re-encode an existing tar with sorted entries and zeroed timestamps.
// Used when importing base images.
std::vector<uint8_t> normalize_tar(const std::vector<uint8_t>& input);

// Returns "sha256:<hex>" of file contents, or throws.
std::string digest_file(const std::string& path);

// Returns "sha256:<hex>" of raw bytes.
std::string digest_bytes(const std::vector<uint8_t>& data);
