#include "tar.hpp"
#include "sha256.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <filesystem>

namespace fs = std::filesystem;

// ── POSIX ustar header (512 bytes) ───────────────────────────────────────────

#pragma pack(push,1)
struct UstarHeader {
    char name[100];
    char mode[8];
    char uid[8];
    char gid[8];
    char size[12];
    char mtime[12];
    char checksum[8];
    char typeflag;
    char linkname[100];
    char magic[6];
    char version[2];
    char uname[32];
    char gname[32];
    char devmajor[8];
    char devminor[8];
    char prefix[155];
    char padding[12];
};
#pragma pack(pop)
static_assert(sizeof(UstarHeader) == 512, "UstarHeader must be 512 bytes");

static const char USTAR_MAGIC[6]   = {'u','s','t','a','r','\0'};
static const char USTAR_VERSION[2] = {'0','0'};

// ── Helpers ───────────────────────────────────────────────────────────────────

static void set_octal(char* field, size_t field_size, unsigned long long val) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%0*llo", (int)(field_size - 1), val);
    memcpy(field, buf, field_size - 1);
    field[field_size - 1] = '\0';
}

static uint32_t checksum(const UstarHeader& h) {
    const auto* raw = reinterpret_cast<const uint8_t*>(&h);
    uint32_t sum = 0;
    for (int i = 0; i < 512; ++i) sum += raw[i];
    // checksum field is treated as spaces (8 × 0x20) during calculation
    for (int i = 148; i < 156; ++i) sum = sum - raw[i] + ' ';
    return sum;
}

static void fill_header(UstarHeader& h, const std::string& arc_path,
                        mode_t mode, char typeflag,
                        uint64_t file_size, const std::string& link = "") {
    memset(&h, 0, sizeof(h));

    // Split arc_path into prefix + name if > 100 chars
    std::string name = arc_path;
    std::string prefix_str;
    if (name.size() > 99) {
        size_t split = name.rfind('/', 154);
        if (split != std::string::npos) {
            prefix_str = name.substr(0, split);
            name       = name.substr(split + 1);
        }
    }
    strncpy(h.name,   name.c_str(),        sizeof(h.name)   - 1);
    strncpy(h.prefix, prefix_str.c_str(),  sizeof(h.prefix) - 1);
    strncpy(h.uname,  "root",              sizeof(h.uname)  - 1);
    strncpy(h.gname,  "root",              sizeof(h.gname)  - 1);
    if (!link.empty())
        strncpy(h.linkname, link.c_str(),  sizeof(h.linkname)- 1);

    memcpy(h.magic,   USTAR_MAGIC,   6);
    memcpy(h.version, USTAR_VERSION, 2);

    set_octal(h.mode,     sizeof(h.mode),     mode & 07777);
    set_octal(h.uid,      sizeof(h.uid),      0);
    set_octal(h.gid,      sizeof(h.gid),      0);
    set_octal(h.size,     sizeof(h.size),     file_size);
    set_octal(h.mtime,    sizeof(h.mtime),    0);   // epoch — reproducible
    set_octal(h.devmajor, sizeof(h.devmajor), 0);
    set_octal(h.devminor, sizeof(h.devminor), 0);

    h.typeflag = typeflag;

    // Write checksum
    uint32_t cs = checksum(h);
    snprintf(h.checksum, sizeof(h.checksum), "%06o", cs);
    h.checksum[6] = '\0';
    h.checksum[7] = ' ';
}

static void append_padding(std::vector<uint8_t>& out, size_t data_size) {
    size_t rem = data_size % 512;
    if (rem) {
        size_t pad = 512 - rem;
        out.insert(out.end(), pad, 0);
    }
}

// ── Write a single entry into out ────────────────────────────────────────────

