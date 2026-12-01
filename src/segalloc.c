/*
 * segalloc - size classes, per-thread heaps and free lists.
 *
 * Memory layout
 * -------------
 * Small objects (<= 32 KiB) live in spans: 256 KiB regions mapped from the OS and aligned
 * to 256 KiB. Each span serves a single size class. A 128-byte header sits at the start
 * of the span, followed by the blocks:
 *
 *     span base (256 KiB aligned)
 *     +----------------+---------+---------+---------+-----+--------------------+
 *     | header (128 B) | block 0 | block 1 | block 2 | ... | not yet carved ... |
 *     +----------------+---------+---------+---------+-----+--------------------+
 *
 * Because spans are aligned, free() finds the header of any block by masking the low
 * 18 bits of the pointer. Blocks therefore need no per-object header, and free() needs
 * no size argument and no search.
 *
 * Blocks are carved lazily with a bump pointer, so untouched parts of a span never
 * become resident. Freed blocks go onto an intrusive singly linked free list (the
 * "next" pointer is stored in the freed block itself).
 *
 * Threads
 * -------
 * Every thread has its own heap with, per size class, a current span, a list of spans
 * that have free blocks and a list of full spans. The owner thread allocates and frees
 * without locks or atomic read-modify-write operations.
 *
 * A block freed by a thread that does not own its span is pushed onto that span's
 * lock-free remote free list (a Treiber stack: many producers push, the owner takes the
 * whole list at once with an atomic exchange, so there is no ABA problem). A per-class
 * hint counter on the owning heap tells the owner that a full span may have regained
 * space.
 *
 * When a thread exits, its spans that still hold live blocks are "abandoned" to a global
 * list. Another thread that needs a span of the same class adopts them, which makes
 * blocks that were freed after the owner exited reusable again.
 *
 * Large objects (> 32 KiB) get their own aligned mapping with the same header, so free()
 * handles them with the same pointer mask.
 */
#define _GNU_SOURCE
#include "segalloc.h"

#include <errno.h>
#include <pthread.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define SPAN_SIZE       SA_SPAN_SIZE
#define SPAN_MASK       (~(uintptr_t)(SPAN_SIZE - 1))
#define HEADER_SIZE     ((size_t)128)
#define MAX_SMALL       SA_MAX_SMALL
#define NUM_CLASSES     SA_NUM_CLASSES
#define SPAN_MAGIC      0x5e6a110cu
#define LARGE_CLASS     0xffffu
#define EMPTY_CACHE_MAX 4
#define ADOPT_MAX       8

#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)

enum span_list { LIST_NONE, LIST_CURRENT, LIST_AVAIL, LIST_FULL };

struct heap;

typedef struct span {
    /* Written only by the owning thread (or while the span is unreachable). */
    uint32_t magic;
    uint16_t class_idx;
    uint8_t  list;
    uint8_t  reserved;
    uint32_t block_size;
    uint32_t used;            /* blocks handed out minus blocks returned to free_list */
    union {
        struct {                  /* small-object spans */
            void *free_list;
            char *bump;           /* next block never handed out yet */
            char *end;            /* end of the last whole block */
        };
        size_t map_size;          /* large allocations: size of the mapping */
    };
    struct span *next, *prev;
    _Atomic(struct heap *) owner;

    /* Written by other threads; kept on its own cache line to avoid false sharing. */
    alignas(64) _Atomic(void *) remote_free;
} span_t;

_Static_assert(sizeof(span_t) <= HEADER_SIZE, "span header must fit in HEADER_SIZE");

typedef struct {
    span_t *current;
    span_t *avail;            /* spans with free blocks (doubly linked) */
    span_t *full;             /* spans without free blocks (doubly linked) */
} class_lists_t;

typedef struct heap {
    class_lists_t cls[NUM_CLASSES];
    span_t *empty;            /* small cache of completely free spans */
    unsigned empty_count;
    struct heap *next_free;   /* heap pool link */
    alignas(64) atomic_uint remote_hint[NUM_CLASSES];
} heap_t;

/* ---------------------------------------------------------------- globals */

