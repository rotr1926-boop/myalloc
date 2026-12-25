# myalloc

A small, carefully engineered custom memory allocator for C11, built on `mmap`.
It combines a **bump pointer** for fresh chunk space with **segregated free lists**,
**boundary-tag blocks**, **splitting**, **coalescing**, dedicated **mmap mappings
for large requests**, and optional **debug canaries and free poisoning**.

`myalloc` is not trying to replace glibc malloc in production. It is a complete,
readable, testable allocator: great for learning how allocators work, embedding
in systems where `mmap` is available, or using as a base for experiments. It
exposes statistics, integrity checking, a hard memory limit, and clear failure
semantics, and it ships with a rigorous test suite and benchmarks against glibc.

- **Library:** `libmyalloc.a` (C11, POSIX `mmap` + `pthread`, no external dependencies)
- **License:** MIT (see [LICENSE](LICENSE))
- **CI:** GitHub Actions build, demo, unit tests, debug tests, ASan/UBSan tests, benchmark

---

## Quick start

Requirements: Linux/POSIX (uses `mmap`, `munmap`, `pthread_mutex_t`,
`clock_gettime`), a C11 compiler (developed with gcc 16.2.1), GNU make, `ar`.

```bash
make              # build libmyalloc.a, demo/myalloc_demo, bench/bench, test binaries
make test         # release unit/stress tests
make test-debug   # tests with -DMYALLOC_DEBUG (canaries + free poisoning)
make test-san     # tests under ASan + UBSan (release and debug variants)
make bench        # build and run benchmarks vs glibc malloc
make clean        # remove all build artifacts
```

Run the demo:

```bash
./demo/myalloc_demo
```

Link a program against the static library:

```bash
gcc -std=c11 -O2 -g -Wall -Wextra -Wpedantic -pthread -D_GNU_SOURCE \
    -Iinclude my_program.c libmyalloc.a -o my_program
```

The Makefile compiles everything with:

```text
-std=c11 -Wall -Wextra -Wpedantic -O2 -g -pthread -D_GNU_SOURCE
```

and builds with zero warnings. `scripts/bench.sh` is a convenience wrapper for
`make bench`.

### Repository layout

```text
include/myalloc.h          public API + statistics struct
src/myalloc.c              allocator implementation
tests/test_myalloc.c       unit, randomized, multithreaded, fork-based safety tests
bench/bench.c              benchmarks vs glibc malloc
demo/demo.c                small tour of the API
scripts/bench.sh           benchmark wrapper
Makefile                   build/test/bench/clean targets
.github/workflows/ci.yml   CI: build, demo, test, test-debug, test-san, bench
LICENSE                    MIT license
```

---

## API overview

```c
void *myalloc_alloc(size_t size);
void *myalloc_calloc(size_t nmemb, size_t size);
void *myalloc_realloc(void *ptr, size_t size);
void  myalloc_free(void *ptr);
size_t myalloc_usable_size(const void *ptr);

int   myalloc_check(void);
void  myalloc_stats(myalloc_stats_t *out);
void  myalloc_set_limit(size_t limit_bytes);
void  myalloc_destroy(void);
```

