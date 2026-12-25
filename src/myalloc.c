/*
 * myalloc - a small mmap-backed allocator: bump carving + segregated free
 * lists + boundary-tag coalescing, with dedicated mmap blocks for large
 * requests and optional debug canaries.
 *
 * See README.md for the design overview.
 */

#include "myalloc.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* Constants and layouts                                              */
/* ------------------------------------------------------------------ */

#define FLAG_ALLOC ((size_t)1)
#define FLAG_LARGE ((size_t)2)
#define FLAG_FENCE ((size_t)4)
#define FLAG_MASK ((size_t)15)

#define NBINS 64

#define BLOCK_MAGIC_ALLOC UINT64_C(0x6d79616c6c6f6331) /* "myalloc1" */
#define BLOCK_MAGIC_FREE UINT64_C(0x6d79616c6c6f6631)  /* "myalof1" */
#define BLOCK_MAGIC_LARGE UINT64_C(0x6d79616c6c6f6c31) /* "myalol1" */
#define BLOCK_MAGIC_FENCE UINT64_C(0x6d79616c6c6f6632) /* "myalof2" */
#define CHUNK_MAGIC UINT64_C(0x6d79616c6c6f636b)       /* "myallock" */

#ifdef MYALLOC_DEBUG
#define CANARY_BYTES ((size_t)16)
#define CANARY_WORD UINT64_C(0xdeadbeefcafebabe)
#define POISON_BYTE ((unsigned char)0xdd)
#else
#define CANARY_BYTES ((size_t)0)
#endif

typedef struct BlockHeader {
    size_t size_flags; /* total block size (multiple of 16) | flags */
    uint64_t magic;
} BlockHeader;

/*
 * Chunk layout (one mmap region, page aligned):
 *
 *   +--------------------+  <- chunk base (page aligned)
 *   | Chunk header (64)  |
 *   |  ...               |
 *   |  leading_zero (0)  |  <- at offset 56: "footer" before first block
 *   +--------------------+  <- data_start = chunk + 64 (16-byte aligned)
 *   | block ...          |
 *   | block ...          |
 *   |  (bump area)       |
 *   +--------------------+
 *   | fencepost (16)     |  <- chunk + size - 16 (ALLOC | FENCE, size 16)
 *   +--------------------+  <- chunk + size
 */
typedef struct Chunk {
    uint64_t magic;
    struct Chunk *prev;
    struct Chunk *next;
    char *bump;          /* next virgin byte */
    char *end;           /* address of trailing fencepost header */
    size_t size;         /* mmap length in bytes */
    size_t reserved;
    size_t leading_zero; /* must remain 0; acts as footer before first block */
} Chunk;

/*
 * Large allocation layout (one mmap region, page aligned):
 *
 *   +--------------------+  <- map base (page aligned)
 *   | LargeMeta (32)     |  live list links, map_size, usable
 *   | BlockHeader (16)   |  payload is at map base + 48 (16-byte aligned)
 *   | payload (usable)   |
 *   | canary (16, debug) |
 *   | padding to page    |
 *   +--------------------+
 */
typedef struct LargeMeta {
    struct LargeMeta *prev;
    struct LargeMeta *next;
    size_t map_size;
    size_t usable;
} LargeMeta;

_Static_assert(sizeof(BlockHeader) == 16, "BlockHeader must be 16 bytes");
_Static_assert(sizeof(Chunk) == 64, "Chunk header must be 64 bytes");
_Static_assert(sizeof(LargeMeta) == 32, "LargeMeta must be 32 bytes");
_Static_assert(offsetof(Chunk, leading_zero) == sizeof(Chunk) - sizeof(size_t),
               "leading_zero must sit just before the first block");

/* Total per-block bookkeeping for arena blocks: header + footer + canary. */
#define SMALL_OVERHEAD (sizeof(BlockHeader) + sizeof(size_t) + CANARY_BYTES)
#define MIN_BLOCK_SIZE (((SMALL_OVERHEAD + 16u + 15u) / 16u) * 16u)
#define LARGE_HDR_BYTES (sizeof(LargeMeta) + sizeof(BlockHeader))

/* ------------------------------------------------------------------ */
/* Allocator state                                                    */
/* ------------------------------------------------------------------ */

typedef struct AllocatorState {
    Chunk *chunks_head;
    Chunk *chunks_tail;
    LargeMeta *large_head;
    BlockHeader *bins[NBINS];
    size_t next_chunk_size;
    size_t limit_bytes;
    size_t mapped_bytes;
    size_t chunk_bytes;
    size_t large_bytes;
    size_t used_bytes;   /* usable bytes in live allocations (arena + large) */
    size_t free_bytes;   /* usable bytes on arena free lists */
    size_t chunks_count;
    size_t large_count;
    size_t used_blocks;
    size_t free_blocks;
} AllocatorState;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static AllocatorState g_state = {
    .next_chunk_size = MYALLOC_CHUNK_INITIAL,
    .limit_bytes = SIZE_MAX,
};
static size_t g_page_size = 0;

/*
 * Small direct-mapped tombstone cache for recently freed large mappings.
 * Freed large blocks are unmapped, so probing their stale header would
 * fault; this cache lets free/realloc/usable_size report a double free of a
 * recently freed large block cleanly instead. Entries are cleared whenever
 * new memory is mapped over the same address range (or on destroy).
 */
#define LARGE_TOMBSTONE_BUCKETS 256u
#define LARGE_TOMBSTONE_WAYS 4u
static uintptr_t g_freed_large[LARGE_TOMBSTONE_BUCKETS][LARGE_TOMBSTONE_WAYS];

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