static const uint32_t class_sizes[NUM_CLASSES] = {
    16, 32, 48, 64, 80, 96, 112, 128,
    160, 192, 224, 256, 320, 384, 448, 512,
    640, 768, 896, 1024, 1280, 1536, 1792, 2048,
    2560, 3072, 3584, 4096, 5120, 6144, 7168, 8192,
    10240, 12288, 14336, 16384, 20480, 24576, 28672, 32768,
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;   /* abandoned lists + heap pool */
static span_t *g_abandoned[NUM_CLASSES];
static heap_t *g_heap_pool;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_key;

static __thread heap_t *t_heap __attribute__((tls_model("initial-exec")));

static atomic_size_t st_spans_mapped, st_spans_abandoned, st_spans_adopted;
static atomic_size_t st_large_mapped, st_bytes_mapped;

/* ---------------------------------------------------------------- helpers */

size_t sa_class_size(unsigned idx) { return idx < NUM_CLASSES ? class_sizes[idx] : 0; }

/* 16-byte steps up to 128, then four classes per power of two (at most 25% waste). */
static inline unsigned size_class(size_t n)
{
    if (n <= 128)
        return n == 0 ? 0 : (unsigned)((n + 15) >> 4) - 1;
    size_t m = n - 1;
    unsigned b = 63u - (unsigned)__builtin_clzll(m);      /* 2^b <= m < 2^(b+1) */
    return 8u + (b - 7u) * 4u + (unsigned)(m >> (b - 2u)) - 4u;
}

unsigned sa_size_class(size_t n) { return size_class(n); }

static void die(const char *msg)
{
    /* No stdio: printing could call malloc while the allocator is broken. */
    ssize_t r = write(2, msg, strlen(msg));
    (void)r;
    abort();
}

static void *os_map_aligned(size_t size)
{
    size_t total = size + SPAN_SIZE;
    char *raw = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED)
        return NULL;
    char *aligned = (char *)(((uintptr_t)raw + SPAN_SIZE - 1) & SPAN_MASK);
    size_t head = (size_t)(aligned - raw);
    size_t tail = total - head - size;
    if (head)
        munmap(raw, head);
    if (tail)
        munmap(aligned + size, tail);
    atomic_fetch_add_explicit(&st_bytes_mapped, size, memory_order_relaxed);
    return aligned;
}

static void os_unmap(void *p, size_t size)
{
    munmap(p, size);
    atomic_fetch_sub_explicit(&st_bytes_mapped, size, memory_order_relaxed);
}

static inline span_t *span_of(const void *p)
{
    return (span_t *)((uintptr_t)p & SPAN_MASK);
}

static inline void list_push(span_t **head, span_t *s)
{
    s->prev = NULL;
    s->next = *head;
    if (*head)
        (*head)->prev = s;
    *head = s;
}

static inline void list_remove(span_t **head, span_t *s)
{
    if (s->prev)
        s->prev->next = s->next;
    else
        *head = s->next;
    if (s->next)
        s->next->prev = s->prev;
    s->next = s->prev = NULL;
}

static void span_init(span_t *s, unsigned c, heap_t *owner)
{
    s->magic = SPAN_MAGIC;
    s->class_idx = (uint16_t)c;
    s->list = LIST_NONE;
    s->block_size = class_sizes[c];
    s->used = 0;
    s->free_list = NULL;
    s->bump = (char *)s + HEADER_SIZE;
    size_t capacity = (SPAN_SIZE - HEADER_SIZE) / class_sizes[c];
    s->end = s->bump + capacity * class_sizes[c];
    s->next = s->prev = NULL;
    atomic_store_explicit(&s->remote_free, NULL, memory_order_relaxed);
    atomic_store_explicit(&s->owner, owner, memory_order_release);
}

static inline int span_has_space(const span_t *s)
{
    return s->free_list != NULL || s->bump < s->end;
}

static inline void *span_pop(span_t *s)
{
    void *p = s->free_list;
    if (likely(p != NULL)) {
        s->free_list = *(void **)p;
        s->used++;
        return p;
    }
    if (likely(s->bump < s->end)) {
        p = s->bump;
        s->bump += s->block_size;
        s->used++;
        return p;
    }
    return NULL;
}