| Function | Behavior |
|---|---|
| `myalloc_alloc(size)` | Allocates at least `size` bytes, aligned to `MYALLOC_ALIGNMENT` (16 bytes). Returns `NULL` and sets `errno = ENOMEM` on failure (limit exceeded or mapping failure). |
| `myalloc_alloc(0)` | Returns a **unique, non-NULL**, 16-byte aligned pointer to a minimal block (like glibc). |
| `myalloc_calloc(nmemb, size)` | Overflow-checked multiplication; returns zeroed memory (the whole usable region is zeroed). A zero product returns a unique zeroed pointer. Overflow returns `NULL` with `errno = ENOMEM`. |
| `myalloc_realloc(ptr, size)` | Preserves the first `min(old, new)` requested bytes. `realloc(NULL, n)` behaves like `alloc(n)`. `realloc(ptr, 0)` frees `ptr` and returns `NULL`. On failure returns `NULL`, leaves the original block intact, and sets `errno = ENOMEM`. |
| `myalloc_free(ptr)` | Frees an allocation. `free(NULL)` is a no-op. Invalid/misaligned pointers and double frees abort with a diagnostic on `stderr`. |
| `myalloc_usable_size(ptr)` | Usable bytes in a live allocation (always `>=` requested size). Returns `0` for `NULL`. Aborts on invalid or freed pointers. |
| `myalloc_check()` | Walks all chunks, blocks, free lists and large mappings and verifies invariants. Returns `0` if consistent, `-1` after printing diagnostics to `stderr`. Never aborts on detected inconsistency. |
| `myalloc_stats(out)` | Copies a snapshot of allocator statistics (see below). |
| `myalloc_set_limit(bytes)` | Caps **total mapped bytes** (arena chunks + large mappings) at `bytes`. Default is `SIZE_MAX` (unlimited). Setting it below current mapped bytes prevents further mappings; it does not unmap anything. `0` forbids any new mapping. |
| `myalloc_destroy()` | Unmaps all chunks and large blocks, resets all state, statistics, and configuration (limit back to `SIZE_MAX`, chunk growth reset). Outstanding pointers become invalid. Intended for tests, teardown, or process reset. |

### Statistics (`myalloc_stats_t`)

| Field | Meaning |
|---|---|
| `chunks` | Number of arena chunks currently mapped |
| `chunk_bytes` | Bytes mapped for arena chunks |
| `large_blocks` | Live dedicated-mmap allocations |
| `large_bytes` | Bytes mapped for live large allocations |
| `mapped_bytes` | `chunk_bytes + large_bytes` |
| `allocated_bytes` | Total **usable** bytes in live allocations (arena + large) |
| `free_bytes` | Total **usable** bytes on arena free lists |
| `bump_bytes` | Virgin bytes remaining in arena chunks |
| `live_blocks` | Live allocations (arena + large) |
| `free_blocks` | Blocks currently on the arena free lists |
| `largest_free_block` | Usable bytes of the largest free arena block |

`allocated_bytes` is usable memory, not the sum of requested sizes, so it
naturally includes alignment/header rounding. Debug builds subtract the extra
canary bytes from usable memory.

### Error handling summary

- **Allocation failure / OOM / limit:** returns `NULL`, `errno = ENOMEM`.
- **Invalid pointer, misaligned pointer, double free, corrupted header/footer or canary:**
  prints `myalloc: fatal: ...` to `stderr` and calls `abort()`. This is true in
  both release and debug builds for the obvious checks (alignment, magic,
  flags, footer, out-of-range size, double free). Debug builds additionally
  check canaries.
- **`myalloc_check()`:** non-aborting diagnostic; returns `-1` and prints which
  invariant failed.

---

## Design

### High-level picture

```text
                       Allocator state (one global mutex)
   +------------------------------------------------------------------+
   | chunks_head/tail -> [Chunk 1MiB] -> [Chunk 2MiB] -> [Chunk 4MiB] |
   | free_bins[64]    -> segregated free lists (by floor(log2(size))) |
   | large_head       -> doubly linked list of live large mappings   |
   | counters: mapped, chunk, large, used, free, block counts, limit |
   +------------------------------------------------------------------+
             |                                  |
             v                                  v
   small request <= 64 KiB              request > 64 KiB
   ------------------------             ----------------
   free-list first-fit (split)          dedicated mmap
     -> else bump-carve from tail       [LargeMeta][BlockHeader][payload]
     -> else mmap a new chunk           munmap on free
   free: coalesce prev/next,
         insert into bin
```

### Arena chunks

An arena chunk is a page-aligned `mmap` region. The first chunk is **1 MiB**;
each new chunk doubles the size up to **4 MiB** (`1 -> 2 -> 4 -> 4 ...`).
Chunks are kept until `myalloc_destroy()`.

```text
 chunk base (page aligned)
 +------------------------------+
 | Chunk header (64 bytes)      |
 |   magic, prev, next,         |
 |   bump, end, size,           |
 |   reserved, leading_zero (0) |  leading_zero sits at data_start - 8
 +------------------------------+  <- data_start (16-byte aligned)
 | block 0 (allocated or free)  |
 | block 1                      |
 | ...                          |
 | last carved block            |
 +------------------------------+  <- bump (next virgin byte)
 | virgin bump area (zeroed)    |
 +------------------------------+
 | trailing fencepost (16 B)    |  size=16, flags=ALLOC|FENCE
 +------------------------------+  <- chunk base + size
```

