#pragma once
#include <elf.h>

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "config.hpp"
#include "dumper.hpp"
#include "log.hpp"
#include "memory.hpp"

namespace ue {

struct Range {
    uint64_t begin = 0, end = 0;
};

// Readable address ranges of this process, from /proc/self/maps.
class MapIndex {
public:
    bool load() {
        std::ifstream maps("/proc/self/maps");
        if (!maps) return false;
        ranges_.clear();
        std::string line;
        while (std::getline(maps, line)) {
            uint64_t s = 0, e = 0;
            char perms[8] = {};
            if (std::sscanf(line.c_str(), "%" SCNx64 "-%" SCNx64 " %7s", &s, &e, perms) == 3 && perms[0] == 'r')
                ranges_.push_back({s, e});
        }
        std::sort(ranges_.begin(), ranges_.end(), [](const Range& a, const Range& b) { return a.begin < b.begin; });
        return !ranges_.empty();
    }
    bool readable(uint64_t a) const {
        a &= mem::kAddrMask;
        auto it = std::upper_bound(ranges_.begin(), ranges_.end(), a, [](uint64_t v, const Range& r) { return v < r.begin; });
        if (it == ranges_.begin()) return false;
        --it;
        return a < it->end;
    }
    // Plausible pointer to a structure: 8-aligned and inside a readable mapping.
    bool isPtr(uint64_t v) const { return v >= 0x10000 && (v & 7) == 0 && readable(v); }

private:
    std::vector<Range> ranges_;
};

// Writable PT_LOAD segments (.data/.bss) of the ELF image at `base`, plus the end of the whole image.
inline std::optional<std::vector<Range>> writableSegments(const mem::Reader& r, uint64_t base, uint64_t& imageEnd) {
    const auto eh = r.read<Elf64_Ehdr>(base);
    if (!eh || std::memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64) return std::nullopt;
    if (eh->e_phnum == 0 || eh->e_phnum > 64 || eh->e_phentsize != sizeof(Elf64_Phdr)) return std::nullopt;
    std::vector<Range> out;
    imageEnd = base;
    for (unsigned i = 0; i < eh->e_phnum; ++i) {
        const auto ph = r.read<Elf64_Phdr>(base + eh->e_phoff + uint64_t(i) * sizeof(Elf64_Phdr));
        if (!ph) return std::nullopt;
        if (ph->p_type != PT_LOAD || ph->p_memsz > (1ull << 31)) continue;
        const uint64_t b = base + ph->p_vaddr, e = b + ph->p_memsz;
        imageEnd = std::max(imageEnd, e);
        if (ph->p_flags & PF_W) out.push_back({b, e});
    }
    if (out.empty()) return std::nullopt;
    return out;
}

// Fallback for when the ELF header in memory is unreadable or has been wiped: rebuild the image extent
// and the writable ranges from /proc/self/maps. The image is the run of contiguous mappings that starts
// at `base` and is backed by the module file, plus one read-write anonymous mapping right after it (.bss).
inline std::optional<std::vector<Range>> writableSegmentsFromMaps(const std::string& moduleBaseName, uint64_t base,
                                                                  uint64_t& imageEnd) {
    struct Line { uint64_t start, end; std::string perms, name; bool anon; };
    std::ifstream maps("/proc/self/maps");
    if (!maps) return std::nullopt;
    std::vector<Line> lines;
    std::string text;
    while (std::getline(maps, text)) {
        uint64_t s = 0, e = 0, off = 0;
        char perms[8] = {};
        int pathPos = 0;
        if (std::sscanf(text.c_str(), "%" SCNx64 "-%" SCNx64 " %7s %" SCNx64 " %*s %*s %n", &s, &e, perms, &off, &pathPos) < 4)
            continue;
        std::string path = pathPos > 0 ? text.substr(static_cast<size_t>(pathPos)) : std::string{};
        const size_t slash = path.find_last_of('/');
        lines.push_back({s, e, perms, slash == std::string::npos ? path : path.substr(slash + 1), path.empty() || path.rfind("[anon:", 0) == 0});
    }
    size_t i = 0;
    while (i < lines.size() && lines[i].start != base) ++i;
    if (i == lines.size()) return std::nullopt;
    std::vector<Range> out;
    uint64_t prevEnd = base;
    int anonSeen = 0;
    for (; i < lines.size() && lines[i].start == prevEnd; ++i) {
        const Line& l = lines[i];
        if (l.name == moduleBaseName) {
            // file-backed part of the module
        } else if (l.anon && anonSeen == 0 && l.perms.size() >= 2 && l.perms[0] == 'r' && l.perms[1] == 'w') {
            ++anonSeen;  // .bss
        } else {
            break;
        }
        prevEnd = l.end;
        if (l.perms.size() >= 2 && l.perms[1] == 'w') out.push_back({l.start, l.end});
    }
    imageEnd = prevEnd;
    if (out.empty()) return std::nullopt;
    return out;
}

// Finds GNames, GObjects and the UObject field offsets of a UE4 build by structure, not by signature:
//  - names: a TNameEntryArray whose entry 0 is "None" and entry 1 is "ByteProperty"
//  - objects: an object array whose slots point at objects with vtables inside the module, then the
//    self-referencing UClass "Class" gives ClassPrivate/NamePrivate, its Outer is "/Script/CoreUObject"
// Only the chunked TNameEntryArray layout (UE <= 4.22) is recognised.
class OffsetFinder {
public:
    OffsetFinder(const mem::Reader& r, const MapIndex& maps, uint64_t base, uint64_t imageEnd, std::vector<Range> data)
        : r_(r), maps_(maps), base_(base), imageEnd_(imageEnd), data_(std::move(data)) {}

