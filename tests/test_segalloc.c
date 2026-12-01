/*
 * Tests for segalloc. Plain C with a tiny harness so they also run under
 * -fsanitize=undefined and -fsanitize=thread.
 */
#define _GNU_SOURCE
#include "segalloc.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        checks++;                                                                     \
        if (!(cond)) {                                                                \
            failures++;                                                               \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                             \
    } while (0)

/* xorshift64*: deterministic random numbers that do not touch the allocator. */
static uint64_t rng_next(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static size_t random_size(uint64_t *rng)
{
    /* Mostly small objects, like real programs, with a tail up to 32 KiB. */
    uint64_t r = rng_next(rng);
    switch (r % 10) {
    case 0: return 1 + (r >> 8) % SA_MAX_SMALL;
    case 1: case 2: return 1 + (r >> 8) % 2048;
    default: return 1 + (r >> 8) % 256;
    }
}

/* Fill a block with a pattern derived from a tag, so overlap or corruption shows up. */
static void fill(unsigned char *p, size_t n, uint32_t tag)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (unsigned char)(tag * 31u + i);
}

static int verify(const unsigned char *p, size_t n, uint32_t tag)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != (unsigned char)(tag * 31u + i))
            return 0;
    return 1;
}

/* ------------------------------------------------------------------ single thread */

static void test_size_classes(void)
{
    for (unsigned c = 0; c < SA_NUM_CLASSES; c++) {
        CHECK(sa_class_size(c) % 16 == 0);
        if (c > 0)
            CHECK(sa_class_size(c) > sa_class_size(c - 1));
    }
    CHECK(sa_class_size(SA_NUM_CLASSES - 1) == SA_MAX_SMALL);
    int ok = 1;
    for (size_t n = 1; n <= SA_MAX_SMALL; n++) {
        unsigned c = sa_size_class(n);
        /* The class must fit the request, and the next smaller class must not. */
        if (c >= SA_NUM_CLASSES || sa_class_size(c) < n || (c > 0 && sa_class_size(c - 1) >= n)) {
            ok = 0;
            fprintf(stderr, "  size %zu -> class %u\n", n, c);
            break;
        }
        /* Waste is at most 25% above 128 bytes. */
        if (n > 128 && sa_class_size(c) > n + n / 4 + 16) {
            ok = 0;
            fprintf(stderr, "  size %zu wastes too much (class size %zu)\n", n, sa_class_size(c));
            break;
        }
    }
    CHECK(ok);
}

static void test_basic(void)
{
    sa_free(NULL);
    void *z = sa_malloc(0);
    CHECK(z != NULL);
    sa_free(z);

    for (size_t n = 1; n <= 4096; n = n * 2 + 1) {
        unsigned char *p = sa_malloc(n);
        CHECK(p != NULL);
        CHECK(((uintptr_t)p & 15) == 0);
        CHECK(sa_usable_size(p) >= n);
        fill(p, sa_usable_size(p), 7);
        CHECK(verify(p, sa_usable_size(p), 7));
        sa_free(p);
    }

    /* A freed block is reused by the next allocation of the same class (LIFO). */
    void *a = sa_malloc(40);
    sa_free(a);
    void *b = sa_malloc(48);
    CHECK(a == b);
    sa_free(b);
}

static void test_many_no_overlap(void)
{
    enum { N = 200000 };
    unsigned char **ptrs = calloc(N, sizeof *ptrs);
    size_t *sizes = calloc(N, sizeof *sizes);
    uint64_t rng = 42;
    for (uint32_t i = 0; i < N; i++) {
        sizes[i] = random_size(&rng);
        ptrs[i] = sa_malloc(sizes[i]);
        if (!ptrs[i])
            break;
        fill(ptrs[i], sizes[i], i);
    }
    int ok = 1;
    for (uint32_t i = 0; i < N; i++)
        if (!ptrs[i] || !verify(ptrs[i], sizes[i], i))
            ok = 0;
    CHECK(ok);

    /* Free a random half, allocate new blocks into the holes, check nothing moved. */
    for (uint32_t i = 0; i < N; i++) {
        if (rng_next(&rng) & 1) {
            sa_free(ptrs[i]);
            sizes[i] = random_size(&rng);
            ptrs[i] = sa_malloc(sizes[i]);
            fill(ptrs[i], sizes[i], i ^ 0x5555u);
        }
    }
    ok = 1;
    for (uint32_t i = 0; i < N; i++) {
        int fresh = !verify(ptrs[i], sizes[i], i);
        if (fresh && !verify(ptrs[i], sizes[i], i ^ 0x5555u))
            ok = 0;
    }
    CHECK(ok);
    for (uint32_t i = 0; i < N; i++)
        sa_free(ptrs[i]);
    free(ptrs);
    free(sizes);
}

