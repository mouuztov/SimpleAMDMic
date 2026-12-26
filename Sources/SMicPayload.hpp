#ifndef SMIC_PAYLOAD_HPP
#define SMIC_PAYLOAD_HPP
#include <stddef.h>
#include <stdint.h>

namespace smic {
extern const char moduleIdentifier[];
extern const char * const modulePlist;
extern const uint8_t * const moduleExecutable;
extern const size_t moduleExecutableSize;
extern const char * const moduleLibraries[];
extern const size_t moduleLibraryCount;
}
#endif