- Fresh space is carved from `bump` (a pure bump pointer) in multiples of 16
  bytes. A chunk is only abandoned when the bump area cannot satisfy the next
  request; the allocator never searches old bump space because freed blocks go
  to free lists.
- The trailing **fencepost** is an allocated 16-byte pseudo-block with magic
  `BLOCK_MAGIC_FENCE`, so coalescing naturally stops at the chunk end.
- The chunk header's last 8 bytes (`leading_zero`) act as a zero-sized
  "previous block footer" for block 0, signalling the chunk boundary when
  walking backwards.
- `bump_bytes` in statistics is the sum of `end - bump` over chunks.

### Block layout and boundary tags

Every arena block has a 16-byte header and an 8-byte footer:

```text
 block start (16-byte aligned)
 +------------------------------+
 | size_flags (size_t, 8 bytes) |  total block size (multiple of 16) | flags
 | magic (uint64_t, 8 bytes)    |  ALLOC_MAGIC / FREE_MAGIC / FENCE_MAGIC
 +------------------------------+  <- payload = user pointer (16-byte aligned)
 | user payload / usable bytes  |  usable = block_size - 24   (release)
 |   ...                        |         = block_size - 40   (debug, includes
 | [16-byte canary, debug only] |            16 bytes of canary before footer)
 +------------------------------+
 | footer: copy of size_flags   |  lets the next block find the previous size
 +------------------------------+  <- next block starts here
```

- **Flags** live in the low 4 bits of `size_flags`: `ALLOC (1)`, `LARGE (2)`,
  `FENCE (4)`. Sizes are multiples of 16, so the low bits are free.
- **Alignment:** blocks start at multiples of 16, payloads start 16 bytes into
  the block, and every block size is a multiple of 16. Thus every returned
  pointer is 16-byte aligned (satisfies `max_align_t` on x86-64 and the stated
  guarantee). Block sizes for a request `n` are
  `align_up(n + overhead, 16)`, minimum block size 48 bytes (release) / 64
  (debug). Usable payload is `block_size - overhead` with overhead 24 bytes in
  release (16 header + 8 footer) and 40 bytes in debug (adds the 16-byte canary).
- **Free list pointers:** free blocks store `next` and `prev` pointers in the
  first 16 bytes of their payload. Minimum usable payload is 24 bytes, so those
  always fit.
- **Magic values** are distinct 64-bit constants; every free/realloc/usable_size
  checks the header magic and flags before touching the block. A freed block's
  magic becomes `FREE_MAGIC`, which makes double free of a small block abort
  with a clear "double free detected" diagnostic.

### Free lists, splitting, coalescing

There are 64 segregated free-list bins. The bin index is
`floor(log2(block_size))`, computed with `__builtin_clzll`; the bins are doubly
linked lists (head in the allocator state, links in free block payloads).

**Allocation from a free list:**

1. Compute the needed block size.
2. Scan bins starting at `bin_index(need)` upward. Within a bin, use first-fit
   (scan until `block_size >= need`; blocks in the starting bin can be slightly
   smaller than `need`, blocks in higher bins always fit).
3. Remove the chosen block. If `block_size - need >= MIN_BLOCK_SIZE`, split off
   the remainder as a new free block, initialise its header/footer, and insert
   it into its bin. Otherwise use the whole block.
4. Mark the block allocated, write the canary (debug), update counters.

If no free block fits, carve the needed size from the tail chunk's bump area;
if the tail chunk lacks space, map a new (doubled, capped) chunk and carve there.

**Freeing:**

1. Validate the block (alignment, magic, flags, size, footer, canary in debug).
2. Mark it free, write its footer, and call the coalescing inserter:
   - If the **next** block has `FREE_MAGIC` and no `ALLOC`/`FENCE` flag, remove
     it from its bin and merge. (The magic check is essential: virgin bump
     bytes are zeroed and would otherwise look like a flags-clear block.)
   - If the footer before this block gives a non-zero previous size, inspect the
     **previous** block; if it is free, remove it from its bin and merge.
   - Initialise the merged header/footer, poison payload in debug, and insert
     the merged block into its bin.
