#pragma once
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>

namespace mem {

// Top-byte tags (HWASan/MTE style) are not part of the address.
constexpr uint64_t kAddrMask = 0x00FFFFFFFFFFFFFFull;

// Reads this process without ever crashing on a bad address. Two backends:
//   ProcMem: pread() on /proc/self/mem (preferred).
//   Pipe:    write() from the target address into a private pipe. The kernel
//            copies from user memory and returns EFAULT (or a short count) on an
//            unreadable page instead of raising SIGSEGV. Used when /proc/self/mem
//            cannot be opened or fails the self-test, as seen on some Android builds.
// Both backends are verified against a known buffer in open(). Thread-safe.
class Reader {
public:
    enum class Mode { None, ProcMem, Pipe };

    Reader() = default;
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    ~Reader() {
        if (fd_ >= 0) ::close(fd_);
        closePipe();
    }

    // preferProcMem=false skips /proc/self/mem and uses the pipe backend (used by tests).
    bool open(bool preferProcMem = true) {
        std::lock_guard<std::mutex> lk(mu_);
        if (mode_ != Mode::None) return true;
        openErrno_ = 0;
        pipeErrno_ = 0;
        procMemSelfTestFailed_ = false;

        if (preferProcMem) fd_ = ::open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
        if (!preferProcMem) {
            openErrno_ = 0;
        } else if (fd_ < 0) {
            openErrno_ = errno;
        } else {
            mode_ = Mode::ProcMem;
            if (!selfTest()) {
                procMemSelfTestFailed_ = true;
                ::close(fd_);
                fd_ = -1;
                mode_ = Mode::None;
            }
        }
        if (mode_ != Mode::None) return true;

        if (!openPipe()) return false;
        mode_ = Mode::Pipe;
        if (!selfTest()) {
            pipeErrno_ = EIO;
            closePipe();
            mode_ = Mode::None;
            return false;
        }
        return true;
    }

    Mode mode() const { std::lock_guard<std::mutex> lk(mu_); return mode_; }
    const char* modeName() const {
        switch (mode()) {
            case Mode::ProcMem: return "/proc/self/mem";
            case Mode::Pipe:    return "pipe fallback";
            default:            return "none";
        }
    }
    int openErrno() const { return openErrno_; }              // errno of open("/proc/self/mem"), 0 if it opened
    int pipeErrno() const { return pipeErrno_; }              // errno of the pipe setup, 0 if fine
    bool procMemSelfTestFailed() const { return procMemSelfTestFailed_; }

    size_t readSome(uint64_t addr, void* dst, size_t len) const {
        std::lock_guard<std::mutex> lk(mu_);
        return readUnlocked(addr, dst, len);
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
    size_t readUnlocked(uint64_t addr, void* dst, size_t len) const {
        addr &= kAddrMask;
        if (mode_ == Mode::None || len == 0 || addr < 0x10000) return 0;
        if (len > UINT64_MAX - addr) return 0;
        return mode_ == Mode::ProcMem ? readProcMem(addr, dst, len) : readPipe(addr, dst, len);
    }

    size_t readProcMem(uint64_t addr, void* dst, size_t len) const {
        size_t done = 0;
        while (done < len) {
            const ssize_t n = ::pread(fd_, static_cast<char*>(dst) + done, len - done,
                                      static_cast<off_t>(addr + done));
            if (n <= 0) break;
            done += static_cast<size_t>(n);
        }
        return done;
    }

    // One write()+read() pair through the pipe. Returns bytes delivered; fewer than
    // `want` means the kernel hit an unreadable page.
    size_t pipeCopy(uint64_t from, char* to, size_t want) const {
        const void* src = reinterpret_cast<const void*>(static_cast<uintptr_t>(from));
        ssize_t w;
        do { w = ::write(pipeW_, src, want); } while (w < 0 && errno == EINTR);
        if (w <= 0) return 0;
        size_t got = 0;
        while (got < static_cast<size_t>(w)) {
            const ssize_t r = ::read(pipeR_, to + got, static_cast<size_t>(w) - got);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { drainPipe(); return got; }
            got += static_cast<size_t>(r);
        }
        return got;
    }

    // The kernel discards the partly copied pipe page when a fault lands inside it,
    // so a short or failed bulk write says nothing about how many leading bytes are
    // readable. After the first miss, go page by page to get exact partial counts.
    size_t readPipe(uint64_t addr, void* dst, size_t len) const {
        auto* out = static_cast<char*>(dst);
        size_t done = 0;
        while (done < len) {
            const size_t want = std::min(len - done, chunk_);
            const size_t got = pipeCopy(addr + done, out + done, want);
            done += got;
            if (got == want) continue;
            while (done < len) {
                const uint64_t cur = addr + done;
                const size_t toBoundary = static_cast<size_t>(4096 - (cur & 4095));
                const size_t w = std::min(len - done, toBoundary);
                const size_t g = pipeCopy(cur, out + done, w);
                done += g;
                if (g != w) break;
            }
            break;
        }
        return done;
    }

    bool selfTest() const {
        uint8_t src[32];
        for (size_t i = 0; i < sizeof src; ++i) src[i] = static_cast<uint8_t>(0xA5u ^ (i * 7u));
        uint8_t dst[32] = {};
        const size_t n = readUnlocked(reinterpret_cast<uintptr_t>(src), dst, sizeof dst);
        return n == sizeof dst && std::memcmp(src, dst, sizeof dst) == 0;
    }

    bool openPipe() {
        int fds[2];
        if (::pipe(fds) != 0) { pipeErrno_ = errno; return false; }
        for (int fd : fds) {
            const int fl = ::fcntl(fd, F_GETFL);
            ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
        pipeR_ = fds[0];
        pipeW_ = fds[1];
#ifdef F_SETPIPE_SZ
        ::fcntl(pipeW_, F_SETPIPE_SZ, 1 << 20);
        const int cap = ::fcntl(pipeW_, F_GETPIPE_SZ);
        chunk_ = cap >= 4096 ? static_cast<size_t>(cap) : 4096;
#else
        chunk_ = 4096;
#endif
        return true;
    }

    void closePipe() {
        if (pipeR_ >= 0) ::close(pipeR_);
        if (pipeW_ >= 0) ::close(pipeW_);
        pipeR_ = pipeW_ = -1;
    }

    void drainPipe() const {
        char buf[512];
        while (::read(pipeR_, buf, sizeof buf) > 0) {}
    }

    mutable std::mutex mu_;
    Mode mode_ = Mode::None;
    int fd_ = -1;
    int pipeR_ = -1;
    int pipeW_ = -1;
    size_t chunk_ = 4096;
    int openErrno_ = 0;
    int pipeErrno_ = 0;
    bool procMemSelfTestFailed_ = false;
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
