// Host-only check of OffsetFinder against a fake world (names + chunked object array + UObjects).
// All layout numbers here belong to the fake world only, not to any game.
#include <iostream>
#include "../src/finder.hpp"

constexpr int kPer = 1024;
struct Entry { int32_t index; int32_t pad; uint64_t hashNext; char str[48]; };
struct Obj { uint64_t vt; uint32_t flags; int32_t internalIndex; uint64_t cls; int32_t nameIdx, nameNum; uint64_t outer; uint8_t pad[32]; };
struct Item { uint64_t obj; int32_t flags, cluster, serial, pad; };

alignas(16) static char fakeModule[4096];          // stands in for libUE4.so (vtable target)
static Entry entries[kPer * 2];
static Entry* chunk0[kPer]; static Entry* chunk1[kPer];
static uint64_t nameChunks[16];
static Obj objs[kPer + 8];
static Item items0[kPer], items1[kPer];
static uint64_t itemChunks[4];
// "data segment": a names global (inline TNameEntryArray) and a GUObjectArray-like struct
struct { uint64_t pad0[3]; uint64_t chunks[16]; int32_t num; } gNames;  // Chunks at +0x18
struct { int32_t a, b, c; uint8_t pad[4]; uint64_t objects; uint64_t pre; int32_t max, num, maxChunks, numChunks; } gObjs;

int main() {
    auto setName = [](int i, const char* s, uint32_t shift) {
        entries[i] = {}; entries[i].index = int32_t(i << shift); std::strcpy(entries[i].str, s);
    };
    setName(0, "None", 1); setName(1, "ByteProperty", 1); setName(2, "Class", 1); setName(3, "/Script/CoreUObject", 1);
    setName(4, "Package", 1); setName(kPer, "Overflow", 1);
    for (int i = 0; i < 5; ++i) chunk0[i] = &entries[i];
    chunk1[0] = &entries[kPer];
    nameChunks[0] = uint64_t(chunk0); nameChunks[1] = uint64_t(chunk1);
    for (int i = 0; i < 16; ++i) gNames.chunks[i] = nameChunks[i] ? 0 : 0;
    gNames.chunks[0] = uint64_t(chunk0); gNames.chunks[1] = uint64_t(chunk1);

    const uint64_t vt = uint64_t(fakeModule) + 64;
    for (int i = 0; i < kPer + 8; ++i) { objs[i] = {}; objs[i].vt = vt; objs[i].internalIndex = i; }
    // slot 0: package, slot 1: class "Class" (self class), slots 2..: things of class Class
    objs[0].nameIdx = 4;
    objs[1].cls = uint64_t(&objs[1]); objs[1].nameIdx = 2; objs[1].outer = uint64_t(&objs[2]);
    objs[2].cls = uint64_t(&objs[1]); objs[2].nameIdx = 3;
    for (int i = 3; i < kPer + 8; ++i) { objs[i].cls = uint64_t(&objs[1]); objs[i].nameIdx = 4; objs[i].outer = uint64_t(&objs[2]); }
    for (int i = 0; i < kPer; ++i) items0[i].obj = uint64_t(&objs[i]);
    for (int i = 0; i < 8; ++i) items1[i].obj = uint64_t(&objs[kPer + i]);
    for (int i = 0; i < 8; ++i) items1[i].obj = uint64_t(&objs[kPer + i]);
    itemChunks[0] = uint64_t(items0); itemChunks[1] = uint64_t(items1);
    gObjs.objects = uint64_t(itemChunks); gObjs.max = 4 * kPer; gObjs.num = kPer + 8; gObjs.maxChunks = 4; gObjs.numChunks = 2;

    mem::Reader r; if (!r.open()) return 2;
    ue::MapIndex maps; if (!maps.load()) return 2;
    std::vector<ue::Range> data = {{uint64_t(&gNames), uint64_t(&gNames) + sizeof gNames},
                                   {uint64_t(&gObjs), uint64_t(&gObjs) + sizeof gObjs}};
    ue::OffsetFinder f(r, maps, uint64_t(fakeModule), uint64_t(fakeModule) + sizeof fakeModule, data);
    Config c;
    const std::string err = f.find(c);
    if (!err.empty()) { std::cerr << "FAIL: " << err << "\n"; return 1; }
    std::cout << ue::toConfigText(c, "fake", uint64_t(fakeModule), f.internalIndexOff());
    // expectations from the fake world
    bool ok = c.nPerChunk == kPer && c.nEntryStrOff == 0x10 && c.nIndexShift == 1 &&
              c.uClassOff == offsetof(Obj, cls) && c.uNameOff == offsetof(Obj, nameIdx) && c.uOuterOff == offsetof(Obj, outer) &&
              c.oItemSize == sizeof(Item) && c.oPerChunk == kPer && c.oNumOff == 0x14 &&
              c.objects == ObjectsLayout::Chunked && f.internalIndexOff() == offsetof(Obj, internalIndex);
    std::cout << (ok ? "EXPECTATIONS MATCH\n" : "EXPECTATIONS MISMATCH\n");
    // round trip: the found config must drive the full dumper
    c.outDir = "/tmp";
    ue::Dumper d(r, c, uint64_t(fakeModule));
    const std::string derr = d.run();
    std::cout << "full dump -> " << (derr.empty() ? "ok" : derr) << "\n";
    return ok && derr.empty() ? 0 : 1;
}
