#pragma once
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

// GOT/PLT import hooking: replaces the resolved address of an imported function in every loaded module
// (except this library). Nothing in the target's code is modified.
namespace gothook {

#if defined(__aarch64__)
constexpr uint32_t kJumpSlot = R_AARCH64_JUMP_SLOT, kGlobDat = R_AARCH64_GLOB_DAT, kAbs64 = R_AARCH64_ABS64;
#elif defined(__x86_64__)
constexpr uint32_t kJumpSlot = R_X86_64_JUMP_SLOT, kGlobDat = R_X86_64_GLOB_DAT, kAbs64 = R_X86_64_64;
#else
#error "unsupported architecture"
#endif

inline int protOf(uintptr_t addr) {
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        uint64_t s = 0, e = 0;
        char perms[8] = {};
        if (std::sscanf(line.c_str(), "%" SCNx64 "-%" SCNx64 " %7s", &s, &e, perms) != 3) continue;
        if (addr >= s && addr < e)
            return (perms[0] == 'r' ? PROT_READ : 0) | (perms[1] == 'w' ? PROT_WRITE : 0) | (perms[2] == 'x' ? PROT_EXEC : 0);
    }
    return -1;
}

struct Ctx {
    const char* symbol;
    void* replacement;
    uintptr_t self;
    int patched;
};

inline uintptr_t fixPtr(uintptr_t v, uintptr_t base) { return v < base ? base + v : v; }

inline void patchRela(Ctx& c, uintptr_t base, const Elf64_Rela* rela, size_t bytes, const Elf64_Sym* symtab, const char* strtab) {
    for (size_t i = 0; i < bytes / sizeof(Elf64_Rela); ++i) {
        const uint32_t type = ELF64_R_TYPE(rela[i].r_info), sym = ELF64_R_SYM(rela[i].r_info);
        if (!sym || (type != kJumpSlot && type != kGlobDat && type != kAbs64)) continue;
        if (std::strcmp(strtab + symtab[sym].st_name, c.symbol) != 0) continue;
        void** slot = reinterpret_cast<void**>(base + rela[i].r_offset);
        if (*slot == c.replacement) continue;
        const long page = ::sysconf(_SC_PAGESIZE);
        void* pageStart = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(slot) & ~static_cast<uintptr_t>(page - 1));
        const int old = protOf(reinterpret_cast<uintptr_t>(slot));
        if (old < 0 || ::mprotect(pageStart, static_cast<size_t>(page), PROT_READ | PROT_WRITE) != 0) continue;
        *slot = c.replacement;
        ::mprotect(pageStart, static_cast<size_t>(page), old);
        ++c.patched;
    }
}

// Returns how many import slots were redirected.
inline int patchAll(const char* symbol, void* replacement) {
    Dl_info self{};
    dladdr(reinterpret_cast<void*>(&patchAll), &self);
    Ctx ctx{symbol, replacement, reinterpret_cast<uintptr_t>(self.dli_fbase), 0};
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* data) -> int {
            Ctx& c = *static_cast<Ctx*>(data);
            const uintptr_t base = info->dlpi_addr;
            if (base == c.self) return 0;
            const Elf64_Dyn* dyn = nullptr;
            for (int i = 0; i < info->dlpi_phnum; ++i)
                if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) dyn = reinterpret_cast<const Elf64_Dyn*>(base + info->dlpi_phdr[i].p_vaddr);
            if (!dyn) return 0;
            uintptr_t symtab = 0, strtab = 0, jmprel = 0, rela = 0;
            size_t pltsz = 0, relasz = 0;
            for (; dyn->d_tag != DT_NULL; ++dyn) {
                switch (dyn->d_tag) {
                    case DT_SYMTAB: symtab = fixPtr(dyn->d_un.d_ptr, base); break;
                    case DT_STRTAB: strtab = fixPtr(dyn->d_un.d_ptr, base); break;
                    case DT_JMPREL: jmprel = fixPtr(dyn->d_un.d_ptr, base); break;
                    case DT_PLTRELSZ: pltsz = dyn->d_un.d_val; break;
                    case DT_RELA: rela = fixPtr(dyn->d_un.d_ptr, base); break;
                    case DT_RELASZ: relasz = dyn->d_un.d_val; break;
                    default: break;
                }
            }
            if (!symtab || !strtab) return 0;
            if (jmprel && pltsz) patchRela(c, base, reinterpret_cast<const Elf64_Rela*>(jmprel), pltsz, reinterpret_cast<const Elf64_Sym*>(symtab), reinterpret_cast<const char*>(strtab));
            if (rela && relasz) patchRela(c, base, reinterpret_cast<const Elf64_Rela*>(rela), relasz, reinterpret_cast<const Elf64_Sym*>(symtab), reinterpret_cast<const char*>(strtab));
            return 0;
        },
        &ctx);
    return ctx.patched;
}

}  // namespace gothook