static void test_realloc(void)
{
    unsigned char *p = sa_malloc(10);
    fill(p, 10, 3);
    size_t sizes[] = { 20, 200, 5000, 40000, 3000000, 64, 5 };
    size_t keep = 10;
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        p = sa_realloc(p, sizes[i]);
        CHECK(p != NULL);
        size_t check = keep < sizes[i] ? keep : sizes[i];
        CHECK(verify(p, check, 3));
        fill(p, sizes[i], 3);
        keep = sizes[i];
    }
    CHECK(sa_realloc(p, 0) == NULL);
    p = sa_realloc(NULL, 100);
    CHECK(p != NULL);
    sa_free(p);
}

static void test_calloc(void)
{
    for (size_t n = 8; n <= 40000; n *= 3) {
        unsigned char *dirty = sa_malloc(n);
        memset(dirty, 0xAA, n);
        sa_free(dirty);
        unsigned char *p = sa_calloc(1, n);
        int zero = 1;
        for (size_t i = 0; i < n; i++)
            if (p[i])
                zero = 0;
        CHECK(zero);
        sa_free(p);
    }
    errno = 0;
    CHECK(sa_calloc(SIZE_MAX / 2, 3) == NULL);
    CHECK(errno == ENOMEM);
}

static void test_large(void)
{
    struct sa_stats before, after;
    sa_get_stats(&before);
    size_t sizes[] = { SA_MAX_SMALL + 1, 100000, 1 << 20, 64u << 20 };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        unsigned char *p = sa_malloc(sizes[i]);
        CHECK(p != NULL);
        CHECK(sa_usable_size(p) >= sizes[i]);
        p[0] = 1;
        p[sizes[i] - 1] = 2;
        CHECK(p[0] == 1 && p[sizes[i] - 1] == 2);
        sa_free(p);
    }
    sa_get_stats(&after);
    CHECK(after.large_mapped == before.large_mapped);
}

static void test_aligned(void)
{
    size_t aligns[] = { 1, 2, 8, 16, 32, 64, 128, 256, 4096, 65536 };
    size_t sizes[] = { 1, 24, 100, 1000, 30000, 100000 };
    int ok = 1;
    for (size_t a = 0; a < sizeof aligns / sizeof aligns[0]; a++) {
        for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
            unsigned char *p = sa_aligned_alloc(aligns[a], sizes[s]);
            if (!p || ((uintptr_t)p % aligns[a]) != 0 || sa_usable_size(p) < sizes[s])
                ok = 0;
            else
                fill(p, sizes[s], 9);
            sa_free(p);
        }
    }
    CHECK(ok);
    errno = 0;
    CHECK(sa_aligned_alloc(24, 10) == NULL);
    CHECK(errno == EINVAL);
}

static void test_spans_released(void)
{
    struct sa_stats before, peak, after;
    sa_get_stats(&before);
    enum { N = 100000 };
    void **p = calloc(N, sizeof *p);
    for (int i = 0; i < N; i++)
        p[i] = sa_malloc(200);
    sa_get_stats(&peak);
    for (int i = 0; i < N; i++)
        sa_free(p[i]);
    sa_get_stats(&after);
    free(p);
    /* 100k x 224-byte blocks need ~86 spans; once freed, all but a small cache go back. */
    CHECK(peak.spans_mapped >= before.spans_mapped + 80);
    CHECK(after.spans_mapped <= before.spans_mapped + 5);
}

/* ------------------------------------------------------------------ threads */

enum { THREADS = 8, SLOTS = 4096, ROUNDS = 40000 };

struct shared_slot {
    pthread_mutex_t lock;
    unsigned char *ptr;
    size_t size;
    uint32_t tag;
};

static struct shared_slot shared[SLOTS];
static atomic_int corrupt;

/* Each thread allocates blocks and swaps them into shared slots; whatever it takes out
 * was usually allocated by another thread, so the free goes through the remote path. */
