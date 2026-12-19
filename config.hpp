#pragma once
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

enum class NamesLayout { Chunked, Pool };
enum class ObjectsLayout { Fixed, Chunked };

// Every build-dependent value comes from the config file. There are no defaults
// for game data: a missing key is reported and the dump does not start.
struct Config {
    std::string moduleName;
    std::string outDir;
    uint32_t startDelayMs = 30000;

    NamesLayout names = NamesLayout::Chunked;
    ObjectsLayout objects = ObjectsLayout::Chunked;

    uint64_t gnamesRva = 0;
    uint64_t gobjectsRva = 0;
    bool gnamesDeref = false;
    bool gobjectsDeref = false;

    uint32_t uClassOff = 0, uNameOff = 0, uOuterOff = 0;

    // names_layout = chunked
    uint32_t nChunksOff = 0, nPerChunk = 0, nEntryIndexOff = 0, nEntryStrOff = 0, nIndexShift = 0;
    // names_layout = pool
    uint32_t pBlocksOff = 0, pStride = 0, pEntryStrOff = 0;

    // objects
    uint32_t oObjObjectsOff = 0, oItemsPtrOff = 0, oNumOff = 0, oItemSize = 0, oItemObjectOff = 0;
    uint32_t oPerChunk = 0;  // objects_layout = chunked only
};

struct ConfigResult {
    std::optional<Config> config;
    std::vector<std::string> errors;
};

inline std::string trim(const std::string& s) {
    const char* ws = " \t\r\n";
    const size_t a = s.find_first_not_of(ws);
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(ws) - a + 1);
}

inline ConfigResult parseConfig(const std::string& path) {
    ConfigResult r;
    std::ifstream in(path);
    if (!in) {
        r.errors.push_back("cannot open config file: " + path);
        return r;
    }
    std::unordered_map<std::string, std::string> kv;
    std::string line;
    while (std::getline(in, line)) {
        const size_t hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        kv[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
    }

    Config c;
    auto str = [&](const char* key, std::string& out) {
        auto it = kv.find(key);
        if (it == kv.end() || it->second.empty()) { r.errors.push_back(std::string("missing: ") + key); return false; }
        out = it->second;
        return true;
    };
    auto u64 = [&](const char* key, uint64_t& out) {
        auto it = kv.find(key);
        if (it == kv.end() || it->second.empty()) { r.errors.push_back(std::string("missing: ") + key); return false; }
        char* end = nullptr;
        const unsigned long long v = std::strtoull(it->second.c_str(), &end, 0);
        if (end == it->second.c_str() || *end != '\0') { r.errors.push_back(std::string("not a number: ") + key); return false; }
        out = v;
        return true;
    };
    auto u32 = [&](const char* key, uint32_t& out) {
        uint64_t v = 0;
        if (!u64(key, v)) return false;
        if (v > 0xFFFFFFFFull) { r.errors.push_back(std::string("out of range: ") + key); return false; }
        out = static_cast<uint32_t>(v);
        return true;
    };
    auto flag = [&](const char* key, bool& out) {
        uint64_t v = 0;
        if (!u64(key, v)) return false;
        if (v > 1) { r.errors.push_back(std::string("must be 0 or 1: ") + key); return false; }
        out = v == 1;
        return true;
    };

    str("module", c.moduleName);
    if (auto it = kv.find("out_dir"); it != kv.end()) c.outDir = it->second;
    if (kv.count("start_delay_ms")) u32("start_delay_ms", c.startDelayMs);

    std::string nl, ol;
    if (str("names_layout", nl)) {
        if (nl == "chunked") c.names = NamesLayout::Chunked;
        else if (nl == "pool") c.names = NamesLayout::Pool;
        else r.errors.push_back("names_layout must be chunked or pool");
    }
    if (str("objects_layout", ol)) {
        if (ol == "fixed") c.objects = ObjectsLayout::Fixed;
        else if (ol == "chunked") c.objects = ObjectsLayout::Chunked;
        else r.errors.push_back("objects_layout must be fixed or chunked");
    }

    u64("gnames_rva", c.gnamesRva);
    flag("gnames_deref", c.gnamesDeref);
    u64("gobjects_rva", c.gobjectsRva);
    flag("gobjects_deref", c.gobjectsDeref);
    u32("uobject_class_off", c.uClassOff);
    u32("uobject_name_off", c.uNameOff);
    u32("uobject_outer_off", c.uOuterOff);

    if (nl == "chunked") {
        u32("names_chunks_off", c.nChunksOff);
        u32("names_per_chunk", c.nPerChunk);
        u32("names_entry_index_off", c.nEntryIndexOff);
        u32("names_entry_str_off", c.nEntryStrOff);
        u32("names_index_shift", c.nIndexShift);
        if (c.nPerChunk == 0 && kv.count("names_per_chunk")) r.errors.push_back("names_per_chunk must be > 0");
    } else if (nl == "pool") {
        u32("pool_blocks_off", c.pBlocksOff);
        u32("pool_stride", c.pStride);
        u32("pool_entry_str_off", c.pEntryStrOff);
        if (c.pStride == 0 && kv.count("pool_stride")) r.errors.push_back("pool_stride must be > 0");
    }

    u32("objobjects_off", c.oObjObjectsOff);
    u32("items_ptr_off", c.oItemsPtrOff);
    u32("num_off", c.oNumOff);
    u32("item_size", c.oItemSize);
    u32("item_object_off", c.oItemObjectOff);
    if (ol == "chunked") {
        u32("objects_per_chunk", c.oPerChunk);
        if (c.oPerChunk == 0 && kv.count("objects_per_chunk")) r.errors.push_back("objects_per_chunk must be > 0");
    }
    if (c.oItemSize == 0 && kv.count("item_size")) r.errors.push_back("item_size must be > 0");

    if (r.errors.empty()) r.config = c;
    return r;
}
