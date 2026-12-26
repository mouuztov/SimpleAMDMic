#ifndef SMIC_MACHO_HPP
#define SMIC_MACHO_HPP
#include <stdint.h>
#include <stddef.h>
#include <mach-o/loader.h>

namespace smic {
struct Buffer {
    uint8_t *data {};
    size_t size {};
    void clear();
};

struct BranchStubs {
    static constexpr size_t EntrySize = 16;
    static constexpr size_t PageSize = 4096;
    uintptr_t targets[PageSize / EntrySize] {};
    size_t offset {};
    size_t count {};
    uintptr_t resolve(uintptr_t base, uintptr_t target);
    bool emit(void *image, size_t size, uintptr_t address) const;
};

using Reader = bool (*)(uint64_t address, void *destination, size_t size, void *context);
bool snapshot(const mach_header_64 *header, Reader reader, void *context, Buffer &result);
bool interfaceFor(const Buffer &symbols, Buffer &result);
bool validateFile(const void *data, size_t size);
bool preparePrelink(void *image, size_t size, uint64_t slide);
const mach_header_64 *findEntry(const mach_header_64 *collection, const char *identifier);
}
#endif
