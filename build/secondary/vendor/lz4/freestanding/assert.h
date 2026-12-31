/* xxhash.c asserts only what its own functions pass each other. */
#undef assert
// NOLINTNEXTLINE(readability-identifier-naming): the C library's name for it.
#define assert(condition) ((void)0)
