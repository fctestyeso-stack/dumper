#pragma once
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>

namespace mem {

// Top-byte tags (HWASan/MTE style) are not part of the address.
constexpr uint64_t kAddrMask = 0x00FFFFFFFFFFFFFFull;

// Reads this process through /proc/self/mem, so an unmapped address returns a
// short read instead of crashing the game.
class Reader {
public:
    Reader() = default;
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    ~Reader() { if (fd_ >= 0) ::close(fd_); }

    bool open() {
        if (fd_ < 0) fd_ = ::open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
        return fd_ >= 0;
    }

    size_t readSome(uint64_t addr, void* dst, size_t len) const {
        addr &= kAddrMask;
        if (fd_ < 0 || addr < 0x10000) return 0;
        size_t done = 0;
        while (done < len) {
            const ssize_t n = ::pread(fd_, static_cast<char*>(dst) + done, len - done,
                                      static_cast<off_t>(addr + done));
            if (n <= 0) break;
            done += static_cast<size_t>(n);
        }
        return done;
    }

    bool read(uint64_t addr, void* dst, size_t len) const { return readSome(addr, dst, len) == len; }

    template <class T>
    std::optional<T> read(uint64_t addr) const {
        T v{};
        if (!read(addr, &v, sizeof v)) return std::nullopt;
        return v;
    }

    // NUL-terminated narrow string. Empty optional if unreadable or longer than maxLen.
    std::optional<std::string> readCString(uint64_t addr, size_t maxLen) const {
        std::string s;
        char buf[64];
        while (s.size() <= maxLen) {
            const size_t got = readSome(addr + s.size(), buf, sizeof buf);
            if (got == 0) return std::nullopt;
            for (size_t i = 0; i < got; ++i) {
                if (buf[i] == '\0') return s;
                s.push_back(buf[i]);
            }
            if (got < sizeof buf) return std::nullopt;
        }
        return std::nullopt;
    }

    // `chars` UTF-16 code units (not NUL-terminated), returned as UTF-8.
    std::optional<std::string> readUtf16(uint64_t addr, size_t chars) const;

private:
    int fd_ = -1;
};

inline void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

inline std::optional<std::string> Reader::readUtf16(uint64_t addr, size_t chars) const {
    if (chars == 0 || chars > 4096) return std::nullopt;
    std::string out;
    std::string raw(chars * 2, '\0');
    if (!read(addr, raw.data(), raw.size())) return std::nullopt;
    for (size_t i = 0; i < chars; ++i) {
        uint16_t u;
        std::memcpy(&u, raw.data() + i * 2, 2);
        if (u >= 0xD800 && u < 0xDC00 && i + 1 < chars) {
            uint16_t lo;
            std::memcpy(&lo, raw.data() + (i + 1) * 2, 2);
            if (lo >= 0xDC00 && lo < 0xE000) {
                appendUtf8(out, 0x10000 + ((uint32_t(u) - 0xD800) << 10) + (lo - 0xDC00));
                ++i;
                continue;
            }
        }
        appendUtf8(out, u);
    }
    return out;
}

struct ModuleInfo {
    uint64_t base = 0;            // lowest mapped address of the file
    uint64_t fileBackedEnd = 0;   // end of the last file-backed mapping (.bss lies beyond this)
    std::string path;
};

// Finds a loaded library by file name in /proc/self/maps.
inline std::optional<ModuleInfo> findModule(const std::string& baseName) {
    std::ifstream maps("/proc/self/maps");
    if (!maps) return std::nullopt;
    ModuleInfo info;
    bool found = false;
    std::string line;
    while (std::getline(maps, line)) {
        uint64_t start = 0, end = 0, offset = 0;
        char perms[8] = {};
        int pathPos = 0;
        if (std::sscanf(line.c_str(), "%" SCNx64 "-%" SCNx64 " %7s %" SCNx64 " %*s %*s %n",
                        &start, &end, perms, &offset, &pathPos) < 4 || pathPos <= 0)
            continue;
        std::string path = line.substr(static_cast<size_t>(pathPos));
        const size_t slash = path.find_last_of('/');
        const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
        if (name != baseName) continue;
        if (!found || start < info.base) { info.base = start; info.path = path; }
        info.fileBackedEnd = std::max(info.fileBackedEnd, end);
        found = true;
    }
    if (!found) return std::nullopt;
    return info;
}

}  // namespace mem
