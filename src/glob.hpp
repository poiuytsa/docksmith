#pragma once
#include <string>
#include <vector>

// Resolve a single glob pattern relative to root.
// Supports * (single level) and ** (multi-level).
// Returns sorted, absolute host paths.
std::vector<std::string> resolve_glob(const std::string& root, const std::string& pattern);

// Test whether path (forward-slash separated, relative) matches pattern which
// may contain ** segments.
bool match_doublestar(const std::string& pattern, const std::string& path);