    // Returns empty string on success and fills `out`; otherwise the reason.
    std::string find(Config& out) {
        cfg_ = Config{};
        cfg_.names = NamesLayout::Chunked;

        uint64_t namesAddr = 0;
        if (auto e = findNames(namesAddr); !e.empty()) return e;
        names_ = std::make_unique<ChunkedNames>(r_, cfg_, namesAddr);

        if (auto e = findObjects(); !e.empty()) return e;
        out = cfg_;
        return {};
    }

    const std::vector<std::string>& evidence() const { return evidence_; }

private:
    struct NamesHit { uint64_t slot; bool deref; uint32_t co, io, so, shift, per; };

    template <class F>
    void forEachPtrSlot(F&& f) const {
        std::vector<uint8_t> buf(1 << 20);
        for (const Range& rg : data_) {
            uint64_t cur = (rg.begin + 7) & ~7ull;
            while (cur < rg.end) {
                const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), rg.end - cur));
                const size_t got = r_.readSome(cur, buf.data(), want);
                for (size_t i = 0; i + 8 <= got; i += 8) {
                    uint64_t v;
                    std::memcpy(&v, buf.data() + i, 8);
                    if (!maps_.isPtr(v)) continue;
                    if (!f(cur + i, v)) return;
                }
                cur = got < want ? ((cur + got) | 0xFFF) + 1 : cur + want;
            }
        }
    }

    // Diagnostic only: counts pointers whose target starts like the first entry of an FNamePool block
    // (2-byte header with length 4 and not wide, then "None"). Does not affect what the finder returns.
    void poolProbe(uint64_t slot, uint64_t v) {
        uint8_t b[8];
        if (!r_.read(v, b, sizeof b)) return;
        uint16_t hdr;
        std::memcpy(&hdr, b, 2);
        if ((hdr & 1) != 0 || (hdr >> 6) != 4 || std::memcmp(b + 2, "None", 4) != 0) return;
        ++poolLikeCount_;
        if (poolLikeRvas_.size() < 8) poolLikeRvas_.push_back(slot - base_);
    }

    std::optional<NamesHit> testNamesAt(uint64_t A) const {
        for (uint32_t co = 0; co <= 0x20; co += 8) {
            const auto c0 = r_.read<uint64_t>(A + co);
            if (!c0 || !maps_.isPtr(*c0)) continue;
            const auto e0 = r_.read<uint64_t>(*c0);
            const auto e1 = r_.read<uint64_t>(*c0 + 8);
            if (!e0 || !e1 || !maps_.isPtr(*e0) || !maps_.isPtr(*e1)) continue;
            uint8_t b0[64], b1[64];
            if (!r_.read(*e0, b0, 64) || !r_.read(*e1, b1, 64)) continue;
            for (uint32_t so = 4; so <= 0x30; so += 4) {
                if (std::memcmp(b0 + so, "None", 5) != 0 || std::memcmp(b1 + so, "ByteProperty", 13) != 0) continue;
                for (uint32_t io = 0; io + 4 <= so; io += 4) {
                    int32_t v0, v1;
                    std::memcpy(&v0, b0 + io, 4);
                    std::memcpy(&v1, b1 + io, 4);
                    if (v0 != 0 || (v1 != 1 && v1 != 2)) continue;
                    const uint32_t shift = v1 == 2 ? 1 : 0;
                    const auto c1 = r_.read<uint64_t>(A + co + 8);
                    if (!c1 || !maps_.isPtr(*c1)) continue;
                    const auto ep = r_.read<uint64_t>(*c1);
                    if (!ep || !maps_.isPtr(*ep)) continue;
                    const auto raw = r_.read<int32_t>(*ep + io);
                    if (!raw || *raw <= 0) continue;
                    const uint32_t per = static_cast<uint32_t>(*raw) >> shift;
                    if (per < 1024 || per > (1u << 20) || (per & (per - 1))) continue;
                    return NamesHit{0, false, co, io, so, shift, per};
                }
            }
        }
        return std::nullopt;
    }

    std::string findNames(uint64_t& namesAddr) {
        std::optional<NamesHit> hit;
        uint64_t hitAddr = 0;
        slotsScanned_ = 0;
        poolLikeCount_ = 0;
        poolLikeRvas_.clear();
        forEachPtrSlot([&](uint64_t slot, uint64_t v) {
            ++slotsScanned_;
            poolProbe(slot, v);
            for (int deref = 1; deref >= 0; --deref) {
                const uint64_t A = deref ? v : slot;
                auto h = testNamesAt(A);
                if (!h) continue;
                Config t = cfg_;
                t.nChunksOff = h->co; t.nEntryIndexOff = h->io; t.nEntryStrOff = h->so;
                t.nIndexShift = h->shift; t.nPerChunk = h->per;
                ChunkedNames probe(r_, t, A);
                const auto n0 = probe.resolve(0), n1 = probe.resolve(1), np = probe.resolve(h->per);
                if (!n0 || *n0 != "None" || !n1 || *n1 != "ByteProperty" || !np || np->empty()) continue;
                h->slot = slot; h->deref = deref != 0;
                hit = h; hitAddr = A;
                return false;
            }
            return true;
        });
        if (!hit) {
            std::string msg = "GNames not found: no chunked TNameEntryArray with None/ByteProperty at entries 0/1 "
                              "(engine may be UE 4.23+ FNamePool, or the engine is not initialised yet); scanned " +
                              std::to_string(slotsScanned_) + " pointer slots; FNamePool-style first entries (len 4, \"None\"): " +
                              std::to_string(poolLikeCount_);
            for (uint64_t rva : poolLikeRvas_) msg += " slot RVA 0x" + toHex(rva);
            return msg;
        }
        cfg_.gnamesRva = hit->slot - base_;
        cfg_.gnamesDeref = hit->deref;
        cfg_.nChunksOff = hit->co; cfg_.nEntryIndexOff = hit->io; cfg_.nEntryStrOff = hit->so;
        cfg_.nIndexShift = hit->shift; cfg_.nPerChunk = hit->per;
        namesAddr = hitAddr;
        evidence_.push_back("GNames: entry0=\"None\", entry1=\"ByteProperty\", chunk1 first index implies names_per_chunk");
        return {};
    }

    bool looksObject(uint64_t q) const {
        if (!maps_.isPtr(q)) return false;
        const auto vt = r_.read<uint64_t>(q);
        return vt && *vt >= base_ && *vt < imageEnd_;
    }

    std::optional<std::string> fnameAt(uint64_t addr) const {
        const auto idx = r_.read<int32_t>(addr);
        const auto num = r_.read<int32_t>(addr + 4);
        if (!idx || !num || *idx <= 0 || *num != 0) return std::nullopt;
        return names_->resolve(static_cast<uint32_t>(*idx));
    }

    // Stage 1: does the pointer in `slot` lead to an array of items whose first field is a UObject*?
    struct ObjHit { uint64_t slot, items; bool chunked; uint32_t stride; };
    std::optional<ObjHit> testObjectsAt(uint64_t slot, uint64_t v) const {
        for (int chunked = 1; chunked >= 0; --chunked) {
            uint64_t C = v;
            if (chunked) {
                const auto t = r_.read<uint64_t>(v);
                if (!t) continue;
                C = *t;
            }
            if (!maps_.isPtr(C)) continue;
            uint8_t buf[16 * 64];
            const size_t got = r_.readSome(C, buf, sizeof buf);
            for (uint32_t stride = 16; stride <= 64; stride += 8) {
                int valid = 0, bad = 0;
                for (int k = 0; k < 16; ++k) {
                    if (size_t(k) * stride + 8 > got) { bad = 99; break; }
                    uint64_t q;
                    std::memcpy(&q, buf + size_t(k) * stride, 8);
                    if (q == 0) continue;
                    looksObject(q) ? ++valid : ++bad;
                }
                if (bad <= 1 && valid >= 10) return ObjHit{slot, C, chunked != 0, stride};
            }
        }
        return std::nullopt;
    }

    std::string findObjects() {
        std::string lastErr = "GObjects not found: no array of UObject* items with vtables inside the module";
        std::string deriveErr;
        bool done = false;
        forEachPtrSlot([&](uint64_t slot, uint64_t v) {
            const auto h = testObjectsAt(slot, v);
            if (!h) return true;
            Config saved = cfg_;
            const std::string e = deriveObjectLayout(*h, v);
            if (e.empty()) { done = true; return false; }
            cfg_ = saved;
            lastErr = "object array candidate at RVA 0x" + toHex(slot - base_) + " rejected: " + e;
            return true;
        });
        return done ? std::string{} : lastErr;
    }

    static std::string toHex(uint64_t v) {
        char b[32];
        std::snprintf(b, sizeof b, "%" PRIx64, v);
        return b;
    }

    // Stage 2: derive UObject offsets and the remaining array parameters for a stage-1 candidate.
    std::string deriveObjectLayout(const ObjHit& h, uint64_t slotValue) {
        constexpr size_t kSlots = 8192;
        std::vector<uint8_t> buf(kSlots * h.stride);
        const size_t got = r_.readSome(h.items, buf.data(), buf.size());
        std::vector<std::pair<uint32_t, uint64_t>> sample;
        for (uint32_t k = 0; size_t(k + 1) * h.stride <= got; ++k) {
            uint64_t q;
            std::memcpy(&q, buf.data() + size_t(k) * h.stride, 8);
            if (q && looksObject(q)) sample.emplace_back(k, q);
        }
        if (sample.size() < 16) return "too few live objects in the first slots";

        uint32_t classOff = 0, nameOff = 0, outerOff = 0;
        bool haveClass = false;
        for (const auto& [slotIdx, obj] : sample) {
            (void)slotIdx;
            uint8_t ob[0x80];
            if (!r_.read(obj, ob, sizeof ob)) continue;
            for (uint32_t o = 8; o <= 0x40 && !haveClass; o += 8) {
                uint64_t q;
                std::memcpy(&q, ob + o, 8);
                if (q != obj) continue;  // only the UClass "Class" points at itself
                for (uint32_t n = 8; n <= 0x60; n += 4) {
                    int32_t idx, num;
                    std::memcpy(&idx, ob + n, 4);
                    std::memcpy(&num, ob + n + 4, 4);
                    if (idx <= 0 || num != 0) continue;
                    const auto s = names_->resolve(static_cast<uint32_t>(idx));
                    if (s && *s == "Class") {
                        classOff = o; nameOff = n; haveClass = true;
                        for (uint32_t o2 = 8; o2 <= 0x60; o2 += 8) {
                            if (o2 == o) continue;
                            uint64_t p;
                            std::memcpy(&p, ob + o2, 8);
                            if (!maps_.isPtr(p)) continue;
                            const auto pn = fnameAt(p + n);
                            if (pn && *pn == "/Script/CoreUObject") { outerOff = o2; break; }
                        }
                        break;
                    }
                }
            }
            if (haveClass) break;
        }
        if (!haveClass) return "no self-referencing UClass named \"Class\" among the first objects";
        if (outerOff == 0) return "UClass Class found but its Outer \"/Script/CoreUObject\" was not";

        // InternalIndex: the int32 that equals the slot number for (nearly) every sampled object.
        uint32_t internalOff = 0;
        {
            const size_t n = std::min<size_t>(sample.size(), 256);
            for (uint32_t off = 4; off <= 0x1C && !internalOff; off += 4) {
                size_t match = 0;
                for (size_t i = 0; i < n; ++i) {
                    const auto v = r_.read<int32_t>(sample[i].second + off);
                    if (v && *v == static_cast<int32_t>(sample[i].first)) ++match;
                }
                if (match * 10 >= n * 9) internalOff = off;
            }
        }

        // num_off: smallest plausible int32 after the pointer (Num <= Max in both layouts).
        uint32_t numOff = 0;
        int32_t numVal = 0;
        for (uint32_t o = 8; o <= 0x40; o += 4) {
            const auto v = r_.read<int32_t>(h.slot + o);
            if (v && *v >= 1000 && *v <= 16'000'000 && (numOff == 0 || *v < numVal)) { numOff = o; numVal = *v; }
        }
        if (!numOff) return "element count field not found after the items pointer";

        uint32_t perChunk = 0;
        if (h.chunked) {
            if (!internalOff) return "InternalIndex offset not found, cannot derive objects_per_chunk";
            const auto c1 = r_.read<uint64_t>(slotValue + 8);
            if (!c1 || !maps_.isPtr(*c1)) return "second object chunk not present";
            for (uint32_t k = 0; k < 64 && !perChunk; ++k) {
                const auto q = r_.read<uint64_t>(*c1 + uint64_t(k) * h.stride);
                if (!q || !looksObject(*q)) continue;
                const auto idx = r_.read<int32_t>(*q + internalOff);
                if (!idx || *idx < static_cast<int32_t>(k)) continue;
                const uint32_t per = static_cast<uint32_t>(*idx) - k;
                if (per >= 1024 && per <= (1u << 22) && !(per & (per - 1))) perChunk = per;
            }
            if (!perChunk) return "objects_per_chunk not derivable from chunk 1";
        }

        cfg_.objects = h.chunked ? ObjectsLayout::Chunked : ObjectsLayout::Fixed;
        cfg_.gobjectsRva = h.slot - base_;
        cfg_.gobjectsDeref = false;
        cfg_.oObjObjectsOff = 0;
        cfg_.oItemsPtrOff = 0;
        cfg_.oNumOff = numOff;
        cfg_.oItemSize = h.stride;
        cfg_.oItemObjectOff = 0;
        cfg_.oPerChunk = perChunk;
        cfg_.uClassOff = classOff;
        cfg_.uNameOff = nameOff;
        cfg_.uOuterOff = outerOff;
        internalIndexOff_ = internalOff;
        evidence_.push_back("GObjects: items hold UObject* with vtable inside the module");
        evidence_.push_back("UObject: ClassPrivate found via self-referencing UClass \"Class\"; Outer = \"/Script/CoreUObject\"");
        return {};
    }

