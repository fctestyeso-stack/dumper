#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cinttypes>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "config.hpp"
#include "dumper.hpp"
#include "finder.hpp"
#include "log.hpp"
#include "memory.hpp"
#include "shared_state.hpp"
#ifdef UE_DUMPER_UI
#include "ui.hpp"
#endif

namespace {

constexpr const char* kDefaultModule = "libUE4.so";  // standard name of the UE4 engine library on Android

std::string packageName() {
    std::ifstream f("/proc/self/cmdline", std::ios::binary);
    std::string s;
    std::getline(f, s, '\0');
    return s;
}

bool dirWritable(const std::string& dir) {
    ::mkdir(dir.c_str(), 0771);
    const std::string probe = dir + "/.ue_dumper_probe";
    std::ofstream t(probe);
    if (!t) return false;
    t.close();
    ::unlink(probe.c_str());
    return true;
}

// App-specific external storage first (easy to pull with adb), then internal storage.
std::string chooseOutDir() {
    const std::string pkg = packageName();
    const std::string candidates[] = {
        "/storage/emulated/0/Android/data/" + pkg + "/files",
        "/data/user/0/" + pkg + "/files",
        "/data/data/" + pkg + "/files",
        "/data/local/tmp",
    };
    for (const auto& d : candidates)
        if (!pkg.empty() && dirWritable(d)) return d;
    return "/data/local/tmp";
}

bool fileExists(const std::string& p) {
    struct stat st{};
    return ::stat(p.c_str(), &st) == 0;
}

// Sleeps up to `ms`; returns true early if the panel asked for a run.
bool waitOrRequest(int ms) {
    for (int t = 0; t < ms; t += 100) {
        if (shared::state().runRequested.exchange(false)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

void publishOffsets(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> kv;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        kv.emplace_back(trim(line.substr(0, eq)), trim(line.substr(eq + 1)));
    }
    std::lock_guard<std::mutex> g(shared::state().m);
    shared::state().offsets = std::move(kv);
}

// One full attempt: find offsets, write Offsets.txt, run the dump. Empty string on success.
std::string runOnce(const mem::Reader& reader, const mem::ModuleInfo& mod, const std::string& moduleName,
                    const std::string& outDir) {
    ue::MapIndex maps;
    uint64_t imageEnd = 0;
    if (!maps.load()) return "cannot parse /proc/self/maps";
    auto segs = ue::writableSegments(reader, mod.base, imageEnd);
    if (!segs) {
        static bool logged = false;
        uint8_t head[16] = {};
        const size_t got = reader.readSome(mod.base, head, sizeof head);
        if (!logged) {
            char hex[16 * 3 + 1] = {};
            for (size_t i = 0; i < got && i < sizeof head; ++i) std::snprintf(hex + i * 3, 4, "%02x ", head[i]);
            ulog::write("ELF header not usable at base 0x%" PRIx64 ": read %zu bytes: %s- using /proc/self/maps instead",
                        mod.base, got, hex);
        }
        segs = ue::writableSegmentsFromMaps(moduleName, mod.base, imageEnd);
        if (!segs) return "cannot determine the module image: ELF header unusable and the /proc/self/maps fallback found nothing";
        if (!logged) ulog::write("image from maps: end=0x%" PRIx64 ", writable ranges=%zu", imageEnd, segs->size());
        logged = true;
    }

    ue::OffsetFinder finder(reader, maps, mod.base, imageEnd, *segs);
    Config cfg;
    if (const std::string e = finder.find(cfg); !e.empty()) return e;
    cfg.moduleName = moduleName;
    cfg.outDir = outDir;
    const std::string text = ue::toConfigText(cfg, mod.path, mod.base, finder.internalIndexOff());
    std::ofstream(outDir + "/Offsets.txt") << text;
    publishOffsets(text);
    ulog::write("offsets found, written to %s/Offsets.txt", outDir.c_str());
    shared::setPhase("dumping objects");
    return ue::Dumper(reader, cfg, mod.base).run();
}

void worker() {
    const std::string outDir = chooseOutDir();
    ulog::openFile(outDir + "/UEDumper.log");
    ulog::write("output folder: %s", outDir.c_str());
    {
        std::lock_guard<std::mutex> g(shared::state().m);
        shared::state().outDir = outDir;
    }

    // Optional manual override: a filled ue_dumper.cfg in the output folder or /data/local/tmp.
    std::optional<Config> manual;
    for (const std::string& p : {outDir + "/ue_dumper.cfg", std::string("/data/local/tmp/ue_dumper.cfg")}) {
        if (!fileExists(p)) continue;
        auto parsed = parseConfig(p);
        ulog::write("manual config found: %s", p.c_str());
        for (const auto& e : parsed.errors) ulog::write("config error: %s", e.c_str());
        manual = parsed.config;
        break;
    }
    const std::string moduleName = manual ? manual->moduleName : kDefaultModule;

    shared::setPhase("waiting for " + moduleName);
    std::optional<mem::ModuleInfo> mod;
    for (int i = 0; i < 240 && !(mod = mem::findModule(moduleName)); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    if (!mod) {
        shared::setPhase("module not found");
        ulog::write("module %s not found in /proc/self/maps", moduleName.c_str());
        return;
    }
    ulog::write("module %s base=0x%" PRIx64, mod->path.c_str(), mod->base);
#ifdef UE_DUMPER_UI
    ui::install();
#endif

    mem::Reader reader;
    if (!reader.open()) {
        shared::setPhase("no working memory reader");
        ulog::write("no working memory reader: /proc/self/mem open errno=%d (%s), selftest failed=%d, pipe errno=%d",
                    reader.openErrno(), std::strerror(reader.openErrno()),
                    reader.procMemSelfTestFailed() ? 1 : 0, reader.pipeErrno());
        return;
    }
    ulog::write("memory reader: %s (/proc/self/mem open errno=%d %s, selftest failed=%d)", reader.modeName(),
                reader.openErrno(), std::strerror(reader.openErrno()), reader.procMemSelfTestFailed() ? 1 : 0);

    if (manual) {
        Config cfg = *manual;
        cfg.outDir = outDir;
        shared::setPhase("manual config: waiting for engine");
        std::this_thread::sleep_for(std::chrono::milliseconds(cfg.startDelayMs));
        const std::string err = ue::Dumper(reader, cfg, mod->base).run();
        shared::setPhase(err.empty() ? "done" : "failed: " + err);
        ulog::write(err.empty() ? "done" : "FAILED: %s", err.c_str());
        return;
    }

    // Automatic mode: let the engine boot, then retry until it succeeds.
    shared::setPhase("waiting for the engine to boot");
    waitOrRequest(15000);
    std::string err;
    for (int attempt = 1; attempt <= 24; ++attempt) {
        shared::setPhase("searching offsets (attempt " + std::to_string(attempt) + ")");
        err = runOnce(reader, *mod, moduleName, outDir);
        if (err.empty()) break;
        ulog::write("attempt %d: %s", attempt, err.c_str());
        shared::setPhase("retrying: " + err);
        waitOrRequest(10000);
    }
    shared::setPhase(err.empty() ? "done" : "failed: " + err);
    ulog::write(err.empty() ? "done" : "gave up: %s", err.c_str());

    // Idle: the panel's button can start another run.
    for (;;) {
        if (!waitOrRequest(500)) continue;
        shared::setPhase("searching offsets (manual run)");
        err = runOnce(reader, *mod, moduleName, outDir);
        shared::setPhase(err.empty() ? "done" : "failed: " + err);
        ulog::write(err.empty() ? "done" : "run failed: %s", err.c_str());
    }
}

__attribute__((constructor)) void onLoad() {
    std::thread(worker).detach();
}

}  // namespace
