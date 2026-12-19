#include <dlfcn.h>
#include <iostream>
#include "../src/got_hook.hpp"
static pid_t fake_getpid() { return 4242; }
int main() {
    void* h = dlopen("/tmp/libgot_lib.so", RTLD_NOW);
    if (!h) { std::cerr << dlerror() << "\n"; return 2; }
    auto callit = reinterpret_cast<int (*)()>(dlsym(h, "callit"));
    const int before = callit();
    const int n = gothook::patchAll("getpid", reinterpret_cast<void*>(&fake_getpid));
    const int after = callit();
    std::cout << "patched=" << n << " before=" << before << " after=" << after << "\n";
    return (n >= 1 && after == 4242 && before != 4242) ? 0 : 1;
}