static void *cross_thread_worker(void *arg)
{
    uint64_t rng = (uint64_t)(uintptr_t)arg * 0x9E3779B97F4A7C15ULL + 1;
    for (int i = 0; i < ROUNDS; i++) {
        size_t size = random_size(&rng) % 1024 + 1;
        uint32_t tag = (uint32_t)rng_next(&rng);
        unsigned char *mine = sa_malloc(size);
        fill(mine, size, tag);
        struct shared_slot *slot = &shared[rng_next(&rng) % SLOTS];
        pthread_mutex_lock(&slot->lock);
        unsigned char *old = slot->ptr;
        size_t old_size = slot->size;
        uint32_t old_tag = slot->tag;
        slot->ptr = mine;
        slot->size = size;
        slot->tag = tag;
        pthread_mutex_unlock(&slot->lock);
        if (old) {
            if (!verify(old, old_size, old_tag))
                atomic_fetch_add(&corrupt, 1);
            sa_free(old);
        }
    }
    return NULL;
}

static void test_cross_thread(void)
{
    for (int i = 0; i < SLOTS; i++)
        pthread_mutex_init(&shared[i].lock, NULL);
    pthread_t t[THREADS];
    for (uintptr_t i = 0; i < THREADS; i++)
        pthread_create(&t[i], NULL, cross_thread_worker, (void *)(i + 1));
    for (int i = 0; i < THREADS; i++)
        pthread_join(t[i], NULL);
    CHECK(atomic_load(&corrupt) == 0);

    /* The workers have exited, so the blocks left in the slots belong to abandoned spans. */
    struct sa_stats s;
    sa_get_stats(&s);
    CHECK(s.spans_abandoned > 0);

    /* Freeing them from this thread, then allocating in new threads, must adopt and
     * recycle those spans. */
    for (int i = 0; i < SLOTS; i++) {
        if (shared[i].ptr && !verify(shared[i].ptr, shared[i].size, shared[i].tag))
            atomic_fetch_add(&corrupt, 1);
        sa_free(shared[i].ptr);
        shared[i].ptr = NULL;
    }
    CHECK(atomic_load(&corrupt) == 0);
}

static void *adopt_worker(void *arg)
{
    (void)arg;
    /* Allocate every class so this thread adopts abandoned spans of all classes. */
    for (int round = 0; round < 64; round++)
        for (unsigned c = 0; c < SA_NUM_CLASSES; c++)
            sa_free(sa_malloc(sa_class_size(c)));
    return NULL;
}

static void test_adoption(void)
{
    struct sa_stats before, after;
    sa_get_stats(&before);
    pthread_t t;
    pthread_create(&t, NULL, adopt_worker, NULL);
    pthread_join(t, NULL);
    sa_get_stats(&after);
    CHECK(after.spans_adopted > before.spans_adopted);
    CHECK(after.spans_abandoned < before.spans_abandoned);
}

/* Short-lived threads: heaps are recycled through the pool without leaking spans. */
static void *short_worker(void *arg)
{
    uint64_t rng = (uint64_t)(uintptr_t)arg + 99;
    void *p[256];
    for (int i = 0; i < 256; i++)
        p[i] = sa_malloc(random_size(&rng));
    for (int i = 0; i < 256; i++)
        sa_free(p[i]);
    return NULL;
}

static void test_thread_churn(void)
{
    struct sa_stats before, after;
    sa_get_stats(&before);
    for (int wave = 0; wave < 50; wave++) {
        pthread_t t[4];
        for (uintptr_t i = 0; i < 4; i++)
            pthread_create(&t[i], NULL, short_worker, (void *)(wave * 4 + i));
        for (int i = 0; i < 4; i++)
            pthread_join(t[i], NULL);
    }
    sa_get_stats(&after);
    /* All blocks were freed by their own thread, so nothing may be abandoned. */
    CHECK(after.spans_abandoned == before.spans_abandoned);
    CHECK(after.spans_mapped <= before.spans_mapped + 5);
}

int main(void)
{
    struct { const char *name; void (*fn)(void); } tests[] = {
        { "size classes", test_size_classes },
        { "basic", test_basic },
        { "200k blocks, no overlap", test_many_no_overlap },
        { "realloc", test_realloc },
        { "calloc", test_calloc },
        { "large allocations", test_large },
        { "aligned allocations", test_aligned },
        { "empty spans released", test_spans_released },
        { "cross-thread free", test_cross_thread },
        { "adoption of abandoned spans", test_adoption },
        { "thread churn", test_thread_churn },
    };
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        int before = failures;
        tests[i].fn();
        printf("%-30s %s\n", tests[i].name, failures == before ? "ok" : "FAILED");
    }
    printf("\n%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
