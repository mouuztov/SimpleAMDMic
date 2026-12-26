#include "SMicAlloc.h"
#include <IOKit/IOLib.h>

extern "C" void *smic_alloc(size_t size) {
    if (!size || size > 64U * 1024U * 1024U) return nullptr;
    auto p = IOMalloc(size);
    if (p) bzero(p, size);
    return p;
}

extern "C" void smic_free(void *p, size_t size) {
    if (p) IOFree(p, size);
}

extern "C" void smic_weak_reference(void) {
    panic("SimpleAMDMic: unresolved weak symbol was called");
}