/* Move blocks freed by other threads onto the local free list. Returns how many. */
static unsigned collect_remote(span_t *s)
{
    if (atomic_load_explicit(&s->remote_free, memory_order_relaxed) == NULL)
        return 0;
    void *list = atomic_exchange(&s->remote_free, NULL);
    if (list == NULL)
        return 0;
    unsigned n = 1;
    void *tail = list;
    while (*(void **)tail != NULL) {
        tail = *(void **)tail;
        n++;
    }
    *(void **)tail = s->free_list;
    s->free_list = list;
    s->used -= n;
    return n;
}

static void release_empty(heap_t *h, span_t *s)
{
    s->list = LIST_NONE;
    if (h->empty_count < EMPTY_CACHE_MAX) {
        s->next = h->empty;
        h->empty = s;
        h->empty_count++;
    } else {
        s->magic = 0;
        atomic_fetch_sub_explicit(&st_spans_mapped, 1, memory_order_relaxed);
        os_unmap(s, SPAN_SIZE);
    }
}

/* ---------------------------------------------------------------- thread heaps */

static void heap_abandon(void *arg);

static void atfork_prepare(void) { pthread_mutex_lock(&g_lock); }
static void atfork_release(void) { pthread_mutex_unlock(&g_lock); }

static void init_once(void)
{
    if (pthread_key_create(&g_key, heap_abandon) != 0)
        die("segalloc: pthread_key_create failed\n");
    pthread_atfork(atfork_prepare, atfork_release, atfork_release);
}

static heap_t *heap_init_thread(void)
{
    pthread_once(&g_once, init_once);
    pthread_mutex_lock(&g_lock);
    heap_t *h = g_heap_pool;
    if (h)
        g_heap_pool = h->next_free;
    pthread_mutex_unlock(&g_lock);
    if (h == NULL) {
        size_t size = (sizeof(heap_t) + 4095) & ~(size_t)4095;
        h = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (h == MAP_FAILED)
            return NULL;
        atomic_fetch_add_explicit(&st_bytes_mapped, size, memory_order_relaxed);
    } else {
        memset(h->cls, 0, sizeof(h->cls));
        h->empty = NULL;
        h->empty_count = 0;
        h->next_free = NULL;
        for (unsigned c = 0; c < NUM_CLASSES; c++)
            atomic_store_explicit(&h->remote_hint[c], 0, memory_order_relaxed);
    }
    t_heap = h;
    pthread_setspecific(g_key, h);
    return h;
}

/* Called by pthread when a thread with a heap exits. */
static void heap_abandon(void *arg)
{
    heap_t *h = arg;
    t_heap = NULL;
    for (unsigned c = 0; c < NUM_CLASSES; c++) {
        class_lists_t *cl = &h->cls[c];
        span_t *lists[3] = { cl->current, cl->avail, cl->full };
        if (lists[0])
            lists[0]->next = NULL;
        span_t *orphans = NULL;
        size_t n_orphans = 0;
        for (int i = 0; i < 3; i++) {
            span_t *s = lists[i];
            while (s) {
                span_t *next = s->next;
                atomic_store(&s->owner, NULL);
                collect_remote(s);
                if (s->used == 0) {
                    s->magic = 0;
                    atomic_fetch_sub_explicit(&st_spans_mapped, 1, memory_order_relaxed);
                    os_unmap(s, SPAN_SIZE);
                } else {
                    s->list = LIST_NONE;
                    s->prev = NULL;
                    s->next = orphans;
                    orphans = s;
                    n_orphans++;
                }
                s = next;
            }
        }
        if (orphans) {
            span_t *tail = orphans;
            while (tail->next)
                tail = tail->next;
            pthread_mutex_lock(&g_lock);
            tail->next = g_abandoned[c];
            __atomic_store_n(&g_abandoned[c], orphans, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_lock);
            atomic_fetch_add_explicit(&st_spans_abandoned, n_orphans, memory_order_relaxed);
        }
    }
    while (h->empty) {
        span_t *s = h->empty;
        h->empty = s->next;
        s->magic = 0;
        atomic_fetch_sub_explicit(&st_spans_mapped, 1, memory_order_relaxed);
        os_unmap(s, SPAN_SIZE);
    }
    pthread_mutex_lock(&g_lock);
    h->next_free = g_heap_pool;
    g_heap_pool = h;
    pthread_mutex_unlock(&g_lock);
}

/* ---------------------------------------------------------------- allocation */

