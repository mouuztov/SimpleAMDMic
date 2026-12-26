#ifndef SMIC_ALLOC_H
#define SMIC_ALLOC_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void *smic_alloc(size_t size);
void smic_free(void *ptr, size_t size);
void smic_weak_reference(void);
#ifdef __cplusplus
}
#endif
#endif