public:
    uint32_t internalIndexOff() const { return internalIndexOff_; }

private:
    const mem::Reader& r_;
    const MapIndex& maps_;
    uint64_t base_, imageEnd_;
    std::vector<Range> data_;
    Config cfg_;
    std::unique_ptr<ChunkedNames> names_;
    std::vector<std::string> evidence_;
    uint64_t slotsScanned_ = 0;
    uint64_t poolLikeCount_ = 0;
    std::vector<uint64_t> poolLikeRvas_;
    uint32_t internalIndexOff_ = 0;
};

inline std::string toConfigText(const Config& c, const std::string& modulePath, uint64_t base, uint32_t internalIndexOff) {
    auto hex = [](uint64_t v) { char b[32]; std::snprintf(b, sizeof b, "0x%" PRIx64, v); return std::string(b); };
    std::ostringstream o;
    o << "# Offsets found at runtime by ue_dumper for ONE running build.\n"
      << "# module path: " << modulePath << "\n# load base this run: " << hex(base) << "\n"
      << "# *_rva values are relative to the module load base (not file offsets).\n"
      << "# gobjects_rva points at the ObjObjects array (items pointer slot) inside GUObjectArray, not at its start.\n"
      << "# UObject::InternalIndex offset: " << (internalIndexOff ? hex(internalIndexOff) : std::string("not found")) << "\n\n"
      << "module = " << c.moduleName << "\n"
      << "names_layout = chunked\n"
      << "objects_layout = " << (c.objects == ObjectsLayout::Chunked ? "chunked" : "fixed") << "\n"
      << "gnames_rva = " << hex(c.gnamesRva) << "\n"
      << "gnames_deref = " << (c.gnamesDeref ? 1 : 0) << "\n"
      << "gobjects_rva = " << hex(c.gobjectsRva) << "\n"
      << "gobjects_deref = 0\n"
      << "uobject_class_off = " << hex(c.uClassOff) << "\n"
      << "uobject_name_off = " << hex(c.uNameOff) << "\n"
      << "uobject_outer_off = " << hex(c.uOuterOff) << "\n"
      << "names_chunks_off = " << hex(c.nChunksOff) << "\n"
      << "names_per_chunk = " << c.nPerChunk << "\n"
      << "names_entry_index_off = " << hex(c.nEntryIndexOff) << "\n"
      << "names_entry_str_off = " << hex(c.nEntryStrOff) << "\n"
      << "names_index_shift = " << c.nIndexShift << "\n"
      << "objobjects_off = 0\nitems_ptr_off = 0\n"
      << "num_off = " << hex(c.oNumOff) << "\n"
      << "item_size = " << c.oItemSize << "\n"
      << "item_object_off = 0\n";
    if (c.objects == ObjectsLayout::Chunked) o << "objects_per_chunk = " << c.oPerChunk << "\n";
    return o.str();
}

}  // namespace ue