static _Noreturn void fail_abort(const char *what)
{
    fprintf(stderr, "myalloc: fatal: %s\n", what);
    abort();
}

static int align_up_checked(size_t value, size_t align, size_t *out)
{
    if (value > SIZE_MAX - (align - 1)) {
        return 0;
    }
    *out = (value + (align - 1)) & ~(align - 1);
    return 1;
}

static size_t page_size_locked(void)
{
    if (g_page_size == 0) {
        long ps = sysconf(_SC_PAGESIZE);
        g_page_size = (ps > 0) ? (size_t)ps : (size_t)4096;
    }
    return g_page_size;
}

static inline size_t tombstone_bucket(const void *ptr)
{
    uint64_t x = (uint64_t)(uintptr_t)ptr;
    x ^= x >> 33;
    x *= UINT64_C(0x9e3779b97f4a7c15);
    x ^= x >> 29;
    return (size_t)(x & (LARGE_TOMBSTONE_BUCKETS - 1u));
}

static int tombstone_has(const void *ptr)
{
    uintptr_t addr = (uintptr_t)ptr;
    size_t bucket = tombstone_bucket(ptr);
    for (size_t i = 0; i < LARGE_TOMBSTONE_WAYS; i++) {
        if (g_freed_large[bucket][i] == addr) {
            return 1;
        }
    }
    return 0;
}

static void tombstone_add(const void *ptr)
{
    uintptr_t addr = (uintptr_t)ptr;
    size_t bucket = tombstone_bucket(ptr);
    for (size_t i = LARGE_TOMBSTONE_WAYS - 1; i > 0; i--) {
        g_freed_large[bucket][i] = g_freed_large[bucket][i - 1];
    }
    g_freed_large[bucket][0] = addr;
}

static void tombstone_clear_range(const void *base, size_t len)
{
    uintptr_t start = (uintptr_t)base;
    uintptr_t end = start + len;
    for (size_t b = 0; b < LARGE_TOMBSTONE_BUCKETS; b++) {
        for (size_t i = 0; i < LARGE_TOMBSTONE_WAYS; i++) {
            uintptr_t a = g_freed_large[b][i];
            if (a != 0 && a >= start && a < end) {
                g_freed_large[b][i] = 0;
            }
        }
    }
}

static inline size_t block_size(const BlockHeader *b)
{
    return b->size_flags & ~FLAG_MASK;
}

static inline size_t block_flags(const BlockHeader *b)
{
    return b->size_flags & FLAG_MASK;
}

static inline void *block_payload(BlockHeader *b)
{
    return (void *)((char *)b + sizeof(BlockHeader));
}

static inline size_t *block_footer_ptr(BlockHeader *b)
{
    return (size_t *)((char *)b + block_size(b) - sizeof(size_t));
}

static inline void block_write_footer(BlockHeader *b)
{
    *block_footer_ptr(b) = b->size_flags;
}

static inline size_t block_usable(size_t size)
{
    return size - SMALL_OVERHEAD;
}

static inline size_t prev_footer_value(const BlockHeader *b)
{
    size_t v;
    memcpy(&v, (const char *)b - sizeof(size_t), sizeof(v));
    return v;
}

static inline void block_init(BlockHeader *b, size_t size, size_t flags, uint64_t magic)
{
    b->size_flags = size | flags;
    b->magic = magic;
    block_write_footer(b);
}

static inline void canary_write(char *payload, size_t usable)
{
#ifdef MYALLOC_DEBUG
    uint64_t w = CANARY_WORD;
    memcpy(payload + usable, &w, sizeof(w));
    memcpy(payload + usable + sizeof(w), &w, sizeof(w));
#else
    (void)payload;
    (void)usable;
#endif
}

static inline int canary_ok(const char *payload, size_t usable)
{
#ifdef MYALLOC_DEBUG
    uint64_t w = CANARY_WORD;
    uint64_t a;
    uint64_t b;
    memcpy(&a, payload + usable, sizeof(a));
    memcpy(&b, payload + usable + sizeof(w), sizeof(b));
    return a == w && b == w;
#else
    (void)payload;
    (void)usable;
    return 1;
#endif
}

static void poison_free_block(BlockHeader *b)
{
#ifdef MYALLOC_DEBUG
    char *p = (char *)block_payload(b);
    size_t usable = block_usable(block_size(b));
    memset(p + 16, POISON_BYTE, usable - 16);
    memset(p + usable, POISON_BYTE, CANARY_BYTES);
#else
    (void)b;
#endif
}

/* ------------------------------------------------------------------ */
/* Segregated free lists                                              */
/* ------------------------------------------------------------------ */

static inline int bin_index(size_t size)
{
    return 63 - __builtin_clzll((unsigned long long)size);
}

static inline BlockHeader **free_next_slot(BlockHeader *b)
{
    return (BlockHeader **)block_payload(b);
}

static inline BlockHeader **free_prev_slot(BlockHeader *b)
{
    return (BlockHeader **)((char *)block_payload(b) + sizeof(BlockHeader *));
}

static inline BlockHeader *free_next(BlockHeader *b)
{
    return *free_next_slot(b);
}

static inline BlockHeader *free_prev(BlockHeader *b)
{
    return *free_prev_slot(b);
}

static void bin_insert(BlockHeader *b)
{
    int idx = bin_index(block_size(b));
    BlockHeader *head = g_state.bins[idx];
    *free_prev_slot(b) = NULL;
    *free_next_slot(b) = head;
    if (head != NULL) {
        *free_prev_slot(head) = b;
    }
    g_state.bins[idx] = b;
    g_state.free_bytes += block_usable(block_size(b));
    g_state.free_blocks++;
}