3. Counters are updated through the bin insert/remove helpers, so
   `free_bytes`/`free_blocks` always reflect the current lists. Coalescing
   removes the per-block header/footer overhead of merged neighbours, and the
   tests assert the exact merged usable-byte accounting.
4. The coalescing invariant is that no two adjacent arena blocks are both free.

There is no coalescing between a freed block and the virgin bump area; the bump
area is not a block.

### `realloc`

- `realloc(NULL, n)` -> `alloc(n)`; `realloc(ptr, 0)` -> `free(ptr)` and `NULL`.
- **Small block, smaller/equal need:** if the block can shrink by at least
  `MIN_BLOCK_SIZE`, the tail is split off as a new free block and freed
  (coalescing with a free successor if present); otherwise the block is kept
  as-is. The new canary is written at the new usable end.
- **Small block, larger need:** if the immediately following block is free
  (magic + flags check) and `cur_size + next_size >= need`, the next block is
  removed from its bin, merged into the current block **in place**, and any
  leftover tail is split off as a free block. The pointer does not move.
- **Otherwise:** allocate a new block (`alloc_locked`), copy
  `min(old_usable, new_usable)` bytes, free the old block, return the new
  pointer. If allocation fails, the old block is untouched.
- **Small <-> large transitions:** crossing above 64 KiB allocates a dedicated
  large mapping, copies and frees the old arena block; shrinking from large to
  `<= 64 KiB` allocates an arena block, copies and frees (unmaps) the large
  block.
- **Large block realloc:** a request still above 64 KiB that fits in the
  existing mapping's usable size is accepted in place (the mapping is not
  shrunk; usable size stays as-is). A larger large request allocates a new
  mapping, copies and frees the old one. There is no `mremap` optimisation.

### Large allocations

Requests with `size > 64 KiB` (`MYALLOC_LARGE_THRESHOLD = 65536`) do not enter
arenas. Each gets its own page-aligned `mmap`:

```text
 map base (page aligned)
 +------------------------------+
 | LargeMeta (32 bytes)         | prev, next, map_size, usable
 | BlockHeader (16 bytes)       | size_flags = usable | ALLOC | LARGE, magic
 +------------------------------+  <- payload at map base + 48 (16-aligned)
 | payload (usable bytes)       | usable = align_up(request, 16)
 | [16-byte canary, debug only] |
 | zero padding to page size    |
 +------------------------------+  <- start of next page; munmap on free
```

- Large mappings are tracked in a doubly linked list (`large_head`) for
  validation, statistics, and double-free detection.
- `map_size = align_up(48 + usable + (debug ? 16 : 0), page_size)`.
- Freeing checks the block, validates canary in debug, poisons payload in debug,
  unlinks it, and calls `munmap`.
- Because a freed large mapping is unmapped, reading its old header would fault.
  To give a clean `abort()` for common double frees, `myalloc` keeps a small
  direct-mapped **tombstone cache** (256 buckets x 4 ways) of recently freed
  large payload addresses. `free`/`realloc`/`usable_size` check the cache before
  dereferencing a header; entries are cleared whenever a new chunk/large mapping
  overlaps them, and on `destroy`. This is best-effort (see limitations).

### Debug mode (`-DMYALLOC_DEBUG`)

`make test-debug` compiles both the allocator and tests with `-DMYALLOC_DEBUG`:

- **Canary:** each allocated block has a 16-byte canary (two copies of
  `0xDEADBEEFCAFEBABE`) at the end of its usable payload, just before the footer.
  This raises per-block overhead from 24 to 40 bytes and shrinks usable bytes by
  16 for the same block size. The canary is verified on `free`, on `realloc`
  validation, and in `myalloc_check()`.
- **Free poisoning:** on free, the payload from offset 16 to the end (leaving
  the first 16 bytes for free-list links) and the former canary area are filled
  with `0xDD`. Reallocated blocks intentionally keep that poison until written.
- Tests assert the canary is caught by `myalloc_check()` (returns `-1`) and by
  `free()` (aborts), and verify free poisoning on reuse.

