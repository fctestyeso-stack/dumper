#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "config.hpp"
#include "log.hpp"
#include "memory.hpp"

namespace ue {

constexpr size_t kMaxNameLen = 1024;

// Resolves a name index (FName::ComparisonIndex) to text.
class NameSource {
public:
    virtual ~NameSource() = default;
    virtual std::optional<std::string> resolve(uint32_t id) const = 0;
};

// UE <= 4.22 style: TNameEntryArray, chunks of FNameEntry*.
class ChunkedNames final : public NameSource {
public:
    ChunkedNames(const mem::Reader& r, const Config& c, uint64_t arrayAddr) : r_(r), c_(c), arr_(arrayAddr) {}

    std::optional<std::string> resolve(uint32_t id) const override {
        const uint32_t chunk = id / c_.nPerChunk, within = id % c_.nPerChunk;
        const auto chunkPtr = r_.read<uint64_t>(arr_ + c_.nChunksOff + 8ull * chunk);
        if (!chunkPtr || !*chunkPtr) return std::nullopt;
        const auto entry = r_.read<uint64_t>(*chunkPtr + 8ull * within);
        if (!entry || !*entry) return std::nullopt;
        const auto rawIndex = r_.read<int32_t>(*entry + c_.nEntryIndexOff);
        if (!rawIndex || *rawIndex < 0) return std::nullopt;
        const uint32_t ri = static_cast<uint32_t>(*rawIndex);
        if ((ri >> c_.nIndexShift) != id) return std::nullopt;  // entry does not belong to this id
        const bool wide = c_.nIndexShift >= 1 && (ri & 1u);
        if (wide) {
            // length unknown up front: scan for the terminator
            std::string raw;
            for (size_t n = 0; n < kMaxNameLen; ++n) {
                const auto ch = r_.read<uint16_t>(*entry + c_.nEntryStrOff + 2 * n);
                if (!ch) return std::nullopt;
                if (*ch == 0) return r_.readUtf16(*entry + c_.nEntryStrOff, n ? n : 1).value_or("");
            }
            return std::nullopt;
        }
        return r_.readCString(*entry + c_.nEntryStrOff, kMaxNameLen);
    }

private:
    const mem::Reader& r_;
    const Config& c_;
    uint64_t arr_;
};

// UE >= 4.23 style: FNamePool blocks of variable-length FNameEntry.
// Header decode (len = header >> 6, wide = header & 1) follows the UE source for
// FNameEntryHeader; the "None" self-test at startup catches a mismatch.
class PoolNames final : public NameSource {
public:
    PoolNames(const mem::Reader& r, const Config& c, uint64_t poolAddr) : r_(r), c_(c), pool_(poolAddr) {}

    std::optional<std::string> resolve(uint32_t id) const override {
        const uint32_t block = id >> 16, off = (id & 0xFFFFu) * c_.pStride;
        if (block >= 8192) return std::nullopt;
        const auto blockPtr = r_.read<uint64_t>(pool_ + c_.pBlocksOff + 8ull * block);
        if (!blockPtr || !*blockPtr) return std::nullopt;
        const uint64_t entry = *blockPtr + off;
        const auto header = r_.read<uint16_t>(entry);
        if (!header) return std::nullopt;
        const size_t len = *header >> 6;
        const bool wide = (*header & 1u) != 0;
        if (len == 0 || len > kMaxNameLen) return std::nullopt;
        if (wide) return r_.readUtf16(entry + c_.pEntryStrOff, len);
        std::string s(len, '\0');
        if (!r_.read(entry + c_.pEntryStrOff, s.data(), len)) return std::nullopt;
        return s;
    }

private:
    const mem::Reader& r_;
    const Config& c_;
    uint64_t pool_;
};

class ObjectArray {
public:
    ObjectArray(const mem::Reader& r, const Config& c, uint64_t arrayAddr) : r_(r), c_(c), arr_(arrayAddr) {}

    std::optional<int32_t> count() const {
        const auto n = r_.read<int32_t>(arr_ + c_.oNumOff);
        if (!n || *n <= 0 || *n > 16'000'000) return std::nullopt;
        return *n;
    }

    // Returns the UObject* of slot `index`, 0 for an empty slot, nullopt if unreadable.
    std::optional<uint64_t> object(int32_t index) const {
        const auto items = r_.read<uint64_t>(arr_ + c_.oItemsPtrOff);
        if (!items || !*items) return std::nullopt;
        uint64_t item = 0;
        if (c_.objects == ObjectsLayout::Fixed) {
            item = *items + uint64_t(index) * c_.oItemSize;
        } else {
            const auto chunk = r_.read<uint64_t>(*items + 8ull * (uint32_t(index) / c_.oPerChunk));
            if (!chunk || !*chunk) return uint64_t{0};
            item = *chunk + uint64_t(uint32_t(index) % c_.oPerChunk) * c_.oItemSize;
        }
        return r_.read<uint64_t>(item + c_.oItemObjectOff);
    }

private:
    const mem::Reader& r_;
    const Config& c_;
    uint64_t arr_;
};

class Dumper {
public:
    Dumper(const mem::Reader& r, const Config& c, uint64_t base) : r_(r), c_(c), base_(base) {}

