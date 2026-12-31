/* The heap as xxhash.c sees it where there is none.
 *
 * Only XXH32_createState() asks for memory. It answers NULL then, which is how it says that there
 * is none; a state of the caller's own needs no heap. */
#ifndef VENDOR_LZ4_FREESTANDING_STDLIB_H
#define VENDOR_LZ4_FREESTANDING_STDLIB_H

#include <stddef.h>

static inline void *malloc(size_t size) {
    (void)size;
    return NULL;
}

static inline void free(void *memory) {
    (void)memory;
}

#endif /* VENDOR_LZ4_FREESTANDING_STDLIB_H */