Note: the canary sits at the end of **usable** memory, not immediately after
the requested size, so an overflow within the alignment slack between requested
and usable bytes is not detected by the canary. Buffer overflows beyond usable
memory hit the footer/canary and are detected at `free`/`realloc`/`check`.

### `myalloc_check()`

Holds the lock and performs a full consistency audit without aborting:

1. **Chunks:** magic, page-multiple size, `prev` links, `end` pointer, fencepost,
   bump range/alignment, `leading_zero == 0`, list tail.
2. **Arena blocks** from `data_start` to `bump`: header magic, flags, size
   (multiple of 16, `>= MIN_BLOCK_SIZE`, within carved space), footer copy,
   allocated/free magic consistency, debug canaries, no adjacent free blocks,
   and that the last block ends exactly at `bump`.
3. **Free lists:** every bin head/link (`prev` consistency, cycle guard), magic,
   flags, size/bin index, footer, containment in a chunk; counts, usable bytes
   and largest block are compared with the arena walk and the tracked counters.
4. **Large list:** `prev` links, page-aligned `map_size`, usable bounds and
   multiple-of-16, header magic/flags/size, debug canary.
5. **Counters:** chunks, chunk bytes, used blocks/bytes (arena + large), free
   blocks/bytes, large blocks/bytes, mapped bytes.

Returns `0` on success, `-1` after printing one or more `myalloc_check: FAIL:`
lines to `stderr`.

### Thread safety

Every public API function takes a single global `pthread_mutex_t` and calls
only `*_locked` internals while holding it. `myalloc_free(NULL)` and
`myalloc_usable_size(NULL)` return without locking. `calloc` releases the lock
before zeroing the freshly allocated block. This makes the allocator safe for
concurrent use (the multithreaded test uses 8 threads), at the cost of
contention compared to glibc's per-thread caches. `errno` is preserved across
lock/unlock on the fallible functions.

`myalloc_destroy()` is serialized with other calls but semantically assumes the
caller has finished using all outstanding pointers (it unmaps everything).

---

## Testing

`tests/test_myalloc.c` uses a small `CHECK` harness and exits non-zero on any
failure. It covers:

1. **Alignment & usable sizes:** every size `0..4096` allocated simultaneously;
   verifies 16-byte alignment, `usable >= requested`, distinct non-overlapping
   patterns across all usable bytes, stats, chunks, and full coalescing after
   freeing.
2. **Zero-size and edge semantics:** `alloc(0)` unique/non-NULL, `calloc` zero
   products, `realloc(NULL, 0)`, `realloc(ptr, 0)`, `free(NULL)`,
   `usable_size(NULL)`.
3. **`calloc`:** zeroing (including dirty reused memory), whole-usable zeroing,
   multiplication overflow (`SIZE_MAX`, `SIZE_MAX/3+1` times 3), huge
   `alloc(SIZE_MAX)` / `alloc(SIZE_MAX-100)` fail with `ENOMEM`.
4. **Large allocations:** sizes just above 64 KiB through 8 MiB; header/usable
   checks, page-multiple mapped bytes, stats; exactly 65536 stays in arena,
   65537 uses a dedicated mapping; large grow, in-place large shrink acceptance,
   and large-to-small transition preserving contents.
5. **`realloc` semantics:** grow/shrink content preservation, `realloc(NULL, n)`,
   grow in place by merging a freed successor (pointer equality + stats), shrink
   splitting off a free tail, and realloc failure leaving the original block and
   stats untouched under a tight limit and with `SIZE_MAX`.
6. **Coalescing/reuse:** four adjacent blocks; freeing middle neighbours merges
   into one block with exact usable-byte accounting; first-fit returns the
   starting address of the merged block after splitting; all blocks freed
   coalesce into one block per chunk.
7. **Limit / OOM:** a 3 MiB limit yields exactly two chunks (1 MiB + 2 MiB),
   allocations fail gracefully with `ENOMEM` when next chunk/large mapping would
   exceed the limit, all existing data is verified intact, reuse works after
   freeing, a zero limit forbids mapping, and raising the limit restores large
   allocation.
8. **Chunk growth:** 52 x 60,000-byte allocations force `1 -> 2 -> 4 MiB`
   chunks; verifies `chunks == 3`, `chunk_bytes == 7 MiB`, data patterns,
   full free, and zeroed stats after `destroy`; `myalloc_check()` passes.