static void bin_remove(BlockHeader *b)
{
    int idx = bin_index(block_size(b));
    BlockHeader *prev = free_prev(b);
    BlockHeader *next = free_next(b);

    if (prev != NULL) {
        *free_next_slot(prev) = next;
    } else {
        g_state.bins[idx] = next;
    }
    if (next != NULL) {
        *free_prev_slot(next) = prev;
    }
    *free_next_slot(b) = NULL;
    *free_prev_slot(b) = NULL;
    g_state.free_bytes -= block_usable(block_size(b));
    g_state.free_blocks--;
}

/*
 * Insert free block `b` into the appropriate bin, first coalescing with a
 * free successor and/or predecessor. `b` must already have a valid free
 * header (flags 0, magic FREE) and footer describing its current size.
 */
static void free_list_insert_coalesced(BlockHeader *b)
{
    size_t total = block_size(b);
    BlockHeader *next = (BlockHeader *)((char *)b + total);
    size_t next_flags = block_flags(next);

    /* Virgin bump space reads as zeroed bytes, so require the free magic
     * (not just clear ALLOC/FENCE flags) before treating `next` as a block. */
    if ((next_flags & (FLAG_ALLOC | FLAG_FENCE)) == 0 &&
        next->magic == BLOCK_MAGIC_FREE) {
        size_t next_size = block_size(next);
        bin_remove(next);
        total += next_size;
    }

    size_t prev_size = prev_footer_value(b) & ~FLAG_MASK;
    if (prev_size != 0) {
        BlockHeader *prev = (BlockHeader *)((char *)b - prev_size);
        if ((block_flags(prev) & FLAG_ALLOC) == 0) {
            bin_remove(prev);
            b = prev;
            total += prev_size;
        }
    }

    block_init(b, total, 0, BLOCK_MAGIC_FREE);
    poison_free_block(b);
    bin_insert(b);
}

/* ------------------------------------------------------------------ */
/* Chunks                                                             */
/* ------------------------------------------------------------------ */

static int ensure_chunk_locked(void)
{
    size_t page = page_size_locked();
    size_t size = g_state.next_chunk_size;
    if (size < page) {
        size = page;
    }
    size_t min_size = sizeof(Chunk) + 2 * MIN_BLOCK_SIZE + sizeof(BlockHeader);
    if (size < min_size) {
        if (!align_up_checked(min_size, page, &size)) {
            errno = ENOMEM;
            return 0;
        }
    }

    if (size > g_state.limit_bytes ||
        g_state.mapped_bytes > g_state.limit_bytes - size) {
        errno = ENOMEM;
        return 0;
    }

    void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        errno = ENOMEM;
        return 0;
    }
    tombstone_clear_range(mem, size);

    Chunk *c = (Chunk *)mem;
    c->magic = CHUNK_MAGIC;
    c->prev = g_state.chunks_tail;
    c->next = NULL;
    c->size = size;
    c->reserved = 0;
    c->leading_zero = 0;
    c->bump = (char *)mem + sizeof(Chunk);
    c->end = (char *)mem + size - sizeof(BlockHeader);

    BlockHeader *fence = (BlockHeader *)c->end;
    fence->size_flags = sizeof(BlockHeader) | FLAG_ALLOC | FLAG_FENCE;
    fence->magic = BLOCK_MAGIC_FENCE;

    if (g_state.chunks_tail != NULL) {
        g_state.chunks_tail->next = c;
    } else {
        g_state.chunks_head = c;
    }
    g_state.chunks_tail = c;
    g_state.chunks_count++;
    g_state.chunk_bytes += size;
    g_state.mapped_bytes += size;

    if (g_state.next_chunk_size < MYALLOC_CHUNK_MAX) {
        size_t doubled = g_state.next_chunk_size * 2;
        g_state.next_chunk_size = (doubled > MYALLOC_CHUNK_MAX) ? MYALLOC_CHUNK_MAX : doubled;
    }
    return 1;
}

static void *carve_locked(size_t need)
{
    Chunk *c = g_state.chunks_tail;
    if (c == NULL || (size_t)(c->end - c->bump) < need) {
        if (!ensure_chunk_locked()) {
            return NULL;
        }
        c = g_state.chunks_tail;
        if ((size_t)(c->end - c->bump) < need) {
            errno = ENOMEM;
            return NULL;
        }
    }

    BlockHeader *b = (BlockHeader *)c->bump;
    c->bump += need;
    block_init(b, need, FLAG_ALLOC, BLOCK_MAGIC_ALLOC);
    char *p = (char *)block_payload(b);
    size_t usable = block_usable(need);
    canary_write(p, usable);
    g_state.used_bytes += usable;
    g_state.used_blocks++;
    return p;
}

/* ------------------------------------------------------------------ */
/* Allocation internals (lock held)                                   */
/* ------------------------------------------------------------------ */

static int small_block_size_locked(size_t req, size_t *out)
{
    size_t size;

    if (req > SIZE_MAX - SMALL_OVERHEAD) {
        return 0;
    }
    if (!align_up_checked(req + SMALL_OVERHEAD, MYALLOC_ALIGNMENT, &size)) {
        return 0;
    }
    if (size < MIN_BLOCK_SIZE) {
        size = MIN_BLOCK_SIZE;
    }
    *out = size;
    return 1;
}