static span_t *find_span(heap_t *h, unsigned c)
{
    class_lists_t *cl = &h->cls[c];

    /* 1. A span of ours that already has free blocks. */
    if (cl->avail) {
        span_t *s = cl->avail;
        list_remove(&cl->avail, s);
        return s;
    }

    /* 2. Full spans that other threads have freed blocks into. */
    if (atomic_load_explicit(&h->remote_hint[c], memory_order_relaxed) != 0) {
        atomic_exchange(&h->remote_hint[c], 0);
        span_t *s = cl->full;
        while (s) {
            span_t *next = s->next;
            if (collect_remote(s)) {
                list_remove(&cl->full, s);
                if (s->used == 0) {
                    release_empty(h, s);
                } else {
                    s->list = LIST_AVAIL;
                    list_push(&cl->avail, s);
                }
            }
            s = next;
        }
        if (cl->avail) {
            s = cl->avail;
            list_remove(&cl->avail, s);
            return s;
        }
    }

    /* 3. Spans abandoned by threads that have exited. */
    for (int i = 0; i < ADOPT_MAX; i++) {
        if (__atomic_load_n(&g_abandoned[c], __ATOMIC_RELAXED) == NULL)
            break;
        pthread_mutex_lock(&g_lock);
        span_t *s = g_abandoned[c];
        if (s)
            __atomic_store_n(&g_abandoned[c], s->next, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&g_lock);
        if (s == NULL)
            break;
        atomic_fetch_sub_explicit(&st_spans_abandoned, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&st_spans_adopted, 1, memory_order_relaxed);
        s->next = s->prev = NULL;
        atomic_store(&s->owner, h);
        collect_remote(s);
        if (s->used == 0) {
            release_empty(h, s);
            continue;
        }
        if (span_has_space(s))
            return s;
        s->list = LIST_FULL;
        list_push(&cl->full, s);
    }

    /* 4. A cached empty span, re-initialised for this class. */
    if (h->empty) {
        span_t *s = h->empty;
        h->empty = s->next;
        h->empty_count--;
        span_init(s, c, h);
        return s;
    }

    /* 5. A fresh span from the OS. */
    span_t *s = os_map_aligned(SPAN_SIZE);
    if (s == NULL)
        return NULL;
    atomic_fetch_add_explicit(&st_spans_mapped, 1, memory_order_relaxed);
    span_init(s, c, h);
    return s;
}

