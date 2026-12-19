// Host-only check of the dump logic against a fake in-memory chunked-names + chunked-objects layout.
// The layout numbers below belong to this fake test world only, not to any game.
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include "../src/dumper.hpp"

struct Entry { int32_t index; int32_t pad; uint64_t hashNext; char str[32]; };  // str at +0x10
int main() {
    const char* names[] = {"None", "Package", "Class", "Thing"};
    static Entry entries[4];
    static Entry* chunk[16];
    static uint64_t chunkTable[4];
    for (int i = 0; i < 4; ++i) {
        entries[i] = {};
        entries[i].index = i << 1;
        std::strcpy(entries[i].str, names[i]);
        chunk[i] = &entries[i];
    }
    chunkTable[0] = reinterpret_cast<uint64_t>(chunk);

    // fake UObjects: class at +8, name at +0x10, outer at +0x20
    struct Obj { uint64_t vt; uint64_t cls; int32_t nameIdx, nameNum; uint64_t pad; uint64_t outer; };
    static Obj pkg{}, cls{}, thing{};
    pkg.cls = reinterpret_cast<uint64_t>(&cls);  pkg.nameIdx = 1;
    cls.cls = reinterpret_cast<uint64_t>(&cls);  cls.nameIdx = 2;
    thing.cls = reinterpret_cast<uint64_t>(&cls); thing.nameIdx = 3; thing.nameNum = 3; thing.outer = reinterpret_cast<uint64_t>(&pkg);

    struct Item { uint64_t obj; uint64_t pad; };
    static Item items0[4] = {{0, 0}, {reinterpret_cast<uint64_t>(&pkg), 0}, {reinterpret_cast<uint64_t>(&cls), 0}, {reinterpret_cast<uint64_t>(&thing), 0}};
    static uint64_t itemChunks[1] = {reinterpret_cast<uint64_t>(items0)};
    static struct { uint64_t items; uint64_t pre; int32_t max; int32_t num; } objArr{reinterpret_cast<uint64_t>(itemChunks), 0, 4, 4};

    Config c;
    c.names = NamesLayout::Chunked; c.objects = ObjectsLayout::Chunked;
    c.nChunksOff = 0; c.nPerChunk = 4; c.nEntryIndexOff = 0; c.nEntryStrOff = 0x10; c.nIndexShift = 1;
    c.uClassOff = offsetof(Obj, cls); c.uNameOff = offsetof(Obj, nameIdx); c.uOuterOff = offsetof(Obj, outer);
    c.oObjObjectsOff = 0; c.oItemsPtrOff = 0; c.oNumOff = 20; c.oItemSize = sizeof(Item); c.oItemObjectOff = 0; c.oPerChunk = 4;
    c.outDir = "/tmp";
    c.gnamesRva = reinterpret_cast<uint64_t>(chunkTable);
    c.gobjectsRva = reinterpret_cast<uint64_t>(&objArr);

    mem::Reader r; if (!r.open()) return 2;
    ue::Dumper d(r, c, 0);
    const std::string err = d.run();
    if (!err.empty()) { std::cerr << "FAIL: " << err << "\n"; return 1; }
    std::ifstream in("/tmp/ObjectsDump.txt"); std::string l; while (std::getline(in, l)) std::cout << l << "\n";

    // negative test: wrong index shift must fail the None self-test, not dump garbage
    c.nIndexShift = 0;
    ue::Dumper d2(r, c, 0);
    std::cout << "wrong-config run -> " << d2.run() << "\n";
    return 0;
}