static void *small_alloc_locked(size_t req)
{
    size_t need;
    if (!small_block_size_locked(req, &need)) {
        errno = ENOMEM;
        return NULL;
    }

    int start = bin_index(need);
    for (int i = start; i < NBINS; i++) {
        BlockHeader *b = g_state.bins[i];
        while (b != NULL) {
            size_t bsize = block_size(b);
            if (bsize >= need) {
                bin_remove(b);
                size_t alloc_size;
                if (bsize - need >= MIN_BLOCK_SIZE) {
                    BlockHeader *rem = (BlockHeader *)((char *)b + need);
                    block_init(rem, bsize - need, 0, BLOCK_MAGIC_FREE);
                    bin_insert(rem);
                    alloc_size = need;
                } else {
                    alloc_size = bsize;
                }
                block_init(b, alloc_size, FLAG_ALLOC, BLOCK_MAGIC_ALLOC);
                char *p = (char *)block_payload(b);
                canary_write(p, block_usable(alloc_size));
                g_state.used_bytes += block_usable(alloc_size);
                g_state.used_blocks++;
                return p;
            }
            b = free_next(b);
        }
    }

    return carve_locked(need);
}

static void *large_alloc_locked(size_t req)
{
    size_t usable;
    size_t total;
    size_t map_size;
    size_t page = page_size_locked();

    if (!align_up_checked(req, MYALLOC_ALIGNMENT, &usable)) {
        errno = ENOMEM;
        return NULL;
    }
    if (usable > SIZE_MAX - LARGE_HDR_BYTES - CANARY_BYTES) {
        errno = ENOMEM;
        return NULL;
    }
    total = LARGE_HDR_BYTES + usable + CANARY_BYTES;
    if (!align_up_checked(total, page, &map_size)) {
        errno = ENOMEM;
        return NULL;
    }
    if (map_size > g_state.limit_bytes ||
        g_state.mapped_bytes > g_state.limit_bytes - map_size) {
        errno = ENOMEM;
        return NULL;
    }

    void *mem = mmap(NULL, map_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        errno = ENOMEM;
        return NULL;
    }
    tombstone_clear_range(mem, map_size);

    LargeMeta *meta = (LargeMeta *)mem;
    BlockHeader *hdr = (BlockHeader *)((char *)mem + sizeof(LargeMeta));

    meta->prev = NULL;
    meta->next = g_state.large_head;
    if (g_state.large_head != NULL) {
        g_state.large_head->prev = meta;
    }
    g_state.large_head = meta;
    meta->map_size = map_size;
    meta->usable = usable;

    hdr->size_flags = usable | FLAG_ALLOC | FLAG_LARGE;
    hdr->magic = BLOCK_MAGIC_LARGE;

    char *p = (char *)mem + LARGE_HDR_BYTES;
    canary_write(p, usable);

    g_state.used_bytes += usable;
    g_state.used_blocks++;
    g_state.large_count++;
    g_state.large_bytes += map_size;
    g_state.mapped_bytes += map_size;
    return p;
}

static void *alloc_locked(size_t req)
{
    if (req > MYALLOC_LARGE_THRESHOLD) {
        return large_alloc_locked(req);
    }
    return small_alloc_locked(req);
}

static size_t usable_ptr_locked(const void *ptr)
{
    const BlockHeader *hdr =
        (const BlockHeader *)((const char *)ptr - sizeof(BlockHeader));
    if (hdr->magic == BLOCK_MAGIC_LARGE) {
        const LargeMeta *meta =
            (const LargeMeta *)((const char *)hdr - sizeof(LargeMeta));
        return meta->usable;
    }
    return block_usable(block_size(hdr));
}

/* ------------------------------------------------------------------ */
/* Validation                                                         */
/* ------------------------------------------------------------------ */

static BlockHeader *validate_small_alloc_locked(const void *ptr)
{
    if (((uintptr_t)ptr % MYALLOC_ALIGNMENT) != 0) {
        fail_abort("misaligned or invalid pointer");
    }
    BlockHeader *hdr = (BlockHeader *)((char *)ptr - sizeof(BlockHeader));
    if (hdr->magic == BLOCK_MAGIC_FREE) {
        fail_abort("double free detected");
    }
    if (hdr->magic != BLOCK_MAGIC_ALLOC) {
        fail_abort("invalid pointer or corrupted block header (bad magic)");
    }
    if ((block_flags(hdr) & (FLAG_ALLOC | FLAG_LARGE | FLAG_FENCE)) != FLAG_ALLOC) {
        fail_abort("corrupted block flags");
    }
    size_t sz = block_size(hdr);
    if (sz < MIN_BLOCK_SIZE || (sz % MYALLOC_ALIGNMENT) != 0) {
        fail_abort("corrupted block size");
    }
    if (*block_footer_ptr(hdr) != hdr->size_flags) {
        fail_abort("block footer mismatch (overflow or corruption)");
    }
    if (!canary_ok((const char *)block_payload(hdr), block_usable(sz))) {
        fail_abort("canary corrupted (buffer overflow)");
    }
    return hdr;
}

static LargeMeta *large_find_locked(const void *ptr)
{
    for (LargeMeta *m = g_state.large_head; m != NULL; m = m->next) {
        if ((const char *)m + LARGE_HDR_BYTES == (const char *)ptr) {
            return m;
        }
    }
    return NULL;
}

static LargeMeta *validate_large_alloc_locked(const void *ptr)
{
    if (((uintptr_t)ptr % MYALLOC_ALIGNMENT) != 0) {
        fail_abort("misaligned or invalid pointer");
    }
    LargeMeta *m = large_find_locked(ptr);
    if (m == NULL) {
        fail_abort("invalid or double-freed large pointer");
    }
    BlockHeader *hdr = (BlockHeader *)((char *)m + sizeof(LargeMeta));
    if (hdr->magic != BLOCK_MAGIC_LARGE) {
        fail_abort("corrupted large block header (bad magic)");
    }
    if ((block_flags(hdr) & (FLAG_ALLOC | FLAG_LARGE)) != (FLAG_ALLOC | FLAG_LARGE)) {
        fail_abort("corrupted large block flags");
    }
    if (block_size(hdr) != m->usable) {
        fail_abort("corrupted large block size");
    }
    if (!canary_ok((const char *)ptr, m->usable)) {
        fail_abort("canary corrupted (large block overflow)");
    }
    return m;
}

