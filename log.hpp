#pragma once
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace ulog {

inline std::mutex& mutex() { static std::mutex m; return m; }
inline FILE*& file() { static FILE* f = nullptr; return f; }

inline std::deque<std::string>& ring() { static std::deque<std::string> r; return r; }

// Last log lines, for the on-screen panel.
inline std::vector<std::string> snapshot() {
    std::lock_guard<std::mutex> g(mutex());
    return {ring().begin(), ring().end()};
}

inline void openFile(const std::string& path) {
    std::lock_guard<std::mutex> g(mutex());
    if (!file()) file() = std::fopen(path.c_str(), "a");
}

inline void write(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> g(mutex());
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "UEDumper", buf);
#else
    std::fprintf(stderr, "[UEDumper] %s\n", buf);
#endif
    ring().emplace_back(buf);
    if (ring().size() > 300) ring().pop_front();
    if (file()) { std::fprintf(file(), "%s\n", buf); std::fflush(file()); }
}

}  // namespace ulog