    // Returns an empty string on success, otherwise the failure reason.
    std::string run() {
        const auto namesAddr = locate(c_.gnamesRva, c_.gnamesDeref, "GNames");
        if (!namesAddr) return "GNames address could not be resolved (RVA wrong, or deref flag wrong)";
        const auto objsAddr = locate(c_.gobjectsRva, c_.gobjectsDeref, "GObjects");
        if (!objsAddr) return "GObjects address could not be resolved (RVA wrong, or deref flag wrong)";

        if (c_.names == NamesLayout::Chunked) names_ = std::make_unique<ChunkedNames>(r_, c_, *namesAddr);
        else names_ = std::make_unique<PoolNames>(r_, c_, *namesAddr);

        const auto none = names_->resolve(0);
        if (!none || *none != "None")
            return "name self-test failed: index 0 did not resolve to \"None\" (got " +
                   (none ? "\"" + *none + "\"" : std::string("unreadable")) +
                   "); check gnames_rva, gnames_deref and the names_* / pool_* offsets";
        ulog::write("name self-test ok: index 0 = None");

        ObjectArray objs(r_, c_, *objsAddr + c_.oObjObjectsOff);
        const auto total = objs.count();
        if (!total) return "object count unreadable or implausible; check gobjects_rva, gobjects_deref, objobjects_off, num_off";
        ulog::write("object slots: %d", *total);

        const std::string objPath = c_.outDir + "/ObjectsDump.txt";
        std::ofstream out(objPath);
        if (!out) return "cannot write " + objPath;

        int32_t dumped = 0, empty = 0, failed = 0;
        for (int32_t i = 0; i < *total; ++i) {
            const auto obj = objs.object(i);
            if (!obj) { ++failed; continue; }
            if (*obj == 0) { ++empty; continue; }
            const auto full = fullName(*obj);
            if (!full) { ++failed; continue; }
            char head[64];
            std::snprintf(head, sizeof head, "[%d] 0x%llx ", i, static_cast<unsigned long long>(*obj));
            out << head << *full << '\n';
            ++dumped;
            if (i % 200000 == 0 && i) ulog::write("progress: slot %d / %d", i, *total);
        }
        out.flush();
        ulog::write("objects dumped=%d empty=%d failed=%d -> %s", dumped, empty, failed, objPath.c_str());
        if (dumped == 0) return "no object could be resolved; check uobject_* offsets and item_* settings";

        std::vector<std::pair<uint32_t, std::string>> sorted(nameCache_.begin(), nameCache_.end());
        std::sort(sorted.begin(), sorted.end());
        const std::string namesPath = c_.outDir + "/NamesDump.txt";
        std::ofstream nout(namesPath);
        if (!nout) return "cannot write " + namesPath;
        for (const auto& [id, s] : sorted) nout << "[" << id << "] " << s << '\n';
        ulog::write("names referenced by dumped objects: %zu -> %s", sorted.size(), namesPath.c_str());
        return {};
    }

private:
    std::optional<uint64_t> locate(uint64_t rva, bool deref, const char* what) const {
        uint64_t addr = base_ + rva;
        if (deref) {
            const auto p = r_.read<uint64_t>(addr);
            if (!p || !*p) return std::nullopt;
            addr = *p & mem::kAddrMask;
        } else if (!r_.read<uint64_t>(addr)) {
            return std::nullopt;
        }
        ulog::write("%s at 0x%llx", what, static_cast<unsigned long long>(addr));
        return addr;
    }

    std::optional<std::string> nameFromIndex(uint32_t id) {
        if (auto it = nameCache_.find(id); it != nameCache_.end()) return it->second;
        auto s = names_->resolve(id);
        if (s) nameCache_.emplace(id, *s);
        return s;
    }

    // FName = { int32 ComparisonIndex; int32 Number } at the given address.
    std::optional<std::string> fname(uint64_t addr) {
        const auto idx = r_.read<int32_t>(addr);
        const auto num = r_.read<int32_t>(addr + 4);
        if (!idx || !num || *idx < 0 || *num < 0) return std::nullopt;
        auto s = nameFromIndex(static_cast<uint32_t>(*idx));
        if (!s) return std::nullopt;
        if (*num > 0) *s += "_" + std::to_string(*num - 1);
        return s;
    }

    std::optional<std::string> fullName(uint64_t obj) {
        const auto cls = r_.read<uint64_t>(obj + c_.uClassOff);
        if (!cls || !*cls) return std::nullopt;
        const auto className = fname(*cls + c_.uNameOff);
        if (!className) return std::nullopt;

        std::vector<std::string> parts;
        uint64_t cur = obj;
        for (int depth = 0; depth < 24 && cur; ++depth) {
            const auto n = fname(cur + c_.uNameOff);
            if (!n) return std::nullopt;
            parts.push_back(*n);
            const auto outer = r_.read<uint64_t>(cur + c_.uOuterOff);
            if (!outer) return std::nullopt;
            cur = *outer;
        }
        if (cur) return std::nullopt;  // outer chain too deep: probably wrong offsets
        std::string path;
        for (size_t i = parts.size(); i-- > 0;) {
            path += parts[i];
            if (i) path += '.';
        }
        return *className + " " + path;
    }

    const mem::Reader& r_;
    const Config& c_;
    uint64_t base_;
    std::unique_ptr<NameSource> names_;
    std::unordered_map<uint32_t, std::string> nameCache_;
};

}  // namespace ue