/* ------------------------------------------------------------------ */
/* Free / realloc internals (lock held)                               */
/* ------------------------------------------------------------------ */

static void free_locked(void *ptr)
{
    if (ptr == NULL) {
        return;
    }
    if (((uintptr_t)ptr % MYALLOC_ALIGNMENT) != 0) {
        fail_abort("misaligned or invalid pointer passed to myalloc_free");
    }
    if (tombstone_has(ptr)) {
        fail_abort("double free of large allocation detected");
    }

    BlockHeader *probe = (BlockHeader *)((char *)ptr - sizeof(BlockHeader));
    if (probe->magic == BLOCK_MAGIC_LARGE) {
        LargeMeta *m = validate_large_alloc_locked(ptr);
#ifdef MYALLOC_DEBUG
        memset(ptr, POISON_BYTE, m->usable + CANARY_BYTES);
#endif
        if (m->prev != NULL) {
            m->prev->next = m->next;
        } else {
            g_state.large_head = m->next;
        }
        if (m->next != NULL) {
            m->next->prev = m->prev;
        }
        g_state.used_bytes -= m->usable;
        g_state.used_blocks--;
        g_state.large_count--;
        g_state.large_bytes -= m->map_size;
        g_state.mapped_bytes -= m->map_size;
        if (munmap(m, m->map_size) != 0) {
            fail_abort("munmap failed while freeing large allocation");
        }
        tombstone_add(ptr);
        return;
    }

    BlockHeader *b = validate_small_alloc_locked(ptr);
    size_t sz = block_size(b);
    g_state.used_bytes -= block_usable(sz);
    g_state.used_blocks--;
    block_init(b, sz, 0, BLOCK_MAGIC_FREE);
    free_list_insert_coalesced(b);
}

static void *realloc_locked(void *ptr, size_t req)
{
    if (ptr == NULL) {
        return alloc_locked(req);
    }
    if (req == 0) {
        free_locked(ptr);
        return NULL;
    }
    if (((uintptr_t)ptr % MYALLOC_ALIGNMENT) != 0) {
        fail_abort("misaligned or invalid pointer passed to myalloc_realloc");
    }
    if (tombstone_has(ptr)) {
        fail_abort("double free or use-after-free of large allocation detected in realloc");
    }

    BlockHeader *probe = (BlockHeader *)((char *)ptr - sizeof(BlockHeader));
    if (probe->magic == BLOCK_MAGIC_LARGE) {
        LargeMeta *m = validate_large_alloc_locked(ptr);
        if (req > MYALLOC_LARGE_THRESHOLD) {
            if (req <= m->usable) {
                return ptr; /* already large enough; keep mapping in place */
            }
            void *newp = large_alloc_locked(req);
            if (newp == NULL) {
                return NULL;
            }
            memcpy(newp, ptr, m->usable);
            free_locked(ptr);
            return newp;
        }
        /* Shrink from a large mapping into an arena block. */
        void *newp = small_alloc_locked(req);
        if (newp == NULL) {
            return NULL;
        }
        size_t new_usable = usable_ptr_locked(newp);
        size_t copy = (m->usable < new_usable) ? m->usable : new_usable;
        memcpy(newp, ptr, copy);
        free_locked(ptr);
        return newp;
    }

    BlockHeader *hdr = validate_small_alloc_locked(ptr);
    size_t old_size = block_size(hdr);
    size_t old_usable = block_usable(old_size);

    if (req > MYALLOC_LARGE_THRESHOLD) {
        void *newp = large_alloc_locked(req);
        if (newp == NULL) {
            return NULL;
        }
        size_t new_usable = usable_ptr_locked(newp);
        size_t copy = (old_usable < new_usable) ? old_usable : new_usable;
        memcpy(newp, ptr, copy);
        free_locked(ptr);
        return newp;
    }

    size_t need;
    if (!small_block_size_locked(req, &need)) {
        errno = ENOMEM;
        return NULL;
    }

    if (need <= old_size) {
        /* Shrink: split off and free the tail when it is large enough. */
        if (old_size - need >= MIN_BLOCK_SIZE) {
            size_t tail_size = old_size - need;
            BlockHeader *tail = (BlockHeader *)((char *)hdr + need);

            g_state.used_bytes -= old_usable;
            g_state.used_bytes += block_usable(need);
            block_init(hdr, need, FLAG_ALLOC, BLOCK_MAGIC_ALLOC);
            canary_write((char *)block_payload(hdr), block_usable(need));
            block_init(tail, tail_size, 0, BLOCK_MAGIC_FREE);
            free_list_insert_coalesced(tail);
        }
        return ptr;
    }

    /* Grow: merge with the next block when it is free and large enough. */
    BlockHeader *next = (BlockHeader *)((char *)hdr + old_size);
    size_t next_flags = block_flags(next);
    if ((next_flags & (FLAG_ALLOC | FLAG_FENCE)) == 0 &&
        next->magic == BLOCK_MAGIC_FREE) {
        size_t next_size = block_size(next);
        size_t total = old_size + next_size;
        if (total >= need) {
            bin_remove(next);
            g_state.used_bytes -= old_usable;
            if (total - need >= MIN_BLOCK_SIZE) {
                size_t tail_size = total - need;
                BlockHeader *tail = (BlockHeader *)((char *)hdr + need);

                g_state.used_bytes += block_usable(need);
                block_init(hdr, need, FLAG_ALLOC, BLOCK_MAGIC_ALLOC);
                canary_write((char *)block_payload(hdr), block_usable(need));
                block_init(tail, tail_size, 0, BLOCK_MAGIC_FREE);
                free_list_insert_coalesced(tail);
            } else {
                g_state.used_bytes += block_usable(total);
                block_init(hdr, total, FLAG_ALLOC, BLOCK_MAGIC_ALLOC);
                canary_write((char *)block_payload(hdr), block_usable(total));
            }
            return ptr;
        }
    }

    /* Fallback: allocate a new block, copy, free the old block. */
    void *newp = alloc_locked(req);
    if (newp == NULL) {
        return NULL;
    }
    size_t new_usable = usable_ptr_locked(newp);
    size_t copy = (old_usable < new_usable) ? old_usable : new_usable;
    memcpy(newp, ptr, copy);
    free_locked(ptr);
    return newp;
}

