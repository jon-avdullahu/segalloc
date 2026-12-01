/*
 * Exports the standard allocation functions so libsegalloc.so can replace the system
 * allocator with LD_PRELOAD:
 *
 *     LD_PRELOAD=./build/libsegalloc.so python3 script.py
 */
#define _GNU_SOURCE
#include "segalloc.h"

#include <errno.h>
#include <stdint.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))

EXPORT void *malloc(size_t size) { return sa_malloc(size); }
EXPORT void free(void *ptr) { sa_free(ptr); }
EXPORT void cfree(void *ptr) { sa_free(ptr); }
EXPORT void *calloc(size_t count, size_t size) { return sa_calloc(count, size); }
EXPORT void *realloc(void *ptr, size_t size) { return sa_realloc(ptr, size); }
EXPORT size_t malloc_usable_size(void *ptr) { return sa_usable_size(ptr); }
EXPORT void *aligned_alloc(size_t alignment, size_t size) { return sa_aligned_alloc(alignment, size); }
EXPORT void *memalign(size_t alignment, size_t size) { return sa_aligned_alloc(alignment, size); }

EXPORT void *reallocarray(void *ptr, size_t count, size_t size)
{
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) {
        errno = ENOMEM;
        return NULL;
    }
    return sa_realloc(ptr, total);
}

EXPORT int posix_memalign(void **out, size_t alignment, size_t size)
{
    if (alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0)
        return EINVAL;
    int saved = errno;
    void *p = sa_aligned_alloc(alignment, size);
    if (p == NULL) {
        int err = errno;
        errno = saved;
        return err ? err : ENOMEM;
    }
    *out = p;
    return 0;
}

EXPORT void *valloc(size_t size) { return sa_aligned_alloc((size_t)sysconf(_SC_PAGESIZE), size); }

EXPORT void *pvalloc(size_t size)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    return sa_aligned_alloc(page, (size + page - 1) & ~(page - 1));
}
