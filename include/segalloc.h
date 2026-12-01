/*
 * segalloc - a small thread-caching memory allocator with size classes and free lists.
 *
 * The sa_* functions behave like their libc counterparts. Build libsegalloc.so to use the
 * allocator as a drop-in malloc replacement through LD_PRELOAD.
 */
#ifndef SEGALLOC_H
#define SEGALLOC_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void *sa_malloc(size_t size);
void  sa_free(void *ptr);
void *sa_calloc(size_t count, size_t size);
void *sa_realloc(void *ptr, size_t size);
void *sa_aligned_alloc(size_t alignment, size_t size);
size_t sa_usable_size(const void *ptr);

/* Counters for tests and benchmarks. Values are a snapshot and may be slightly stale
 * while other threads are allocating. */
struct sa_stats {
    size_t spans_mapped;      /* small-object spans currently mapped from the OS */
    size_t spans_abandoned;   /* spans left behind by exited threads, not yet adopted */
    size_t spans_adopted;     /* total number of abandoned spans taken over by another thread */
    size_t large_mapped;      /* large allocations currently mapped */
    size_t bytes_mapped;      /* all memory currently mapped by the allocator */
};
void sa_get_stats(struct sa_stats *out);

/* Constants, exposed so tests can check the size-class table. */
#define SA_SPAN_SIZE   ((size_t)256 * 1024)
#define SA_MAX_SMALL   ((size_t)32768)
#define SA_NUM_CLASSES 40
size_t sa_class_size(unsigned class_index);
unsigned sa_size_class(size_t size);

#ifdef __cplusplus
}
#endif

#endif