/* ------------------------------------------------------------------ */
/* Public API                                                         */
/* ------------------------------------------------------------------ */

void *myalloc_alloc(size_t size)
{
    pthread_mutex_lock(&g_lock);
    void *p = alloc_locked(size);
    int saved_errno = errno;
    pthread_mutex_unlock(&g_lock);
    errno = saved_errno;
    return p;
}

void *myalloc_calloc(size_t nmemb, size_t size)
{
    if (nmemb != 0 && size > SIZE_MAX / nmemb) {
        errno = ENOMEM;
        return NULL;
    }
    size_t total = nmemb * size;

    pthread_mutex_lock(&g_lock);
    void *p = alloc_locked(total);
    size_t usable = (p != NULL) ? usable_ptr_locked(p) : 0;
    int saved_errno = errno;
    pthread_mutex_unlock(&g_lock);

    if (p != NULL) {
        memset(p, 0, usable);
    }
    errno = saved_errno;
    return p;
}

void *myalloc_realloc(void *ptr, size_t size)
{
    pthread_mutex_lock(&g_lock);
    void *p = realloc_locked(ptr, size);
    int saved_errno = errno;
    pthread_mutex_unlock(&g_lock);
    errno = saved_errno;
    return p;
}

void myalloc_free(void *ptr)
{
    if (ptr == NULL) {
        return;
    }
    pthread_mutex_lock(&g_lock);
    free_locked(ptr);
    pthread_mutex_unlock(&g_lock);
}

