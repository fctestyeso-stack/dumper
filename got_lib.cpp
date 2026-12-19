#include <unistd.h>
extern "C" int callit() { return static_cast<int>(getpid()); }