static void write_entry(std::vector<uint8_t>& out,
                        const std::string& arc_path, const std::string& host_path) {
    struct stat st;
    if (lstat(host_path.c_str(), &st) != 0)
        throw std::runtime_error("lstat failed: " + host_path);

    UstarHeader hdr;

    if (S_ISLNK(st.st_mode)) {
        char link[4096];
        ssize_t n = readlink(host_path.c_str(), link, sizeof(link) - 1);
        if (n < 0) throw std::runtime_error("readlink failed: " + host_path);
        link[n] = '\0';
        fill_header(hdr, arc_path, st.st_mode, '2', 0, std::string(link));
        const auto* raw = reinterpret_cast<const uint8_t*>(&hdr);
        out.insert(out.end(), raw, raw + 512);

    } else if (S_ISDIR(st.st_mode)) {
        std::string dp = arc_path;
        if (dp.empty() || dp.back() != '/') dp += '/';
        fill_header(hdr, dp, st.st_mode, '5', 0);
        const auto* raw = reinterpret_cast<const uint8_t*>(&hdr);
        out.insert(out.end(), raw, raw + 512);

    } else if (S_ISREG(st.st_mode)) {
        fill_header(hdr, arc_path, st.st_mode, '0', (uint64_t)st.st_size);
        const auto* raw = reinterpret_cast<const uint8_t*>(&hdr);
        out.insert(out.end(), raw, raw + 512);

        // File data
        std::ifstream f(host_path, std::ios::binary);
        if (!f.is_open()) throw std::runtime_error("cannot open file: " + host_path);
        std::vector<uint8_t> buf(4096);
        while (f) {
            f.read(reinterpret_cast<char*>(buf.data()), (std::streamsize)buf.size());
            std::streamsize n = f.gcount();
            if (n > 0) out.insert(out.end(), buf.begin(), buf.begin() + n);
        }
        append_padding(out, (size_t)st.st_size);
    }
    // Other types (device, socket, etc.) are silently skipped.
}

// ── Public API ────────────────────────────────────────────────────────────────

std::vector<uint8_t> build_tar(std::vector<TarEntry> entries) {
    // Deduplicate (first occurrence wins) then sort by arc_path.
    std::map<std::string, size_t> seen;
    std::vector<TarEntry> unique;
    for (auto& e : entries) {
        if (!seen.count(e.arc_path)) {
            seen[e.arc_path] = unique.size();
            unique.push_back(e);
        }
    }
    std::sort(unique.begin(), unique.end(),
              [](const TarEntry& a, const TarEntry& b){ return a.arc_path < b.arc_path; });

    std::vector<uint8_t> out;
    for (auto& e : unique)
        write_entry(out, e.arc_path, e.host_path);

    // End-of-archive: two zero 512-byte blocks
    out.insert(out.end(), 1024, 0);
    return out;
}

void extract_tar(const std::vector<uint8_t>& tar_data, const std::string& dest_dir) {
    size_t pos = 0;
    const size_t total = tar_data.size();

    auto read_octal = [](const char* s, size_t n) -> uint64_t {
        uint64_t v = 0;
        for (size_t i = 0; i < n && s[i]; ++i)
            if (s[i] >= '0' && s[i] <= '7') v = v * 8 + (s[i] - '0');
        return v;
    };

    while (pos + 512 <= total) {
        const auto* hdr = reinterpret_cast<const UstarHeader*>(tar_data.data() + pos);
        pos += 512;

        if (hdr->name[0] == '\0') break; // end-of-archive block

        uint64_t file_size = read_octal(hdr->size, sizeof(hdr->size));
        char     type      = hdr->typeflag;
        if (type == '\0') type = '0'; // old-style regular file

        // Sanitize path
        std::string raw_name = std::string(hdr->name, strnlen(hdr->name, 100));
        std::string raw_prefix = std::string(hdr->prefix, strnlen(hdr->prefix, 155));
        std::string name = raw_prefix.empty() ? raw_name : raw_prefix + "/" + raw_name;

        // Strip leading ./ or /
        while (!name.empty() && (name[0]=='.'||name[0]=='/')) {
            if (name.substr(0,2) == "./") name = name.substr(2);
            else if (name[0] == '/') name = name.substr(1);
            else break;
        }
        // Reject path traversal
        if (name.find("..") != std::string::npos) {
            size_t data_blocks = (file_size + 511) / 512;
            pos += data_blocks * 512;
            continue;
        }

        std::string dest = dest_dir + "/" + name;
        // Remove trailing slash for mkdir target
        std::string dest_clean = dest;
        while (!dest_clean.empty() && dest_clean.back() == '/') dest_clean.pop_back();

        switch (type) {
        case '5': // directory
            fs::create_directories(dest_clean);
            break;

        case '0': // regular file
        case '7': {
            fs::create_directories(fs::path(dest_clean).parent_path());
            std::ofstream f(dest_clean, std::ios::binary | std::ios::trunc);
            if (!f.is_open())
                throw std::runtime_error("cannot create: " + dest_clean);
            if (file_size > 0) {
                f.write(reinterpret_cast<const char*>(tar_data.data() + pos),
                        (std::streamsize)file_size);
            }
            // Set permissions from header
            mode_t m = (mode_t)read_octal(hdr->mode, sizeof(hdr->mode));
            if (m) chmod(dest_clean.c_str(), m & 07777);
            break;
        }

        case '2': { // symlink
            std::string target(hdr->linkname, strnlen(hdr->linkname, 100));
            fs::create_directories(fs::path(dest_clean).parent_path());
            std::error_code ec;
            fs::remove(dest_clean, ec);
            fs::create_symlink(target, dest_clean, ec);
            break;
        }

        case '1': { // hard link
            std::string link_target(hdr->linkname, strnlen(hdr->linkname, 100));
            // Strip leading ./
            while (link_target.substr(0,2) == "./") link_target = link_target.substr(2);
            std::string target_path = dest_dir + "/" + link_target;
            fs::create_directories(fs::path(dest_clean).parent_path());
            std::error_code ec;
            fs::remove(dest_clean, ec);
            fs::create_hard_link(target_path, dest_clean, ec);
            break;
        }

        default:
            break;
        }

        size_t data_blocks = (file_size + 511) / 512;
        pos += data_blocks * 512;
    }
}

