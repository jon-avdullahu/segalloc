/*
 * Benchmarks: segalloc against the system allocator (glibc malloc on Linux).
 *
 * Every timed result is the median of several runs. The memory benchmark runs in a fresh
 * child process per allocator, so one allocator's leftovers cannot affect the other.
 *
 *     ./build/bench            full run (prints Markdown tables)
 *     ./build/bench --quick    fewer operations, for CI
 */
#define _GNU_SOURCE
#include "segalloc.h"

#include <malloc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const char *name;
    void *(*alloc)(size_t);
    void (*release)(void *);
} allocator_t;

static const allocator_t allocators[] = {
    { "glibc malloc", malloc, free },
    { "segalloc", sa_malloc, sa_free },
};
enum { NUM_ALLOCATORS = 2 };

static int runs = 5;
static long scale = 1;

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint64_t rng_next(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

/* Typical small-object mix: half up to 64 B, most of the rest up to 512 B. */
static size_t mixed_size(uint64_t *rng)
{
    uint64_t r = rng_next(rng);
    switch (r % 8) {
    case 0: return 16 + (r >> 8) % 2033;      /* up to 2 KiB */
    case 1: case 2: return 16 + (r >> 8) % 497; /* up to 512 B */
    default: return 8 + (r >> 8) % 57;          /* 8 to 64 B */
    }
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double median(double *v, int n)
{
    qsort(v, (size_t)n, sizeof *v, cmp_double);
    return v[n / 2];
}

/* ---------------------------------------------------------------- 1. fixed size */

static double bench_fixed(const allocator_t *a, size_t size)
{
    long ops = 20000000 / scale;
    double t0 = now_sec();
    for (long i = 0; i < ops; i++) {
        volatile char *p = a->alloc(size);
        p[0] = (char)i;
        a->release((void *)p);
    }
    return (now_sec() - t0) / (double)ops * 1e9;   /* ns per malloc+free pair */
}

/* ---------------------------------------------------------------- 2. churn, N threads */

enum { CHURN_SLOTS = 1024 };

struct churn_arg {
    const allocator_t *a;
    long ops;
    uint64_t seed;
    pthread_barrier_t *barrier;
};

static void *churn_thread(void *argp)
{
    struct churn_arg *arg = argp;
    const allocator_t *a = arg->a;
    uint64_t rng = arg->seed;
    void *slots[CHURN_SLOTS];
    for (int i = 0; i < CHURN_SLOTS; i++)
        slots[i] = a->alloc(mixed_size(&rng));
    pthread_barrier_wait(arg->barrier);
    for (long i = 0; i < arg->ops; i++) {
        unsigned k = (unsigned)(rng_next(&rng) % CHURN_SLOTS);
        a->release(slots[k]);
        char *p = a->alloc(mixed_size(&rng));
        p[0] = (char)i;
        slots[k] = p;
    }
    for (int i = 0; i < CHURN_SLOTS; i++)
        a->release(slots[i]);
    return NULL;
}

static double bench_churn(const allocator_t *a, int threads)
{
    long ops = 4000000 / scale;
    pthread_t t[64];
    struct churn_arg args[64];
    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, (unsigned)threads + 1);
    for (int i = 0; i < threads; i++) {
        args[i] = (struct churn_arg){ a, ops, 0x1234567ULL * (uint64_t)(i + 1), &barrier };
        pthread_create(&t[i], NULL, churn_thread, &args[i]);
    }
    pthread_barrier_wait(&barrier);
    double t0 = now_sec();
    for (int i = 0; i < threads; i++)
        pthread_join(t[i], NULL);
    double elapsed = now_sec() - t0;
    pthread_barrier_destroy(&barrier);
    return (double)ops * threads / elapsed / 1e6;   /* million operations per second */
}

/* ---------------------------------------------------------------- 3. producer -> consumer */

enum { RING = 1024 };

struct ring {
    _Atomic(void *) slot[RING];
    long ops;
    const allocator_t *a;
    pthread_barrier_t *barrier;
};

static void *producer(void *argp)
{
    struct ring *r = argp;
    uint64_t rng = 77;
    pthread_barrier_wait(r->barrier);
    for (long i = 0; i < r->ops; i++) {
        char *p = r->a->alloc(mixed_size(&rng));
        p[0] = 1;
        _Atomic(void *) *s = &r->slot[i % RING];
        while (atomic_load_explicit(s, memory_order_acquire) != NULL)
            ;
        atomic_store_explicit(s, p, memory_order_release);
    }
    return NULL;
}

static void *consumer(void *argp)
{
    struct ring *r = argp;
    pthread_barrier_wait(r->barrier);
    for (long i = 0; i < r->ops; i++) {
        _Atomic(void *) *s = &r->slot[i % RING];
        void *p;
        while ((p = atomic_load_explicit(s, memory_order_acquire)) == NULL)
            ;
        atomic_store_explicit(s, NULL, memory_order_release);
        r->a->release(p);     /* freed by a thread that did not allocate it */
    }
    return NULL;
}

static double bench_xthread(const allocator_t *a, int pairs)
{
    long ops = 4000000 / scale;
    struct ring *rings = calloc((size_t)pairs, sizeof *rings);
    pthread_t t[64];
    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, (unsigned)pairs * 2 + 1);
    for (int i = 0; i < pairs; i++) {
        rings[i].ops = ops;
        rings[i].a = a;
        rings[i].barrier = &barrier;
        pthread_create(&t[2 * i], NULL, producer, &rings[i]);
        pthread_create(&t[2 * i + 1], NULL, consumer, &rings[i]);
    }
    pthread_barrier_wait(&barrier);
    double t0 = now_sec();
    for (int i = 0; i < pairs * 2; i++)
        pthread_join(t[i], NULL);
    double elapsed = now_sec() - t0;
    pthread_barrier_destroy(&barrier);
    free(rings);
    return (double)ops * pairs / elapsed / 1e6;   /* million objects passed per second */
}

