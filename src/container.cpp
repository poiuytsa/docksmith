#define _GNU_SOURCE
#include "container.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <sched.h>
#include <signal.h>
#include <stdexcept>
#include <string>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

// ── pivot_root via raw syscall (not in glibc) ─────────────────────────────────

static int do_pivot_root(const char* new_root, const char* put_old) {
    return (int)syscall(SYS_pivot_root, new_root, put_old);
}

// ── Write a single line to a /proc file ──────────────────────────────────────

static bool write_proc_file(const std::string& path, const std::string& content) {
    int fd = open(path.c_str(), O_WRONLY);
    if (fd < 0) return false;
    bool ok = (write(fd, content.c_str(), content.size()) == (ssize_t)content.size());
    close(fd);
    return ok;
}

// ── Container configuration passed via environment variable ──────────────────
// We encode config as a simple "\0"-delimited record:
//   rootfs\0workdir\0env_count\0env[0]\0...\0cmd_count\0cmd[0]\0...

static ContainerConfig decode_config(const char* raw) {
    ContainerConfig cfg;
    std::vector<std::string> parts;
    const char* p = raw;
    const char* end = raw + strlen(raw);
    while (p < end) {
        const char* sep = (const char*)memchr(p, '\x1F', end - p);
        if (!sep) sep = end;
        parts.emplace_back(p, sep);
        p = sep + 1;
    }
    size_t i = 0;
    auto take = [&]() -> std::string {
        return (i < parts.size()) ? parts[i++] : "";
    };
    cfg.rootfs  = take();
    cfg.workdir = take();
    size_t env_n = (size_t)std::stoul(take().empty() ? "0" : parts[i-1]);
    // fix: parse count then items
    i = 3;
    env_n = (size_t)std::stoul(parts[2]);
    for (size_t k = 0; k < env_n; ++k) cfg.env.push_back(take());
    size_t cmd_n = (size_t)std::stoul(take().empty() ? "0" : parts[i-1]);
    i++;
    cmd_n = std::stoul(parts[3 + env_n]);
    i = 4 + env_n;
    for (size_t k = 0; k < cmd_n; ++k) cfg.cmd.push_back(take());
    return cfg;
}

// ── Shared state for container callback ──────────────────────────────────────

static ContainerConfig g_cfg;
static int             g_sync_pipe[2] = {-1, -1}; // parent→child ready signal
static char            g_stack[1 << 20];            // 1 MB child stack

// ── Container callback (runs in new namespaces) ───────────────────────────────

static int container_callback(void* /*unused*/) {
    // Close write end — we are the child.
    close(g_sync_pipe[1]);

    // Block until the parent has set up uid_map / gid_map.
    char dummy;
    (void)read(g_sync_pipe[0], &dummy, 1);
    close(g_sync_pipe[0]);

    // ── Filesystem isolation ────────────────────────────────────────────

    const std::string& rootfs = g_cfg.rootfs;

    // 1. Bind-mount rootfs onto itself so it is a distinct mount point.
    if (mount(rootfs.c_str(), rootfs.c_str(), nullptr, MS_BIND | MS_REC, nullptr) < 0) {
        perror("docksmith: bind mount");
        return 125;
    }

    // 2. Create put-old landing dir inside rootfs.
    std::string put_old = rootfs + "/.old_root";
    mkdir(put_old.c_str(), 0700);

    // 3. pivot_root
    if (do_pivot_root(rootfs.c_str(), put_old.c_str()) < 0) {
        // Fallback: chroot (still safe inside CLONE_NEWNS).
        rmdir(put_old.c_str());
        if (chroot(rootfs.c_str()) < 0) {
            perror("docksmith: chroot");
            return 125;
        }
    } else {
        // 4. Chdir to new root, detach old root.
        if (chdir("/") < 0) { perror("docksmith: chdir /"); return 125; }
        umount2("/.old_root", MNT_DETACH);
        rmdir("/.old_root");
    }

    // 5. Mount /proc for the new PID namespace.
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, nullptr);

    // ── Working directory ───────────────────────────────────────────────

    const char* wd = g_cfg.workdir.empty() ? "/" : g_cfg.workdir.c_str();
    if (chdir(wd) < 0) {
        mkdir(wd, 0755);
        if (chdir(wd) < 0) { perror("docksmith: chdir workdir"); return 125; }
    }

    // ── Environment ────────────────────────────────────────────────────

    clearenv();
    for (auto& kv : g_cfg.env) {
        auto eq = kv.find('=');
        if (eq != std::string::npos)
            setenv(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str(), 1);
    }

    // ── Exec user command ───────────────────────────────────────────────

    if (g_cfg.cmd.empty()) {
        fputs("docksmith: no command to execute\n", stderr);
        return 1;
    }

    std::vector<char*> argv;
    for (auto& s : g_cfg.cmd)
        argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);

    execvp(argv[0], argv.data());
    fprintf(stderr, "docksmith: exec %s: %s\n", argv[0], strerror(errno));
    return errno == ENOENT ? 127 : 126;
}