// ── normalize_tar ─────────────────────────────────────────────────────────────

struct RawEntry {
    UstarHeader hdr;
    std::vector<uint8_t> data;
};

std::vector<uint8_t> normalize_tar(const std::vector<uint8_t>& input) {
    std::vector<RawEntry> entries;
    size_t pos = 0;

    auto read_octal = [](const char* s, size_t n) -> uint64_t {
        uint64_t v = 0;
        for (size_t i = 0; i < n && s[i]; ++i)
            if (s[i] >= '0' && s[i] <= '7') v = v * 8 + (s[i] - '0');
        return v;
    };

    while (pos + 512 <= input.size()) {
        RawEntry e;
        memcpy(&e.hdr, input.data() + pos, 512);
        pos += 512;
        if (e.hdr.name[0] == '\0') break;

        uint64_t file_size = read_octal(e.hdr.size, sizeof(e.hdr.size));
        size_t data_blocks = (file_size + 511) / 512;

        if (file_size > 0 && pos + data_blocks * 512 <= input.size())
            e.data.assign(input.begin() + (std::ptrdiff_t)pos,
                          input.begin() + (std::ptrdiff_t)(pos + file_size));

        // Zero timestamps
        memset(e.hdr.mtime, '0', sizeof(e.hdr.mtime) - 1);
        e.hdr.mtime[sizeof(e.hdr.mtime) - 1] = '\0';

        entries.push_back(std::move(e));
        pos += data_blocks * 512;
    }

    // Sort by name for determinism
    std::sort(entries.begin(), entries.end(), [](const RawEntry& a, const RawEntry& b) {
        return std::string(a.hdr.name) < std::string(b.hdr.name);
    });

    std::vector<uint8_t> out;
    for (auto& e : entries) {
        // Recompute checksum
        uint32_t cs = checksum(e.hdr);
        snprintf(e.hdr.checksum, sizeof(e.hdr.checksum), "%06o", cs);
        e.hdr.checksum[6] = '\0'; e.hdr.checksum[7] = ' ';

        const auto* raw = reinterpret_cast<const uint8_t*>(&e.hdr);
        out.insert(out.end(), raw, raw + 512);

        if (!e.data.empty()) {
            out.insert(out.end(), e.data.begin(), e.data.end());
            append_padding(out, e.data.size());
        }
    }
    out.insert(out.end(), 1024, 0);
    return out;
}

// ── Digest helpers ────────────────────────────────────────────────────────────

std::string digest_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) throw std::runtime_error("cannot open file for digest: " + path);
    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(f)), {});
    auto d = sha256::hash(buf.data(), buf.size());
    return "sha256:" + sha256::to_hex(d);
}

std::string digest_bytes(const std::vector<uint8_t>& data) {
    auto d = sha256::hash(data.data(), data.size());
    return "sha256:" + sha256::to_hex(d);
}