9. **Randomized fragmentation shadow test:** 40,000 operations over 256 slots
   with mixed allocation sizes (small, medium, 16 KiB, and >64 KiB large),
   random frees and reallocs, full-content pattern verification before every
   operation and of random slots periodically, plus `myalloc_check()` every
   4096 ops and at the end.
10. **Multithreaded stress:** 8 threads x 10,000 operations each with 48 local
    slots per thread, random alloc/realloc/free (sizes 1..2048 and periodic
    ~90 KiB large blocks), full pattern verification, atomic failure counter;
    afterwards `live_blocks == 0` and `myalloc_check()` passes.
11. **Fork-based safety tests:** child processes expect `SIGABRT` for small
    double free, large double free (tombstone cache), misaligned free, invalid
    stack pointer free, use-after-free in `usable_size`, and corruption at
    the block end detected on `free`; another child verifies `myalloc_check()`
    returns `-1` on the same end corruption (footer in release, canary in debug).
12. **Debug-only poison test (`MYALLOC_DEBUG`):** verifies freed bytes stay
    `0xDD` after reuse and pass `myalloc_check()`.

Measured on the development machine (`make test`, `make test-debug`,
`make test-san`):

| Command | Build | Result |
|---|---|---|
| `make test` | gcc `-O2 -g` release | All tests passed: **60,841 checks** |
| `make test-debug` | gcc `-O2 -g -DMYALLOC_DEBUG` | All tests passed: **60,846 checks** |
| `make test-san` | gcc `-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all` | release **60,841 checks**, debug **60,846 checks**, both pass with LeakSanitizer enabled (`ASAN_OPTIONS=detect_leaks=1:abort_on_error=1`, `UBSAN_OPTIONS=halt_on_error=1`) |

ASan/LeakSanitizer do not intercept the allocator's internal `mmap` memory (it
is not `malloc` memory), so the suite uses `myalloc_check()` plus debug
canaries/footers for internal corruption; the harness itself allocates from the
stack/static storage and uses no leaked heap memory. UBSan checks the allocator
and test code. The tests also run cleanly when compiled with the exact flags
from the Makefile.

The CI workflow (`.github/workflows/ci.yml`) runs `make`,
`./demo/myalloc_demo`, `make test`, `make test-debug`, `make test-san`, and
`make bench` on `ubuntu-latest`.

---

## Benchmarks vs glibc malloc

`bench/bench.c` compares `myalloc` with glibc `malloc/realloc/free` using
`clock_gettime(CLOCK_MONOTONIC)`. Each workload runs 1 warmup and 5 measured
repetitions; the reported number is the median of the 5 runs. "speedup" is
`glibc_time / myalloc_time`: **> 1.00x means myalloc is faster, < 1.00x means
myalloc is slower**. Operations are:

- **(a) fixed 64 B alloc+free x200,000:** allocate 200,000 64-byte blocks
  (touch first and last byte), then free them all. One op = one alloc+free pair.
- **(b) random mixed, 1024 live slots:** 1,000,000 steps; each step picks a slot
  from a fixed 1024-slot array, frees any occupant, and with 75% probability
  allocates a block of a random size from 8 B to 1024 B and touches it. One op
  = one random step.
- **(c) growing int array via realloc:** append 1,048,576 `int`s to a vector
  whose capacity doubles from 16 via `realloc` (crossing into large allocations
  above 64 KiB). One op = one appended element; timing covers realloc growth and
  writes; verification/free happen after the timer.
- **(d) 4 threads, 64 B batches:** 4 pthreads each perform 100 iterations of
  allocating a 1024-block batch of 64 B blocks, touching them, and freeing the
  batch (409,600 alloc+free pairs total). One op = one alloc+free pair across
  all threads, wall-clock time includes thread creation/join.

### Environment

- **OS:** Arch Linux, kernel `6.18.63-3-lts`, x86_64
- **CPU:** Intel(R) Core(TM) i7-10700KF @ 3.80 GHz, 8 cores / 16 logical CPUs
  (2 threads per core), max 5.1 GHz; power scaling enabled (92% at capture)
