# segalloc

[![CI](https://github.com/jon-avdullahu/segalloc/actions/workflows/ci.yml/badge.svg)](https://github.com/jon-avdullahu/segalloc/actions/workflows/ci.yml)

A small memory allocator in C (about 650 lines with comments) with **size classes, per-thread heaps and
intrusive free lists**, benchmarked against glibc `malloc`. It can replace `malloc` in
unmodified programs through `LD_PRELOAD`.

I built it to understand what a modern allocator actually does on the fast path, how it
handles memory freed by a different thread, and to measure the result instead of guessing.

## Results

AMD Ryzen 5 7535U (6 cores / 12 threads), Linux 7.0, glibc 2.43, GCC 15.2 `-O3`.
Every number is the median of 5 runs; a second full run agreed within a few percent.
Reproduce with `make bench`.

**1. `malloc` + `free` of one size, single thread** (ns per pair, lower is better)

| size | glibc malloc | segalloc |
|---:|---:|---:|
| 16 B | 14.6 | 12.6 |
| 64 B | 14.5 | 12.3 |
| 256 B | 14.5 | 12.2 |
| 1 KiB | 8.3 | 6.7 |
| 4 KiB | 22.5 | 6.7 |
| 16 KiB | 23.0 | 7.0 |

**2. Random free + malloc churn**, 1,024 live objects per thread, mixed sizes 8 B to 2 KiB
(million operations per second, higher is better)

| threads | glibc malloc | segalloc | speed-up |
|---:|---:|---:|---:|
| 1 | 42.7 | 66.1 | 1.5x |
| 2 | 80.7 | 130.9 | 1.6x |
| 4 | 163.9 | 256.9 | 1.6x |
| 8 | 242.1 | 326.9 | 1.4x |
| 12 | 281.2 | 387.0 | 1.4x |

**3. Producer allocates, consumer frees** (every free is a cross-thread free;
million objects per second, higher is better)

| producer/consumer pairs | glibc malloc | segalloc |
|---:|---:|---:|
| 1 | 2.0 | 23.4 |
| 2 | 3.7 | 42.2 |
| 4 | 7.1 | 66.2 |
| 6 | 8.8 | 80.2 |

**4. Memory:** 2 million objects of 16 to 128 B (resident memory in MiB, lower is better)

| allocator | requested | all live | every other one freed | all freed |
|---|---:|---:|---:|---:|
| glibc malloc | 137.4 | 167.0 | 167.0 | 0.1 |
| segalloc | 137.4 | 151.5 | 151.5 | 1.7 |

### What the numbers say

- **Cross-thread frees are where the design pays off most** (about 9 to 12 times faster).
  In glibc, a block freed by another thread goes back to the arena it came from, under
  that arena's lock, and the producer keeps contending with the consumer. In segalloc the
  consumer pushes the block onto a lock-free list on its span, and the producer takes the
  whole list back with one atomic exchange when it runs out of space.
- **Scaling with threads is good but not linear.** From 1 to 12 threads segalloc goes from
  66 to 387 M ops/s (5.9x). The machine has 6 physical cores, so beyond 6 threads the
  extra throughput comes from SMT siblings that share a core's caches and execution units.
- **No per-object header saves memory.** glibc stores a size header next to every block
  and rounds to 16 bytes; segalloc finds a block's span by masking the pointer, so a
  24-byte request costs 32 bytes. With 2 million small objects that is about 15 MiB less.
- **Neither allocator returns memory when only every other object is freed.** Each 4 KiB
  page still holds live objects, so it cannot be returned to the OS. Fixing that needs
  compaction or partial purging, which neither attempts.
- **Something I have not explained yet:** both allocators are faster for 1 KiB than for
  16 to 256 B in benchmark 1. The pattern is the same in both, so it is probably the
  benchmark loop (the byte store into a block whose first word is about to be read as a
  free-list pointer) rather than either allocator. Next step: `perf` counters for
  store-forwarding stalls.

## Design

```
span (256 KiB, aligned to 256 KiB)
+----------------+---------+---------+---------+-----+----------------------+
| header (128 B) | block 0 | block 1 | block 2 | ... | not carved yet       |
+----------------+---------+---------+---------+-----+----------------------+
  line 1: owner-thread fields (free list, bump pointer, list links, owner)
  line 2: remote free list (written by other threads, own cache line)
```

- **40 size classes** up to 32 KiB: 16-byte steps up to 128 B, then four classes per
  power of two, so internal waste is at most 25%. The class is computed with a
  count-leading-zeros instruction, no table lookup or loop.
- **Spans** are 256 KiB regions from `mmap`, aligned to their size. Each span holds one
  size class. `free(p)` finds the header with `p & ~(256 KiB - 1)`, so blocks need no
  header and freeing needs no size.
- **Lazy carving:** new blocks come from a bump pointer, so pages of a span that are never
  used never become resident.
- **Per-thread heaps:** each thread has, per class, a current span, a list of spans with
  free blocks and a list of full spans. Allocation and same-thread free touch only
  thread-local data: no locks and no atomic read-modify-write instructions.
- **Cross-thread free:** pushes the block onto the span's remote list with a
  compare-and-swap (Treiber stack). Only the owner removes, and it always takes the whole
  list with an exchange, so the ABA problem cannot occur. The freeing thread reads
  everything it needs from the header *before* the push, because afterwards the owner may
  reclaim and unmap the span.
- **Hints:** a per-class counter on the owning heap tells the owner that a full span may
  have regained blocks, so it only walks its full list when there is something to find.
- **Thread exit:** a `pthread` key destructor returns completely free spans to the OS and
  "abandons" the rest to a global list. Another thread that needs a span of the same class
  adopts them, which recovers blocks freed after their owner exited.
- **Large objects** (over 32 KiB) get their own aligned mapping with the same header, so
  `free` handles them with the same mask.
- **Empty spans:** a thread keeps up to 4 empty spans for reuse by any class and unmaps
  the rest.

Memory ordering: the owner thread reads its own fields without synchronisation. Fields
shared between threads (owner pointer, remote list, hints) are C11 atomics. The remote
push and the hint use sequentially consistent operations, so an owner that resets the
hint and then scans its spans cannot miss a block whose hint it consumed.

## Correctness

- `make test`: 184 checks, including the size-class table for every size from 1 B to
  32 KiB, 200,000 live blocks filled with patterns and checked for overlap, realloc
  across the small/large boundary, calloc after dirty reuse, alignment from 1 B to
  64 KiB, spans returned after freeing, 8 threads exchanging blocks through shared slots
  (cross-thread frees with pattern checks), adoption of abandoned spans, and 200
  short-lived threads.
- `make test-tsan`: the same tests under ThreadSanitizer, with no reports.
- `make test-ubsan`: the same tests under UndefinedBehaviorSanitizer.
- `make test-preload`: runs `ls`, `sort` on 200,000 lines, `awk`, `grep`, Python
  (including 8 threads) and `gcc` with segalloc as their `malloc`, and checks their
  output matches a normal run.

All four run in CI on every push.

## Limitations

- Compared only with glibc. jemalloc and mimalloc use similar ideas and are the fairer
  comparison; that is the next benchmark to add.
- Every allocation over 32 KiB is a fresh `mmap` (plus up to two `munmap` calls to align
  it). glibc serves sizes up to 128 KiB from its heap, so programs with many medium-sized
  allocations would be slower. A cache of recently freed large mappings would fix this.
- Abandoned spans are recovered only when another thread allocates in the same class.
- No purging of partly used spans (`madvise(MADV_DONTNEED)`), no NUMA awareness.
- Not hardened: a double free corrupts the free list. Invalid frees of foreign pointers
  are caught by a magic number in the span header, but only if the address is mapped.
- Alignments of 256 KiB or more are not supported and fail with `ENOMEM`.

## Usage

```sh
make                 # build/libsegalloc.a, build/libsegalloc.so, tests, benchmark
make test            # unit and multi-threaded tests
make test-tsan       # tests under ThreadSanitizer
make bench           # benchmarks against glibc malloc (a few minutes)

# Run any program on segalloc:
LD_PRELOAD=$PWD/build/libsegalloc.so python3 my_script.py
```

From C, link `build/libsegalloc.a` and call `sa_malloc`, `sa_free`, `sa_calloc`,
`sa_realloc`, `sa_aligned_alloc` and `sa_usable_size` (see `include/segalloc.h`).

## Files

| path | contents |
|---|---|
| `src/segalloc.c` | the allocator |
| `src/preload.c` | `malloc`, `free`, `posix_memalign` and friends for `LD_PRELOAD` |
| `tests/test_segalloc.c` | unit and multi-threaded tests |
| `tests/preload_smoke.sh` | real programs running on segalloc |
| `bench/bench.c` | the four benchmarks above |

## License

MIT
