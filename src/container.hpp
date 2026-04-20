#pragma once
#include <string>
#include <vector>

struct ContainerConfig {
    std::string              rootfs;
    std::vector<std::string> env;
    std::string              workdir;
    std::vector<std::string> cmd;
};

// Assemble an isolated container rooted at rootfs, run cmd, and block until exit.
// Uses: CLONE_NEWUSER + CLONE_NEWNS + CLONE_NEWPID + CLONE_NEWUTS (rootless),
// falling back to CLONE_NEWNS + CLONE_NEWPID + CLONE_NEWUTS (requires root).
// Throws std::runtime_error if the container fails to start.
// Returns the container's exit code (0 = success).
int run_in_container(const ContainerConfig& cfg);

// Called by main() when the binary is re-executed with "__container_init__".
// Completes namespace setup (pivot_root / chroot, proc, env, exec).
// Does not return on success (exec replaces the process).
[[noreturn]] void container_init();