- **RAM:** 31 GiB total
- **Compiler:** gcc (GCC) 16.2.1 20260810
- **Flags:** library and benchmark at `-O2 -g`; timer `CLOCK_MONOTONIC`
- **Conditions:** single non-pinned process on a desktop system with other load;
  results are noisy. Across repeated invocations, single-thread fixed-size
  speedup ranged roughly 0.49x-0.87x, random 0.39x-0.42x, grow 0.17x-0.23x,
  and 4-thread 0.04x-0.05x.

### Results (one recorded run, median of 5)

```text
workload                           |  glibc ns/op |  myalloc ns/op |   glibc ops/s |  myalloc ops/s |  speedup
-----------------------------------+--------------+----------------+---------------+----------------+---------
(a) fixed 64 B alloc+free x200k    |        25.37 |          38.16 |      39409939 |       26203731 |     0.66x
(b) random mixed, 1024 live slots  |        17.02 |          42.03 |      58737162 |       23794283 |     0.41x
(c) growing int array via realloc  |         0.38 |           1.94 |    2617337324 |      514468595 |     0.20x
(d) 4 threads, 64 B batches        |        12.32 |         240.96 |      81173174 |        4150141 |     0.05x
```

| Workload | glibc ns/op | myalloc ns/op | glibc ops/s | myalloc ops/s | speedup |
|---|---:|---:|---:|---:|---:|
| (a) fixed 64 B alloc+free x200k | 25.37 | 38.16 | 39,409,939 | 26,203,731 | 0.66x |
| (b) random mixed, 1024 live slots | 17.02 | 42.03 | 58,737,162 | 23,794,283 | 0.41x |
| (c) growing int array via realloc | 0.38 | 1.94 | 2,617,337,324 | 514,468,595 | 0.20x |
| (d) 4 threads, 64 B batches | 12.32 | 240.96 | 81,173,174 | 4,150,141 | 0.05x |

### Honest commentary

**myalloc is slower than glibc in all four measured workloads.** That is
expected and worth stating plainly: glibc's malloc has years of tuning, per-thread
tcaches that avoid locks on the hot path, fine-grained bins, fastbins, and
`mremap`/`brk` optimisations not present here.

Why the gaps look the way they do:

- **(a) fixed-size single-threaded is the closest** (0.66x here, up to ~0.87x in
  another run). `myalloc` pays one mutex lock/unlock per alloc and free, scans a
  segregated bin, splits/coalesces with footer checks, and maintains stats
  counters. glibc's tcache serves these from a per-thread free list with almost
  no work. On the plus side, `myalloc`'s simple bump + exact split path and
  small metadata keep it within roughly 1.3-1.6x of glibc in its best case.
- **(b) random mixed sizes** exposes first-fit bin scanning and
  splitting/coalescing overhead (0.41x). glibc's tcache + smallbins handle
  mixed small sizes with fewer metadata touches.
- **(c) realloc-driven array growth** is slower (0.20x) because once the vector
  crosses 64 KiB, each doubling in `myalloc` allocates a fresh large `mmap`,
  copies, and unmaps the old mapping. glibc can often extend/move via `mremap`
  or reuse its heap, and benefits from avoiding page faults via warm heap pages.
- **(d) multithreaded** is dominated by the single global mutex (0.05x). Four
  threads serialise every alloc/free on one lock while glibc uses per-thread
  arenas/tcaches. This is the clearest architectural limitation of this
  implementation.

Where `myalloc` does add value is **not raw throughput**: it is a compact,
auditable implementation with integrated statistics, a hard byte limit,
`myalloc_check()`, deterministic OOM behavior, magic/footer/canary validation,
debug poisoning, and zero dependencies beyond libc/pthreads. Where a simple
allocator could plausibly stay competitive with glibc is single-threaded bulk
allocation on a fresh bump path or workloads that rarely touch libc's fast paths;
in the tested mixes, validation and lock overhead outweigh that.

The benchmark code and raw numbers are in `bench/bench.c`; rerun `make bench` to
reproduce on your machine (expect variance from CPU frequency scaling, cache
state, and background load).

---

## Trade-offs, limitations, and roadmap

### Trade-offs