size_t myalloc_usable_size(const void *ptr)
{
    if (ptr == NULL) {
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    if (((uintptr_t)ptr % MYALLOC_ALIGNMENT) != 0) {
        fail_abort("misaligned or invalid pointer passed to myalloc_usable_size");
    }
    if (tombstone_has(ptr)) {
        fail_abort("double free or use-after-free of large allocation detected in myalloc_usable_size");
    }
    const BlockHeader *hdr =
        (const BlockHeader *)((const char *)ptr - sizeof(BlockHeader));
    size_t result = 0;
    if (hdr->magic == BLOCK_MAGIC_LARGE) {
        if ((block_flags(hdr) & (FLAG_ALLOC | FLAG_LARGE)) != (FLAG_ALLOC | FLAG_LARGE)) {
            fail_abort("corrupted large block header passed to myalloc_usable_size");
        }
        const LargeMeta *meta =
            (const LargeMeta *)((const char *)hdr - sizeof(LargeMeta));
        if (block_size(hdr) != meta->usable) {
            fail_abort("corrupted large block size passed to myalloc_usable_size");
        }
        result = meta->usable;
    } else if (hdr->magic == BLOCK_MAGIC_ALLOC) {
        size_t sz = block_size(hdr);
        if ((block_flags(hdr) & (FLAG_ALLOC | FLAG_LARGE | FLAG_FENCE)) != FLAG_ALLOC ||
            sz < MIN_BLOCK_SIZE || (sz % MYALLOC_ALIGNMENT) != 0) {
            fail_abort("corrupted block header passed to myalloc_usable_size");
        }
        if (*block_footer_ptr((BlockHeader *)hdr) != hdr->size_flags) {
            fail_abort("block footer mismatch in myalloc_usable_size");
        }
        result = block_usable(sz);
    } else if (hdr->magic == BLOCK_MAGIC_FREE) {
        fail_abort("double free or use-after-free detected in myalloc_usable_size");
    } else {
        fail_abort("invalid pointer passed to myalloc_usable_size");
    }
    pthread_mutex_unlock(&g_lock);
    return result;
}

void myalloc_set_limit(size_t limit_bytes)
{
    pthread_mutex_lock(&g_lock);
    g_state.limit_bytes = limit_bytes;
    pthread_mutex_unlock(&g_lock);
}

void myalloc_destroy(void)
{
    pthread_mutex_lock(&g_lock);

    Chunk *c = g_state.chunks_head;
    while (c != NULL) {
        Chunk *next = c->next;
        munmap(c, c->size);
        c = next;
    }
    LargeMeta *m = g_state.large_head;
    while (m != NULL) {
        LargeMeta *next = m->next;
        munmap(m, m->map_size);
        m = next;
    }
    memset(&g_state, 0, sizeof(g_state));
    memset(g_freed_large, 0, sizeof(g_freed_large));
    g_state.next_chunk_size = MYALLOC_CHUNK_INITIAL;
    g_state.limit_bytes = SIZE_MAX;

    pthread_mutex_unlock(&g_lock);
}

void myalloc_stats(myalloc_stats_t *out)
{
    if (out == NULL) {
        return;
    }
    pthread_mutex_lock(&g_lock);

    myalloc_stats_t st;
    memset(&st, 0, sizeof(st));
    st.chunks = g_state.chunks_count;
    st.chunk_bytes = g_state.chunk_bytes;
    st.large_blocks = g_state.large_count;
    st.large_bytes = g_state.large_bytes;
    st.mapped_bytes = g_state.mapped_bytes;
    st.allocated_bytes = g_state.used_bytes;
    st.free_bytes = g_state.free_bytes;
    st.live_blocks = g_state.used_blocks;
    st.free_blocks = g_state.free_blocks;

    size_t bump = 0;
    for (Chunk *c = g_state.chunks_head; c != NULL; c = c->next) {
        bump += (size_t)(c->end - c->bump);
    }
    st.bump_bytes = bump;

    size_t largest_size = 0;
    for (int i = 0; i < NBINS; i++) {
        for (BlockHeader *b = g_state.bins[i]; b != NULL; b = free_next(b)) {
            size_t sz = block_size(b);
            if (sz > largest_size) {
                largest_size = sz;
            }
        }
    }
    st.largest_free_block = (largest_size != 0) ? block_usable(largest_size) : 0;

    *out = st;
    pthread_mutex_unlock(&g_lock);
}

static void check_fail(int *ok, const char *msg, const void *addr)
{
    *ok = 0;
    if (addr != NULL) {
        fprintf(stderr, "myalloc_check: FAIL: %s (at %p)\n", msg, addr);
    } else {
        fprintf(stderr, "myalloc_check: FAIL: %s\n", msg);
    }
}

int myalloc_check(void)
{
    int ok = 1;
    pthread_mutex_lock(&g_lock);

    size_t walk_chunks = 0;
    size_t walk_chunk_bytes = 0;
    size_t walk_used_blocks = 0;
    size_t walk_used_bytes = 0;
    size_t walk_free_blocks = 0;
    size_t walk_free_bytes = 0;
    size_t walk_largest_free = 0;
    size_t page = page_size_locked();

    Chunk *prev_c = NULL;
    for (Chunk *c = g_state.chunks_head; c != NULL && ok; c = c->next) {
        walk_chunks++;
        if (c->magic != CHUNK_MAGIC) {
            check_fail(&ok, "bad chunk magic", c);
            break;
        }
        if (c->prev != prev_c) {
            check_fail(&ok, "chunk prev link broken", c);
        }
        prev_c = c;

        size_t csize = c->size;
        if (csize < sizeof(Chunk) + 2 * MIN_BLOCK_SIZE + sizeof(BlockHeader) ||
            (csize % page) != 0) {
            check_fail(&ok, "invalid chunk size", c);
            break;
        }
        if (c->leading_zero != 0) {
            check_fail(&ok, "leading footer is not zero", &c->leading_zero);
        }
        char *fence_addr = (char *)c + csize - sizeof(BlockHeader);
        if (c->end != fence_addr) {
            check_fail(&ok, "chunk end pointer wrong", c);
            break;
        }
        char *data_start = (char *)c + sizeof(Chunk);
        if (c->bump < data_start || c->bump > c->end ||
            ((uintptr_t)c->bump % MYALLOC_ALIGNMENT) != 0) {
            check_fail(&ok, "chunk bump pointer invalid", c);
            break;
        }
        BlockHeader *fence = (BlockHeader *)fence_addr;
        if (fence->magic != BLOCK_MAGIC_FENCE ||
            block_flags(fence) != (FLAG_ALLOC | FLAG_FENCE) ||
            block_size(fence) != sizeof(BlockHeader)) {
            check_fail(&ok, "bad trailing fencepost", fence);
        }

        walk_chunk_bytes += csize;

        BlockHeader *b = (BlockHeader *)data_start;
        char *last_end = data_start;
        int prev_was_free = 0;
        while ((char *)b < c->bump) {
            if ((char *)b + sizeof(BlockHeader) > c->bump) {
                check_fail(&ok, "truncated block header before bump pointer", b);
                break;
            }
            size_t sz = block_size(b);
            size_t fl = block_flags(b);
            size_t available = (size_t)(c->bump - (char *)b);
            if (b->magic != BLOCK_MAGIC_ALLOC && b->magic != BLOCK_MAGIC_FREE) {
                check_fail(&ok, "bad block magic in chunk walk", b);
                break;
            }
            if (sz < MIN_BLOCK_SIZE || (sz % MYALLOC_ALIGNMENT) != 0 || sz > available) {
                check_fail(&ok, "invalid block size in chunk walk", b);
                break;
            }
            if ((fl & (FLAG_LARGE | FLAG_FENCE)) != 0) {
                check_fail(&ok, "unexpected flags on arena block", b);
                break;
            }
            if (*block_footer_ptr(b) != b->size_flags) {
                check_fail(&ok, "block footer mismatch", b);
            }
            if ((fl & FLAG_ALLOC) != 0) {
                if (b->magic != BLOCK_MAGIC_ALLOC) {
                    check_fail(&ok, "allocated block has wrong magic", b);
                }
                if (!canary_ok((const char *)block_payload(b), block_usable(sz))) {
                    check_fail(&ok, "canary corrupted", b);
                }
                walk_used_blocks++;
                walk_used_bytes += block_usable(sz);
            } else {
                if (b->magic != BLOCK_MAGIC_FREE) {
                    check_fail(&ok, "free block has wrong magic", b);
                }
                if (prev_was_free) {
                    check_fail(&ok, "adjacent free blocks were not coalesced", b);
                }
                walk_free_blocks++;
                walk_free_bytes += block_usable(sz);
                if (sz > walk_largest_free) {
                    walk_largest_free = sz;
                }
            }
            prev_was_free = ((fl & FLAG_ALLOC) == 0);
            last_end = (char *)b + sz;
            b = (BlockHeader *)last_end;
        }
        if (ok && last_end != c->bump) {
            check_fail(&ok, "blocks do not end at chunk bump pointer", c);
        }
    }
    if (ok && prev_c != g_state.chunks_tail) {
        check_fail(&ok, "chunks_tail mismatch", NULL);
    }

    size_t list_free_blocks = 0;
    size_t list_free_bytes = 0;
    size_t list_largest = 0;
    if (ok) {
        for (int i = 0; i < NBINS && ok; i++) {
            BlockHeader *prev = NULL;
            BlockHeader *b = g_state.bins[i];
            size_t guard = 0;
            while (b != NULL) {
                guard++;
                if (guard > g_state.free_blocks + 1) {
                    check_fail(&ok, "cycle in free list", b);
                    break;
                }
                if (b->magic != BLOCK_MAGIC_FREE || block_flags(b) != 0) {
                    check_fail(&ok, "free list block has bad header", b);
                    break;
                }
                size_t sz = block_size(b);
                if (sz < MIN_BLOCK_SIZE || (sz % MYALLOC_ALIGNMENT) != 0) {
                    check_fail(&ok, "free list block has bad size", b);
                    break;
                }
                if (bin_index(sz) != i) {
                    check_fail(&ok, "free block is in the wrong bin", b);
                    break;
                }
                if (*block_footer_ptr(b) != b->size_flags) {
                    check_fail(&ok, "free block footer mismatch", b);
                    break;
                }
                if (free_prev(b) != prev) {
                    check_fail(&ok, "free list prev link broken", b);
                    break;
                }
                int in_chunk = 0;
                for (Chunk *c = g_state.chunks_head; c != NULL; c = c->next) {
                    char *start = (char *)c + sizeof(Chunk);
                    if ((char *)b >= start && (char *)b < c->end) {
                        in_chunk = 1;
                        break;
                    }
                }
                if (!in_chunk) {
                    check_fail(&ok, "free block not inside any chunk", b);
                    break;
                }
                list_free_blocks++;
                list_free_bytes += block_usable(sz);
                if (sz > list_largest) {
                    list_largest = sz;
                }
                prev = b;
                b = free_next(b);
            }
        }
        if (ok && (list_free_blocks != walk_free_blocks ||
                   list_free_bytes != walk_free_bytes ||
                   list_largest != walk_largest_free)) {
            check_fail(&ok, "free list totals do not match arena blocks", NULL);
        }
    }

    size_t walk_large_count = 0;
    size_t walk_large_bytes = 0;
    if (ok) {
        LargeMeta *prev = NULL;
        for (LargeMeta *m = g_state.large_head; m != NULL; m = m->next) {
            if (m->prev != prev) {
                check_fail(&ok, "large list prev link broken", m);
                break;
            }
            if (m->map_size == 0 || (m->map_size % page) != 0) {
                check_fail(&ok, "bad large map size", m);
                break;
            }
            if ((m->usable % MYALLOC_ALIGNMENT) != 0 || m->usable > m->map_size ||
                LARGE_HDR_BYTES + m->usable + CANARY_BYTES > m->map_size) {
                check_fail(&ok, "bad large usable size", m);
                break;
            }
            BlockHeader *h = (BlockHeader *)((char *)m + sizeof(LargeMeta));
            if (h->magic != BLOCK_MAGIC_LARGE ||
                block_flags(h) != (FLAG_ALLOC | FLAG_LARGE) ||
                block_size(h) != m->usable) {
                check_fail(&ok, "bad large block header", h);
                break;
            }
            if (!canary_ok((const char *)m + LARGE_HDR_BYTES, m->usable)) {
                check_fail(&ok, "large block canary corrupted", m);
                break;
            }
            walk_used_blocks++;
            walk_used_bytes += m->usable;
            walk_large_count++;
            walk_large_bytes += m->map_size;
            prev = m;
        }
    }

    if (ok) {
        if (walk_chunks != g_state.chunks_count) {
            check_fail(&ok, "chunks_count mismatch", NULL);
        }
        if (walk_chunk_bytes != g_state.chunk_bytes) {
            check_fail(&ok, "chunk_bytes mismatch", NULL);
        }
        if (walk_used_blocks != g_state.used_blocks) {
            check_fail(&ok, "used_blocks mismatch", NULL);
        }
        if (walk_used_bytes != g_state.used_bytes) {
            check_fail(&ok, "used_bytes mismatch", NULL);
        }
        if (walk_free_blocks != g_state.free_blocks) {
            check_fail(&ok, "free_blocks mismatch", NULL);
        }
        if (walk_free_bytes != g_state.free_bytes) {
            check_fail(&ok, "free_bytes mismatch", NULL);
        }
        if (walk_large_count != g_state.large_count) {
            check_fail(&ok, "large_count mismatch", NULL);
        }
        if (walk_large_bytes != g_state.large_bytes) {
            check_fail(&ok, "large_bytes mismatch", NULL);
        }
        if (walk_chunk_bytes + walk_large_bytes != g_state.mapped_bytes) {
            check_fail(&ok, "mapped_bytes mismatch", NULL);
        }
    }

    pthread_mutex_unlock(&g_lock);
    return ok ? 0 : -1;
}