// ── run_in_container ──────────────────────────────────────────────────────────

int run_in_container(const ContainerConfig& cfg) {
    g_cfg = cfg;

    if (pipe(g_sync_pipe) < 0)
        throw std::runtime_error("pipe() failed");

    // Attempt 1: rootless — add CLONE_NEWUSER so we don't need root.
    int flags = CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWUSER | SIGCHLD;
    pid_t pid = clone(container_callback, g_stack + sizeof(g_stack), flags, nullptr);

    bool using_user_ns = (pid > 0);

    if (pid < 0) {
        // Attempt 2: privileged — drop CLONE_NEWUSER (requires root / CAP_SYS_ADMIN).
        close(g_sync_pipe[0]); close(g_sync_pipe[1]);
        if (pipe(g_sync_pipe) < 0) throw std::runtime_error("pipe() failed");

        flags = CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS | SIGCHLD;
        pid = clone(container_callback, g_stack + sizeof(g_stack), flags, nullptr);
        if (pid < 0)
            throw std::runtime_error(
                "clone() failed. Run as root, or enable user namespaces:\n"
                "  sudo sysctl -w kernel.unprivileged_userns_clone=1");
    }

    if (using_user_ns) {
        // Parent writes uid_map / gid_map so child appears as root in namespace.
        std::string uid_s = "0 " + std::to_string(getuid()) + " 1\n";
        std::string gid_s = "0 " + std::to_string(getgid()) + " 1\n";

        std::string base = "/proc/" + std::to_string(pid) + "/";
        write_proc_file(base + "uid_map",    uid_s);
        write_proc_file(base + "setgroups",  "deny");
        write_proc_file(base + "gid_map",    gid_s);
    }

    // Signal child: close write end so child's read() returns 0 (EOF).
    close(g_sync_pipe[1]);

    int status = 0;
    waitpid(pid, &status, 0);

    // Clean up read end
    close(g_sync_pipe[0]);

    if (WIFEXITED(status))   return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

// ── container_init ────────────────────────────────────────────────────────────
// Called when the binary is re-executed with DOCKSMITH_CONTAINER_CFG set.
// (Alternative entry point kept for compatibility / debugging.)

[[noreturn]] void container_init() {
    const char* raw = getenv("DOCKSMITH_CONTAINER_CFG");
    if (!raw) {
        fputs("docksmith: container_init: DOCKSMITH_CONTAINER_CFG not set\n", stderr);
        exit(1);
    }
    ContainerConfig cfg = decode_config(raw);
    // This path is not normally triggered in the clone() approach,
    // but can be used for debugging by invoking the binary directly.
    g_cfg = cfg;

    // Minimal: just exec inside whatever root we're already in.
    if (cfg.cmd.empty()) { fputs("docksmith: no cmd\n", stderr); exit(1); }
    std::vector<char*> argv;
    for (auto& s : cfg.cmd) argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);
    execvp(argv[0], argv.data());
    perror("docksmith: exec");
    exit(1);
}