- **Simplicity and safety over peak speed:** one global lock, one mutex per
  operation, explicit magic/footer checks on every free/realloc, stats counters
  on the hot path. The flip side is easy reasoning, reliable `myalloc_check()`,
  and a compact implementation (~1,300 lines in `src/myalloc.c`, comments
  included).
- **16-byte header + 8-byte footer overhead** (24 bytes, 40 in debug) is larger
  than glibc's minimum chunk overhead; minimum usable block is 24 bytes.
- **Generous alignment:** every block/payload is 16-byte aligned; there is no
  support for alignments above 16.
- **Chunk sizing:** fixed doubling policy (1 MiB -> 2 MiB -> 4 MiB cap); no
  runtime tuning API for chunk size.
- **Segregated free lists by power-of-two class with first-fit** are easy to
  verify but coarse compared to exact-size small bins; scans within a bin can
  be long in pathological fragmentation cases (though coalescing reduces this).

### Limitations

- **Single global mutex:** safe, but contentious under multithreading; no
  per-thread caches or arenas. (Performance, not correctness, limitation.)
- **No memory return to the OS except `myalloc_destroy()` and large frees:**
  empty arena chunks stay mapped; RSS does not shrink after freeing small blocks.
- **No coalescing with bump space, and no shrinking/trimming of arena chunks.**
- **Large allocations:**
  - `realloc` shrinking within the large regime does not unmap the tail; it
    keeps the mapping and usable size (documented in `realloc` semantics).
  - Grow/shrink crossing the 64 KiB threshold or growing beyond usable allocates
    + copies + frees; `mremap` is not used.
  - Double-free detection for large pointers is best-effort via the finite
    256x4 tombstone cache: a double free after many intervening large frees (or
    after the address range is reused) may fault or be reported as an invalid
    pointer rather than the clean double-free abort. Small-block double free is
    always detected via the retained header magic (unless debug poison overwrote
    it, in which case it is still a clean magic-mismatch abort).
- **Invalid-pointer robustness:** `myalloc_free`/`usable_size`/`realloc` probe
  memory at `ptr - 16` after an alignment check. A wild pointer or already
  unmapped large pointer can segfault instead of printing an abort diagnostic;
  clear aborts are guaranteed for aligned pointers whose header bytes are still
  mapped (stack/static memory with a bad magic aborts cleanly; arbitrary invalid
  addresses may crash).
- **Debug canary placement:** canary covers the end of usable memory, not the
  exact requested end; overruns inside the alignment slack are not detected.
  Canaries only exist in `-DMYALLOC_DEBUG` builds, and canary checks cost extra
  time.
- **`myalloc_check()` assumes mapped metadata is readable:** if a corrupted
  free-list link points outside mapped chunks, the check itself could fault
  before reporting `-1`. It validates all detectable structural inconsistencies
  otherwise.
- **`myalloc_destroy()` invalidates everything** and resets configuration;
  outstanding pointers must not be used afterwards.
- **Platform:** relies on `mmap(MAP_ANONYMOUS)`, `pthread`, POSIX `sysconf`;
  no Windows support. `myalloc_check()` and benchmarks use `sysconf` page size
  dynamically, while chunk sizes assume typical page sizes dividing 1 MiB (true
  on x86-64/ARM64 Linux with 4 KiB/64 KiB pages).
- **No `aligned_alloc`/`posix_memalign`**, no `reallocarray`, no C++ overrides,
  no `fork`-handler reset (tests fork only from single-threaded state), no
  `malloc_trim` equivalent.

### Roadmap ideas

- Per-thread caches (tcache-style) or thread-local arenas, plus lock striping,
  to fix multithread contention.
- Exact-size small bins and better first-fit/best-fit heuristics; optional
  address-ordered free lists to speed coalescing.
- `mremap` for large `realloc`, arena trimming/`madvise(MADV_DONTNEED)` for
  empty chunks, and chunk size configuration.
- `posix_memalign`/`aligned_alloc` support with over-aligned blocks.
- Richer debug checks (guard pages for large blocks, requested-size canaries,
  allocation site tracking) and a standalone fuzz harness target.
- `myalloc_check_walk()` callback API for dumping live blocks/statistics.

---

## License

MIT License

Copyright (c) 2026 rotr1926-boop

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
