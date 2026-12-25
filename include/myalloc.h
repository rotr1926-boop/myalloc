#ifndef MYALLOC_H
#define MYALLOC_H

/*
 * myalloc - a small, mmap-backed general purpose allocator.
 *
 * Public API. All allocations are aligned to MYALLOC_ALIGNMENT (16 bytes).
 * Every function is thread-safe (one internal global mutex).
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MYALLOC_ALIGNMENT 16u
#define MYALLOC_LARGE_THRESHOLD (64u * 1024u)
#define MYALLOC_CHUNK_INITIAL (1u * 1024u * 1024u)
#define MYALLOC_CHUNK_MAX (4u * 1024u * 1024u)

typedef struct myalloc_stats {
    size_t chunks;              /* number of arena chunks currently mapped */
    size_t chunk_bytes;         /* bytes mapped for arena chunks */
    size_t large_blocks;        /* live dedicated-mmap allocations */
    size_t large_bytes;         /* bytes mapped for large allocations */
    size_t mapped_bytes;        /* chunk_bytes + large_bytes */
    size_t allocated_bytes;     /* usable bytes in live allocations */
    size_t free_bytes;          /* usable bytes in arena free-list blocks */
    size_t bump_bytes;          /* virgin bytes left in arena chunks */
    size_t live_blocks;         /* live allocations (arena + large) */
    size_t free_blocks;         /* blocks on the arena free lists */
    size_t largest_free_block;  /* usable bytes of largest free arena block */
} myalloc_stats_t;

/*
 * Allocate `size` bytes. Returns NULL and sets errno = ENOMEM on failure
 * (out of memory or allocation limit exceeded).
 *
 * myalloc_alloc(0) returns a unique, non-NULL, 16-byte aligned pointer that
 * can be passed to myalloc_realloc / myalloc_free.
 */
void *myalloc_alloc(size_t size);

/*
 * Allocate `nmemb * size` zeroed bytes. Multiplication overflow is detected
 * (returns NULL, errno = ENOMEM). calloc with a zero product behaves like
 * myalloc_alloc(0) and returns a unique zeroed pointer.
 */
void *myalloc_calloc(size_t nmemb, size_t size);

/*
 * Resize an allocation. Contents up to min(old, new) requested bytes are
 * preserved. Small blocks grow in place when the following arena block is
 * free and large enough; shrinking small blocks splits off and frees the tail.
 *
 *   myalloc_realloc(NULL, size)  == myalloc_alloc(size)
 *   myalloc_realloc(ptr, 0)      frees ptr and returns NULL
 *
 * On failure returns NULL (errno = ENOMEM) and leaves the original block
 * untouched.
 */
void *myalloc_realloc(void *ptr, size_t size);

/*
 * Free an allocation. myalloc_free(NULL) is a no-op.
 * Invalid pointers, misaligned pointers, and double frees abort the process
 * with a diagnostic on stderr (see README for details).
 */
void myalloc_free(void *ptr);

/*
 * Number of usable bytes in a live allocation (always >= requested size,
 * except that a 0-byte request still gets a minimal block). Returns 0 for
 * NULL. Aborts on an invalid pointer.
 */
size_t myalloc_usable_size(const void *ptr);

/*
 * Walk every arena chunk, block, free list and large mapping and verify
 * invariants (headers, footers, free-list membership, canaries in debug
 * builds, and statistics counters). Returns 0 if everything is consistent,
 * -1 otherwise (diagnostics are printed to stderr). Does not abort.
 */
int myalloc_check(void);

/* Copy a snapshot of allocator statistics into *out (out must not be NULL). */
void myalloc_stats(myalloc_stats_t *out);

/*
 * Cap total mapped bytes at `limit_bytes` (default: SIZE_MAX, unlimited).
 * Mappings that would exceed the limit fail with NULL / errno = ENOMEM.
 * Setting the limit below the currently mapped amount does not unmap
 * anything; it simply prevents further growth until enough is freed.
 * myalloc_set_limit(0) forbids any new mapping.
 */
void myalloc_set_limit(size_t limit_bytes);

/*
 * Unmap all chunks and large allocations and reset all allocator state,
 * statistics, and configuration (limit back to SIZE_MAX, chunk growth back
 * to its initial size). Any outstanding pointers become invalid.
 */
void myalloc_destroy(void);

#ifdef __cplusplus
}
#endif

#endif /* MYALLOC_H */