static void *alloc_slow(heap_t *h, unsigned c)
{
    class_lists_t *cl = &h->cls[c];
    span_t *s = cl->current;
    if (s) {
        if (collect_remote(s)) {
            void *p = span_pop(s);
            if (p)
                return p;
        }
        s->list = LIST_FULL;
        list_push(&cl->full, s);
        cl->current = NULL;
    }
    s = find_span(h, c);
    if (s == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    s->list = LIST_CURRENT;
    s->next = s->prev = NULL;
    cl->current = s;
    return span_pop(s);
}

static inline void *alloc_class(unsigned c)
{
    heap_t *h = t_heap;
    if (unlikely(h == NULL)) {
        h = heap_init_thread();
        if (h == NULL) {
            errno = ENOMEM;
            return NULL;
        }
    }
    span_t *s = h->cls[c].current;
    if (likely(s != NULL)) {
        void *p = span_pop(s);
        if (likely(p != NULL))
            return p;
    }
    return alloc_slow(h, c);
}

static void *large_alloc(size_t size, size_t alignment)
{
    size_t offset = alignment > HEADER_SIZE ? alignment : HEADER_SIZE;
    if (offset >= SPAN_SIZE || size > SIZE_MAX - offset - 4096) {
        errno = ENOMEM;
        return NULL;
    }
    size_t map_size = (offset + size + 4095) & ~(size_t)4095;
    span_t *s = os_map_aligned(map_size);
    if (s == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    s->magic = SPAN_MAGIC;
    s->class_idx = LARGE_CLASS;
    s->map_size = map_size;
    atomic_store_explicit(&s->owner, NULL, memory_order_relaxed);
    atomic_fetch_add_explicit(&st_large_mapped, 1, memory_order_relaxed);
    return (char *)s + offset;
}

void *sa_malloc(size_t size)
{
    if (likely(size <= MAX_SMALL))
        return alloc_class(size_class(size));
    return large_alloc(size, 0);
}

/* ---------------------------------------------------------------- free */

static void free_local_slow(heap_t *h, span_t *s)
{
    class_lists_t *cl = &h->cls[s->class_idx];
    if (s->list == LIST_FULL) {
        list_remove(&cl->full, s);
        if (s->used == 0) {
            release_empty(h, s);
        } else {
            s->list = LIST_AVAIL;
            list_push(&cl->avail, s);
        }
    } else if (s->list == LIST_AVAIL && s->used == 0) {
        list_remove(&cl->avail, s);
        release_empty(h, s);
    }
}

static void free_remote(span_t *s, void *p)
{
    /* Read everything we need from the header first: once the block is on the remote
     * list, the owner may reclaim the span and unmap it at any moment. */
    heap_t *owner = atomic_load_explicit(&s->owner, memory_order_acquire);
    unsigned c = s->class_idx;
    void *head = atomic_load_explicit(&s->remote_free, memory_order_relaxed);
    do {
        *(void **)p = head;
    } while (!atomic_compare_exchange_weak(&s->remote_free, &head, p));
    if (owner)
        atomic_fetch_add(&owner->remote_hint[c], 1);
}

void sa_free(void *p)
{
    if (p == NULL)
        return;
    span_t *s = span_of(p);
    if (unlikely(s->magic != SPAN_MAGIC))
        die("segalloc: free() of a pointer that was not allocated by segalloc\n");
    if (unlikely(s->class_idx == LARGE_CLASS)) {
        atomic_fetch_sub_explicit(&st_large_mapped, 1, memory_order_relaxed);
        s->magic = 0;
        os_unmap(s, s->map_size);
        return;
    }
    heap_t *h = t_heap;
    if (likely(h != NULL && atomic_load_explicit(&s->owner, memory_order_relaxed) == h)) {
        *(void **)p = s->free_list;
        s->free_list = p;
        s->used--;
        if (unlikely(s->list != LIST_CURRENT))
            free_local_slow(h, s);
        return;
    }
    free_remote(s, p);
}

/* ---------------------------------------------------------------- the rest of the API */

size_t sa_usable_size(const void *p)
{
    if (p == NULL)
        return 0;
    span_t *s = span_of(p);
    if (s->class_idx == LARGE_CLASS)
        return s->map_size - (size_t)((const char *)p - (const char *)s);
    return s->block_size;
}

void *sa_calloc(size_t count, size_t size)
{
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) {
        errno = ENOMEM;
        return NULL;
    }
    void *p = sa_malloc(total);
    if (p && total <= MAX_SMALL)
        memset(p, 0, total);   /* large mappings come zeroed from the OS */
    return p;
}

void *sa_realloc(void *p, size_t size)
{
    if (p == NULL)
        return sa_malloc(size);
    if (size == 0) {
        sa_free(p);
        return NULL;
    }
    size_t old = sa_usable_size(p);
    if (size <= old && size >= old / 2)
        return p;
    void *q = sa_malloc(size);
    if (q == NULL)
        return NULL;
    memcpy(q, p, old < size ? old : size);
    sa_free(p);
    return q;
}

void *sa_aligned_alloc(size_t alignment, size_t size)
{
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        errno = EINVAL;
        return NULL;
    }
    if (alignment <= 16)
        return sa_malloc(size);
    /* Blocks sit at span + 128 + k * block_size, so a class whose size is a multiple of
     * the alignment gives aligned blocks for any alignment up to 128. */
    if (alignment <= HEADER_SIZE && size <= MAX_SMALL) {
        for (unsigned c = size_class(size); c < NUM_CLASSES; c++)
            if (class_sizes[c] % alignment == 0)
                return alloc_class(c);
    }
    return large_alloc(size, alignment);
}

void sa_get_stats(struct sa_stats *out)
{
    out->spans_mapped = atomic_load(&st_spans_mapped);
    out->spans_abandoned = atomic_load(&st_spans_abandoned);
    out->spans_adopted = atomic_load(&st_spans_adopted);
    out->large_mapped = atomic_load(&st_large_mapped);
    out->bytes_mapped = atomic_load(&st_bytes_mapped);
}
