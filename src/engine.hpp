#pragma once
#include <string>

struct BuildOptions {
    std::string name;
    std::string tag;
    std::string context; // build context directory
    bool        no_cache = false;
};

void run_build(const BuildOptions& opts);