/* ---------------------------------------------------------------- 4. memory overhead */

static long rss_kib(void)
{
    FILE *f = fopen("/proc/self/statm", "r");
    long pages = 0, resident = 0;
    if (f) {
        if (fscanf(f, "%ld %ld", &pages, &resident) != 2)
            resident = 0;
        fclose(f);
    }
    return resident * (sysconf(_SC_PAGESIZE) / 1024);
}

struct mem_result {
    double requested_mib, rss_full_mib, rss_half_mib, rss_after_mib;
};

/* Runs in a child process: allocate 2M small objects, free every other one, free all. */
static void memory_child(const allocator_t *a, int fd)
{
    long n = 2000000 / scale;
    void **p = malloc((size_t)n * sizeof *p);   /* bookkeeping array, same for both */
    for (long i = 0; i < n; i++)
        p[i] = NULL;
    long base = rss_kib();
    uint64_t rng = 5;
    double requested = 0;
    for (long i = 0; i < n; i++) {
        size_t s = 16 + rng_next(&rng) % 113;   /* 16 to 128 bytes */
        p[i] = a->alloc(s);
        memset(p[i], 1, s);
        requested += (double)s;
    }
    struct mem_result r;
    r.requested_mib = requested / (1 << 20);
    r.rss_full_mib = (double)(rss_kib() - base) / 1024;
    for (long i = 0; i < n; i += 2)
        a->release(p[i]);
    r.rss_half_mib = (double)(rss_kib() - base) / 1024;
    for (long i = 1; i < n; i += 2)
        a->release(p[i]);
    if (a->alloc == malloc)
        malloc_trim(0);   /* give glibc its best chance to return memory */
    r.rss_after_mib = (double)(rss_kib() - base) / 1024;
    if (write(fd, &r, sizeof r) != (ssize_t)sizeof r)
        _exit(1);
    _exit(0);
}

static struct mem_result bench_memory(const allocator_t *a)
{
    int fds[2];
    struct mem_result r = { 0 };
    if (pipe(fds) != 0)
        return r;
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        memory_child(a, fds[1]);
    }
    close(fds[1]);
    if (read(fds[0], &r, sizeof r) != (ssize_t)sizeof r)
        fprintf(stderr, "memory benchmark failed for %s\n", a->name);
    close(fds[0]);
    waitpid(pid, NULL, 0);
    return r;
}

/* ---------------------------------------------------------------- main */

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--quick") == 0) {
        runs = 3;
        scale = 20;
    }
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    printf("# segalloc benchmarks\n\nCPUs online: %ld, median of %d runs%s\n\n", cpus, runs,
           scale > 1 ? " (quick mode)" : "");

    printf("## 1. malloc + free of one size, single thread (ns per pair, lower is better)\n\n");
    printf("| size | glibc malloc | segalloc |\n|---:|---:|---:|\n");
    size_t sizes[] = { 16, 64, 256, 1024, 4096, 16384 };
    for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
        printf("| %zu B |", sizes[s]);
        for (int a = 0; a < NUM_ALLOCATORS; a++) {
            double v[16];
            for (int r = 0; r < runs; r++)
                v[r] = bench_fixed(&allocators[a], sizes[s]);
            printf(" %.1f |", median(v, runs));
        }
        printf("\n");
        fflush(stdout);
    }

    int thread_counts[] = { 1, 2, 4, 8, 12 };
    printf("\n## 2. Random free + malloc churn, 1024 live objects per thread "
           "(million ops/s, higher is better)\n\n");
    printf("| threads | glibc malloc | segalloc |\n|---:|---:|---:|\n");
    for (size_t i = 0; i < sizeof thread_counts / sizeof thread_counts[0]; i++) {
        int n = thread_counts[i];
        if (n > cpus)
            break;
        printf("| %d |", n);
        for (int a = 0; a < NUM_ALLOCATORS; a++) {
            double v[16];
            for (int r = 0; r < runs; r++)
                v[r] = bench_churn(&allocators[a], n);
            printf(" %.1f |", median(v, runs));
        }
        printf("\n");
        fflush(stdout);
    }

    printf("\n## 3. Producer allocates, consumer frees (cross-thread free; "
           "million objects/s, higher is better)\n\n");
    printf("| pairs | glibc malloc | segalloc |\n|---:|---:|---:|\n");
    int pair_counts[] = { 1, 2, 4, 6 };
    for (size_t i = 0; i < sizeof pair_counts / sizeof pair_counts[0]; i++) {
        int n = pair_counts[i];
        if (n * 2 > cpus)
            break;
        printf("| %d |", n);
        for (int a = 0; a < NUM_ALLOCATORS; a++) {
            double v[16];
            for (int r = 0; r < runs; r++)
                v[r] = bench_xthread(&allocators[a], n);
            printf(" %.1f |", median(v, runs));
        }
        printf("\n");
        fflush(stdout);
    }

    printf("\n## 4. Memory: 2M objects of 16-128 B (resident memory in MiB, lower is better)\n\n");
    printf("| allocator | requested | all live | every other freed | all freed |\n"
           "|---|---:|---:|---:|---:|\n");
    for (int a = 0; a < NUM_ALLOCATORS; a++) {
        struct mem_result r = bench_memory(&allocators[a]);
        printf("| %s | %.1f | %.1f | %.1f | %.1f |\n", allocators[a].name, r.requested_mib,
               r.rss_full_mib, r.rss_half_mib, r.rss_after_mib);
    }
    return 0;
}
