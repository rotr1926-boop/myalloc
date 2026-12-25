#include "myalloc.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef MYALLOC_DEBUG
#define TEST_OVERHEAD ((size_t)(16 + 8 + 16)) /* header + footer + canary */
#else
#define TEST_OVERHEAD ((size_t)(16 + 8)) /* header + footer */
#endif

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failures++;                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                    \
    } while (0)

static uint64_t rng_next(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static size_t rng_range(uint64_t *state, size_t n)
{
    return (size_t)(rng_next(state) % (uint64_t)n);
}

static int pattern_ok(const unsigned char *p, size_t n, unsigned char pat)
{
    for (size_t i = 0; i < n; i++) {
        if (p[i] != pat) {
            return 0;
        }
    }
    return 1;
}

static void destroy_and_check_clean(void)
{
    myalloc_destroy();
    CHECK(myalloc_check() == 0);
}

/* ------------------------------------------------------------------ */
/* Fork helpers (safety/abort tests)                                  */
/* ------------------------------------------------------------------ */

static void silence_child_stderr(void)
{
    int fd = open("/dev/null", O_WRONLY);
    if (fd >= 0) {
        dup2(fd, STDERR_FILENO);
        if (fd != STDERR_FILENO) {
            close(fd);
        }
    }
}

typedef void (*abort_child_fn)(void);
typedef int (*exit_child_fn)(void);

static void expect_abort(abort_child_fn fn, const char *name)
{
    fflush(NULL);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid < 0) {
        return;
    }
    if (pid == 0) {
        silence_child_stderr();
        fn();
        _exit(0);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        g_checks++;
        g_failures++;
        fprintf(stderr, "FAIL: waitpid failed for %s\n", name);
        return;
    }
    g_checks++;
    if (!(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT)) {
        g_failures++;
        fprintf(stderr, "FAIL: expected SIGABRT for %s, status=0x%x\n", name,
                (unsigned)status);
    }
}

static void expect_exit_code(exit_child_fn fn, int expected, const char *name)
{
    fflush(NULL);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid < 0) {
        return;
    }
    if (pid == 0) {
        silence_child_stderr();
        int rc = fn();
        _exit(rc);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        g_checks++;
        g_failures++;
        fprintf(stderr, "FAIL: waitpid failed for %s\n", name);
        return;
    }
    g_checks++;
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == expected)) {
        g_failures++;
        fprintf(stderr, "FAIL: unexpected child status for %s: 0x%x (expected exit %d)\n",
                name, (unsigned)status, expected);
    }
}

static void child_double_free_small(void)
{
    void *p = myalloc_alloc(32);
    if (p == NULL) {
        _exit(2);
    }
    myalloc_free(p);
    myalloc_free(p);
}

static void child_double_free_large(void)
{
    void *p = myalloc_alloc(100000);
    if (p == NULL) {
        _exit(2);
    }
    myalloc_free(p);
    myalloc_free(p);
}

static void child_misaligned_free(void)
{
    void *p = myalloc_alloc(64);
    if (p == NULL) {
        _exit(2);
    }
    myalloc_free((char *)p + 8);
}

static void child_invalid_stack_free(void)
{
    _Alignas(16) unsigned char buf[64] = {0};
    myalloc_free(buf + 16);
}

static void child_use_after_free_usable(void)
{
    void *p = myalloc_alloc(32);
    if (p == NULL) {
        _exit(2);
    }
    myalloc_free(p);
    (void)myalloc_usable_size(p);
}

static void child_end_corruption_free(void)
{
    void *p = myalloc_alloc(32);
    if (p == NULL) {
        _exit(2);
    }
    unsigned char *b = (unsigned char *)p;
    size_t usable = myalloc_usable_size(p);
    /* In release this overwrites the footer; in debug builds it overwrites
     * the canary that sits at the end of the usable payload. */
    b[usable] ^= 0xFFu;
    myalloc_free(p);
}

static int child_check_corrupt_end(void)
{
    void *p = myalloc_alloc(64);
    if (p == NULL) {
        return 2;
    }
    unsigned char *b = (unsigned char *)p;
    size_t usable = myalloc_usable_size(p);
    b[usable] ^= 0xFFu;
    int rc = myalloc_check();
    return (rc == -1) ? 0 : 1;
}

static void test_fork_checks(void)
{
    destroy_and_check_clean();
    expect_abort(child_double_free_small, "small double free");
    expect_abort(child_double_free_large, "large double free");
    expect_abort(child_misaligned_free, "misaligned free");
    expect_abort(child_invalid_stack_free, "invalid stack pointer free");
    expect_abort(child_use_after_free_usable, "use-after-free in usable_size");
    expect_abort(child_end_corruption_free, "end corruption detected on free");
    expect_exit_code(child_check_corrupt_end, 0, "myalloc_check detects end corruption");
    destroy_and_check_clean();
}

/* ------------------------------------------------------------------ */
/* Basic allocation / alignment                                       */
/* ------------------------------------------------------------------ */

#define MAX_ALLOC_SIZE 4096u
#define SIZE_COUNT (MAX_ALLOC_SIZE + 1u)

static void test_alignment_and_usable(void)
{
    destroy_and_check_clean();

    static void *ptrs[SIZE_COUNT];
    static size_t usables[SIZE_COUNT];
    size_t total_usable = 0;

    for (size_t sz = 0; sz <= MAX_ALLOC_SIZE; sz++) {
        unsigned char pat = (unsigned char)((sz * 131u + 7u) & 0xFFu);
        void *p = myalloc_alloc(sz);
        CHECK(p != NULL);
        if (p == NULL) {
            ptrs[sz] = NULL;
            usables[sz] = 0;
            continue;
        }
        CHECK(((uintptr_t)p % MYALLOC_ALIGNMENT) == 0);
        size_t u = myalloc_usable_size(p);
        CHECK(u >= sz);
        CHECK(u >= MYALLOC_ALIGNMENT);
        memset(p, pat, u);
        ptrs[sz] = p;
        usables[sz] = u;
        total_usable += u;
    }

    for (size_t sz = 0; sz <= MAX_ALLOC_SIZE; sz++) {
        unsigned char pat = (unsigned char)((sz * 131u + 7u) & 0xFFu);
        if (ptrs[sz] != NULL) {
            CHECK(pattern_ok((const unsigned char *)ptrs[sz], usables[sz], pat));
        }
    }

    myalloc_stats_t st;
    myalloc_stats(&st);
    CHECK(st.live_blocks == SIZE_COUNT);
    CHECK(st.allocated_bytes == total_usable);
    CHECK(st.free_blocks == 0);
    CHECK(st.chunks >= 2);
    CHECK(st.chunk_bytes == st.mapped_bytes);
    CHECK(st.mapped_bytes > total_usable);
    CHECK(myalloc_check() == 0);

    for (size_t sz = 0; sz <= MAX_ALLOC_SIZE; sz++) {
        myalloc_free(ptrs[sz]);
    }

    myalloc_stats(&st);
    CHECK(st.live_blocks == 0);
    CHECK(st.allocated_bytes == 0);
    /* Every chunk that held blocks coalesces them into one free block. */
    CHECK(st.free_blocks == st.chunks);
    CHECK(st.largest_free_block <= st.free_bytes);
    CHECK(myalloc_check() == 0);

    CHECK(myalloc_usable_size(NULL) == 0);
    myalloc_free(NULL);
    CHECK(myalloc_check() == 0);
    myalloc_destroy();
}

static void test_zero_size_semantics(void)
{
    destroy_and_check_clean();

    void *a = myalloc_alloc(0);
    void *b = myalloc_alloc(0);
    CHECK(a != NULL);
    CHECK(b != NULL);
    CHECK(a != b);
    CHECK(((uintptr_t)a % MYALLOC_ALIGNMENT) == 0);
    CHECK(((uintptr_t)b % MYALLOC_ALIGNMENT) == 0);
    CHECK(myalloc_usable_size(a) >= 1);
    CHECK(myalloc_usable_size(b) >= 1);
    myalloc_free(a);
    myalloc_free(b);

    unsigned char *c = (unsigned char *)myalloc_calloc(0, 12345);
    CHECK(c != NULL);
    if (c != NULL) {
        CHECK(((uintptr_t)c % MYALLOC_ALIGNMENT) == 0);
        size_t u = myalloc_usable_size(c);
        CHECK(pattern_ok(c, u, 0));
        myalloc_free(c);
    }

    unsigned char *d = (unsigned char *)myalloc_calloc(9999, 0);
    CHECK(d != NULL);
    if (d != NULL) {
        size_t u = myalloc_usable_size(d);
        CHECK(pattern_ok(d, u, 0));
        myalloc_free(d);
    }

    void *e = myalloc_realloc(NULL, 0);
    CHECK(e != NULL);
    CHECK(((uintptr_t)e % MYALLOC_ALIGNMENT) == 0);
    myalloc_free(e);

    void *f = myalloc_alloc(77);
    CHECK(f != NULL);
    myalloc_stats_t st;
    myalloc_stats(&st);
    CHECK(st.live_blocks == 1);
    void *g = myalloc_realloc(f, 0);
    CHECK(g == NULL);
    myalloc_stats(&st);
    CHECK(st.live_blocks == 0);
    CHECK(st.allocated_bytes == 0);

    myalloc_free(NULL);
    CHECK(myalloc_usable_size(NULL) == 0);
    CHECK(myalloc_check() == 0);
    myalloc_destroy();
}

static void test_calloc(void)
{
    destroy_and_check_clean();

    for (int i = 0; i < 6; i++) {
        unsigned char *p = (unsigned char *)myalloc_alloc(300);
        CHECK(p != NULL);
        if (p != NULL) {
            memset(p, 0xAA, 300);
            myalloc_free(p);
        }
    }

    unsigned char *p = (unsigned char *)myalloc_calloc(10, 30);
    CHECK(p != NULL);
    if (p != NULL) {
        CHECK(myalloc_usable_size(p) >= 300);
        CHECK(pattern_ok(p, 300, 0));
        myalloc_free(p);
    }

    p = (unsigned char *)myalloc_calloc(1, 300);
    CHECK(p != NULL);
    if (p != NULL) {
        CHECK(pattern_ok(p, 300, 0));
        myalloc_free(p);
    }

    errno = 0;
    CHECK(myalloc_calloc(SIZE_MAX, 2) == NULL);
    CHECK(errno == ENOMEM);
    errno = 0;
    CHECK(myalloc_calloc(2, SIZE_MAX) == NULL);
    CHECK(errno == ENOMEM);
    errno = 0;
    CHECK(myalloc_calloc((SIZE_MAX / 3) + 1, 3) == NULL);
    CHECK(errno == ENOMEM);

    errno = 0;
    CHECK(myalloc_alloc(SIZE_MAX) == NULL);
    CHECK(errno == ENOMEM);
    errno = 0;
    CHECK(myalloc_alloc(SIZE_MAX - 100) == NULL);
    CHECK(errno == ENOMEM);

    myalloc_stats_t st;
    myalloc_stats(&st);
    CHECK(st.live_blocks == 0);
    CHECK(st.allocated_bytes == 0);
    CHECK(myalloc_check() == 0);
    myalloc_destroy();
}

/* ------------------------------------------------------------------ */
/* Large allocations                                                  */
/* ------------------------------------------------------------------ */

static void test_large_allocations(void)
{
    destroy_and_check_clean();
    size_t page = (size_t)sysconf(_SC_PAGESIZE);

    static const size_t sizes[] = {
        MYALLOC_LARGE_THRESHOLD + 1u,
        70000u,
        1u << 20,
        (1u << 20) + 123u,
        8u << 20,
    };

    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        size_t sz = sizes[i];
        unsigned char pat = (unsigned char)(0x40u + i * 17u);
        unsigned char *p = (unsigned char *)myalloc_alloc(sz);
        CHECK(p != NULL);
        if (p == NULL) {
            continue;
        }
        CHECK(((uintptr_t)p % MYALLOC_ALIGNMENT) == 0);
        size_t u = myalloc_usable_size(p);
        CHECK(u >= sz);
        CHECK((u % MYALLOC_ALIGNMENT) == 0);
        memset(p, pat, sz);
        CHECK(pattern_ok(p, sz, pat));

        myalloc_stats_t st;
        myalloc_stats(&st);
        CHECK(st.large_blocks == 1);
        CHECK(st.live_blocks == 1);
        CHECK(st.large_bytes >= sz + 48u);
        CHECK((st.large_bytes % page) == 0);
        CHECK(st.mapped_bytes == st.large_bytes);
        CHECK(st.chunks == 0);
        CHECK(myalloc_check() == 0);

        myalloc_free(p);
        myalloc_stats(&st);
        CHECK(st.large_blocks == 0);
        CHECK(st.live_blocks == 0);
        CHECK(st.large_bytes == 0);
        CHECK(st.mapped_bytes == 0);
        CHECK(st.allocated_bytes == 0);
        CHECK(myalloc_check() == 0);
    }

    /* Threshold boundary: exactly the threshold goes to an arena chunk. */
    void *th = myalloc_alloc(MYALLOC_LARGE_THRESHOLD);
    CHECK(th != NULL);
    myalloc_stats_t st;
    myalloc_stats(&st);
    CHECK(st.large_blocks == 0);
    CHECK(st.chunks == 1);
    CHECK(st.live_blocks == 1);
    myalloc_free(th);

    void *over = myalloc_alloc(MYALLOC_LARGE_THRESHOLD + 1u);
    CHECK(over != NULL);
    myalloc_stats(&st);
    CHECK(st.large_blocks == 1);
    CHECK(st.chunks == 1);
    myalloc_free(over);
    myalloc_stats(&st);
    CHECK(st.large_blocks == 0);
    CHECK(st.live_blocks == 0);
    CHECK(myalloc_check() == 0);

    /* Large grow, in-place acceptance of smaller large request, large->small. */
    destroy_and_check_clean();
    size_t big = 100000;
    unsigned char *p = (unsigned char *)myalloc_alloc(big);
    CHECK(p != NULL);
    if (p != NULL) {
        memset(p, 0xA1, big);
        unsigned char *q = (unsigned char *)myalloc_realloc(p, big * 2u);
        CHECK(q != NULL);
        if (q != NULL) {
            CHECK(pattern_ok(q, big, 0xA1));
            memset(q + big, 0xB2, big);
            myalloc_stats(&st);
            CHECK(st.large_blocks == 1);
            CHECK(st.live_blocks == 1);
            CHECK(myalloc_check() == 0);

            unsigned char *r = (unsigned char *)myalloc_realloc(q, (big * 3u) / 2u);
            CHECK(r == q); /* still large, fits in the existing mapping */
            if (r != NULL) {
                CHECK(pattern_ok(r, big, 0xA1));
                CHECK(pattern_ok(r + big, big / 2u, 0xB2));

                unsigned char *s = (unsigned char *)myalloc_realloc(r, 50000u);
                CHECK(s != NULL);
                if (s != NULL) {
                    CHECK(((uintptr_t)s % MYALLOC_ALIGNMENT) == 0);
                    CHECK(myalloc_usable_size(s) >= 50000u);
                    CHECK(pattern_ok(s, 50000u, 0xA1));
                    myalloc_stats(&st);
                    CHECK(st.large_blocks == 0);
                    CHECK(st.live_blocks == 1);
                    CHECK(myalloc_check() == 0);
                    myalloc_free(s);
                }
            }
        }
    }
    myalloc_stats(&st);
    CHECK(st.live_blocks == 0);
    CHECK(st.allocated_bytes == 0);
    CHECK(myalloc_check() == 0);
    myalloc_destroy();
}

/* ------------------------------------------------------------------ */
/* Realloc semantics                                                  */
/* ------------------------------------------------------------------ */

static void test_realloc_semantics(void)
{
    destroy_and_check_clean();

    unsigned char *p = (unsigned char *)myalloc_alloc(16);
    CHECK(p != NULL);
    if (p != NULL) {
        memset(p, 0x11, 16);
        unsigned char *q = (unsigned char *)myalloc_realloc(p, 64);
        CHECK(q != NULL);
        if (q != NULL) {
            CHECK(myalloc_usable_size(q) >= 64);
            CHECK(pattern_ok(q, 16, 0x11));
            memset(q, 0x22, 64);
            unsigned char *r = (unsigned char *)myalloc_realloc(q, 16);
            CHECK(r != NULL);
            if (r != NULL) {
                CHECK(myalloc_usable_size(r) >= 16);
                CHECK(pattern_ok(r, 16, 0x22));
                myalloc_free(r);
            }
        }
    }

    void *z = myalloc_realloc(NULL, 100);
    CHECK(z != NULL);
    if (z != NULL) {
        CHECK(myalloc_usable_size(z) >= 100);
        myalloc_free(z);
    }

    /* Grow in place by absorbing a freed successor block. */
    destroy_and_check_clean();
    unsigned char *a = (unsigned char *)myalloc_alloc(32);
    void *b = myalloc_alloc(128);
    unsigned char *c = (unsigned char *)myalloc_alloc(32);
    CHECK(a != NULL && b != NULL && c != NULL);
    if (a != NULL && b != NULL && c != NULL) {
        memset(a, 0x44, 32);
        memset(c, 0x55, 32);
        myalloc_free(b);
        myalloc_stats_t st;
        myalloc_stats(&st);
        CHECK(st.free_blocks == 1);
        size_t freed = st.free_bytes;

        unsigned char *a2 = (unsigned char *)myalloc_realloc(a, 200);
        CHECK(a2 == a);
        if (a2 != NULL) {
            CHECK(myalloc_usable_size(a2) >= 200);
            CHECK(pattern_ok(a2, 32, 0x44));
            myalloc_stats(&st);
            CHECK(st.free_blocks == 0);
            CHECK(st.free_bytes == 0);
            CHECK(st.live_blocks == 2);
            CHECK(freed > 0);
            myalloc_free(c);
            myalloc_free(a2);
        }
        myalloc_stats(&st);
        CHECK(st.live_blocks == 0);
        CHECK(st.free_blocks == 1);
        CHECK(myalloc_check() == 0);
    }

    /* Shrinking splits off a free tail. */
    destroy_and_check_clean();
    p = (unsigned char *)myalloc_alloc(512);
    CHECK(p != NULL);
    if (p != NULL) {
        memset(p, 0x66, 512);
        myalloc_stats_t st;
        myalloc_stats(&st);
        CHECK(st.free_blocks == 0);
        unsigned char *q = (unsigned char *)myalloc_realloc(p, 32);
        CHECK(q == p);
        if (q != NULL) {
            CHECK(myalloc_usable_size(q) >= 32);
            CHECK(pattern_ok(q, 32, 0x66));
            myalloc_stats(&st);
            CHECK(st.free_blocks == 1);
            CHECK(st.live_blocks == 1);
            CHECK(st.free_bytes > 0);
            CHECK(myalloc_check() == 0);
            myalloc_free(q);
            myalloc_stats(&st);
            CHECK(st.live_blocks == 0);
            CHECK(st.free_blocks == 1);
            CHECK(myalloc_check() == 0);
        }
    }

    /* Realloc failure leaves the original allocation intact. */
    destroy_and_check_clean();
    p = (unsigned char *)myalloc_alloc(100);
    CHECK(p != NULL);
    if (p != NULL) {
        memset(p, 0x77, 100);
        myalloc_stats_t before;
        myalloc_stats(&before);
        myalloc_set_limit(before.mapped_bytes); /* no new mappings allowed */
        errno = 0;
        void *q = myalloc_realloc(p, 1u << 20);
        CHECK(q == NULL);
        CHECK(errno == ENOMEM);
        myalloc_stats_t after;
        myalloc_stats(&after);
        CHECK(after.live_blocks == 1);
        CHECK(after.allocated_bytes == before.allocated_bytes);
        CHECK(after.mapped_bytes == before.mapped_bytes);
        CHECK(pattern_ok(p, 100, 0x77));
        CHECK(myalloc_check() == 0);

        errno = 0;
        q = myalloc_realloc(p, SIZE_MAX);
        CHECK(q == NULL);
        CHECK(errno == ENOMEM);
        CHECK(pattern_ok(p, 100, 0x77));

        myalloc_set_limit(SIZE_MAX);
        myalloc_free(p);
    }
    myalloc_stats_t st;
    myalloc_stats(&st);
    CHECK(st.live_blocks == 0);
    CHECK(myalloc_check() == 0);
    myalloc_destroy();
}

/* ------------------------------------------------------------------ */
/* Coalescing, splitting, bin reuse                                   */
/* ------------------------------------------------------------------ */

static void test_coalescing_and_reuse(void)
{
    destroy_and_check_clean();

    void *a = myalloc_alloc(48);
    void *b = myalloc_alloc(48);
    void *c = myalloc_alloc(48);
    void *d = myalloc_alloc(48);
    CHECK(a != NULL && b != NULL && c != NULL && d != NULL);
    if (a == NULL || b == NULL || c == NULL || d == NULL) {
        return;
    }
    CHECK(((char *)b - (char *)a) > 0);
    CHECK(((char *)c - (char *)b) == ((char *)b - (char *)a));
    CHECK(((char *)d - (char *)c) == ((char *)b - (char *)a));

    size_t u = myalloc_usable_size(b);
    CHECK(myalloc_usable_size(c) == u);
    CHECK(myalloc_usable_size(a) == u);

    myalloc_stats_t st;
    myalloc_stats(&st);
    CHECK(st.live_blocks == 4);
    CHECK(st.free_blocks == 0);
    CHECK(st.chunks == 1);

    myalloc_free(b);
    myalloc_stats(&st);
    CHECK(st.free_blocks == 1);
    CHECK(st.free_bytes == u);
    CHECK(st.largest_free_block == u);

    myalloc_free(c);
    myalloc_stats(&st);
    CHECK(st.free_blocks == 1);
    /* The merged block pays the per-block overhead only once. */
    size_t merged_usable = 2u * u + TEST_OVERHEAD;
    CHECK(st.free_bytes == merged_usable);
    CHECK(st.largest_free_block == merged_usable);
    CHECK(st.live_blocks == 2);
    CHECK(myalloc_check() == 0);

    /* First-fit should reuse the coalesced block and return b's address. */
    void *p = myalloc_alloc(48);
    CHECK(p == b);
    if (p != NULL) {
        CHECK(myalloc_usable_size(p) == u);
        myalloc_stats(&st);
        CHECK(st.live_blocks == 3);
        CHECK(st.free_blocks == 1);
        CHECK(st.free_bytes == u);
        CHECK(myalloc_check() == 0);

        myalloc_free(a);
        myalloc_free(p);
        myalloc_free(d);
        myalloc_stats(&st);
        CHECK(st.live_blocks == 0);
        CHECK(st.allocated_bytes == 0);
        CHECK(st.free_blocks == 1);
        CHECK(st.free_bytes == 4u * u + 3u * TEST_OVERHEAD);
        CHECK(myalloc_check() == 0);
    }
    myalloc_destroy();
}

/* ------------------------------------------------------------------ */
/* Limits / OOM                                                       */
/* ------------------------------------------------------------------ */

static void test_limit_and_oom(void)
{
    destroy_and_check_clean();

    const size_t limit = 3u * 1024u * 1024u;
    myalloc_set_limit(limit);

    enum { MAXB = 2048 };
    static void *blocks[MAXB];
    static unsigned char pats[MAXB];
    size_t n = 0;
    for (; n < MAXB; n++) {
        unsigned char pat = (unsigned char)((n * 17u + 3u) & 0xFFu);
        void *p = myalloc_alloc(4096);
        if (p == NULL) {
            CHECK(errno == ENOMEM);
            break;
        }
        memset(p, pat, 4096);
        blocks[n] = p;
        pats[n] = pat;
    }
    CHECK(n > 0 && n < MAXB);
    CHECK(myalloc_check() == 0);

    myalloc_stats_t st;
    myalloc_stats(&st);
    CHECK(st.mapped_bytes <= limit);
    CHECK(st.chunks == 2);
    CHECK(st.mapped_bytes == limit);
    CHECK(st.live_blocks == n);

    for (size_t i = 0; i < n; i++) {
        CHECK(pattern_ok((const unsigned char *)blocks[i], 4096, pats[i]));
    }

    void *p = myalloc_alloc(1024);
    CHECK(p == NULL);
    CHECK(errno == ENOMEM);
    errno = 0;
    p = myalloc_alloc(100000);
    CHECK(p == NULL);
    CHECK(errno == ENOMEM);
    errno = 0;
    unsigned char *big = (unsigned char *)myalloc_calloc(4, 1024u * 1024u);
    CHECK(big == NULL);
    CHECK(errno == ENOMEM);

    for (size_t i = 0; i < n; i++) {
        myalloc_free(blocks[i]);
    }
    myalloc_stats(&st);
    CHECK(st.live_blocks == 0);
    CHECK(st.allocated_bytes == 0);
    CHECK(st.chunks == 2);
    CHECK(myalloc_check() == 0);

    /* Freed arena blocks are reusable without mapping anything new. */
    p = myalloc_alloc(4096);
    CHECK(p != NULL);
    if (p != NULL) {
        myalloc_free(p);
    }
    errno = 0;
    CHECK(myalloc_alloc(100000) == NULL);
    CHECK(errno == ENOMEM);

    myalloc_set_limit(limit + 1024u * 1024u);
    p = myalloc_alloc(100000);
    CHECK(p != NULL);
    if (p != NULL) {
        CHECK(myalloc_usable_size(p) >= 100000);
        myalloc_free(p);
    }
    CHECK(myalloc_check() == 0);

    /* A zero limit forbids mapping anything. */
    destroy_and_check_clean();
    myalloc_set_limit(0);
    errno = 0;
    CHECK(myalloc_alloc(1) == NULL);
    CHECK(errno == ENOMEM);
    errno = 0;
    CHECK(myalloc_alloc(100000) == NULL);
    CHECK(errno == ENOMEM);
    CHECK(myalloc_check() == 0);

    myalloc_set_limit(SIZE_MAX);
    p = myalloc_alloc(1);
    CHECK(p != NULL);
    if (p != NULL) {
        myalloc_free(p);
    }
    CHECK(myalloc_check() == 0);
    myalloc_destroy();
}

/* ------------------------------------------------------------------ */
/* Chunk growth                                                       */
/* ------------------------------------------------------------------ */

static void test_chunk_growth(void)
{
    destroy_and_check_clean();

    enum { NBLOCKS = 52, BSIZE = 60000 };
    static unsigned char *ptrs[NBLOCKS];
    for (size_t i = 0; i < NBLOCKS; i++) {
        ptrs[i] = (unsigned char *)myalloc_alloc(BSIZE);
        CHECK(ptrs[i] != NULL);
        if (ptrs[i] != NULL) {
            unsigned char pat = (unsigned char)((i * 29u + 1u) & 0xFFu);
            memset(ptrs[i], pat, BSIZE);
        }
    }

    myalloc_stats_t st;
    myalloc_stats(&st);
    /* Chunks grow 1 MiB -> 2 MiB -> 4 MiB by doubling. */
    CHECK(st.chunks == 3);
    CHECK(st.chunk_bytes == (1u + 2u + 4u) * 1024u * 1024u);
    CHECK(st.mapped_bytes == st.chunk_bytes);
    CHECK(st.live_blocks == NBLOCKS);
    CHECK(myalloc_check() == 0);

    for (size_t i = 0; i < NBLOCKS; i++) {
        unsigned char pat = (unsigned char)((i * 29u + 1u) & 0xFFu);
        if (ptrs[i] != NULL) {
            CHECK(pattern_ok(ptrs[i], BSIZE, pat));
        }
    }
    for (size_t i = 0; i < NBLOCKS; i++) {
        myalloc_free(ptrs[i]);
    }
    myalloc_stats(&st);
    CHECK(st.live_blocks == 0);
    CHECK(st.allocated_bytes == 0);
    CHECK(st.chunks == 3);
    CHECK(myalloc_check() == 0);

    myalloc_destroy();
    myalloc_stats(&st);
    CHECK(st.mapped_bytes == 0);
    CHECK(st.chunks == 0);
    CHECK(st.live_blocks == 0);
    CHECK(myalloc_check() == 0);
}

/* ------------------------------------------------------------------ */
/* Randomized fragmentation stress against a shadow model             */
/* ------------------------------------------------------------------ */

typedef struct Slot {
    unsigned char *p;
    size_t len;
    unsigned char pat;
} Slot;

static size_t pick_random_size(uint64_t *seed)
{
    unsigned r = (unsigned)(rng_next(seed) % 100u);
    if (r < 60u) {
        return 1u + rng_range(seed, 64u);
    }
    if (r < 85u) {
        return 65u + rng_range(seed, 960u);
    }
    if (r < 98u) {
        return 1025u + rng_range(seed, 15360u);
    }
    return 65537u + rng_range(seed, 70000u); /* large path */
}

static void test_random_fragmentation(void)
{
    destroy_and_check_clean();

    enum { SLOTS = 256, OPS = 40000 };
    static Slot slots[SLOTS];
    memset(slots, 0, sizeof(slots));
    uint64_t seed = UINT64_C(0x123456789abcdef0);

    for (int op = 0; op < OPS; op++) {
        size_t idx = rng_range(&seed, SLOTS);
        Slot *s = &slots[idx];
        unsigned r = (unsigned)(rng_next(&seed) & 0xFFFFu);

        if (s->p != NULL) {
            CHECK(pattern_ok(s->p, s->len, s->pat));
            if (r % 7u == 0) {
                size_t oldlen = s->len;
                unsigned char oldpat = s->pat;
                size_t newsize = pick_random_size(&seed);
                unsigned char newpat = (unsigned char)(rng_next(&seed) & 0xFFu);
                unsigned char *np = (unsigned char *)myalloc_realloc(s->p, newsize);
                CHECK(np != NULL);
                if (np != NULL) {
                    size_t common = (oldlen < newsize) ? oldlen : newsize;
                    CHECK(pattern_ok(np, common, oldpat));
                    memset(np, newpat, newsize);
                    s->p = np;
                    s->len = newsize;
                    s->pat = newpat;
                }
            } else {
                myalloc_free(s->p);
                s->p = NULL;
                s->len = 0;
                s->pat = 0;
            }
        } else if (r % 4u != 0) {
            size_t len = pick_random_size(&seed);
            unsigned char pat = (unsigned char)(rng_next(&seed) & 0xFFu);
            unsigned char *p = (unsigned char *)myalloc_alloc(len);
            CHECK(p != NULL);
            if (p != NULL) {
                memset(p, pat, len);
                s->p = p;
                s->len = len;
                s->pat = pat;
            }
        }

        if ((op & 1023) == 1023) {
            for (int k = 0; k < 8; k++) {
                size_t j = rng_range(&seed, SLOTS);
                const Slot *t = &slots[j];
                CHECK(t->p == NULL || pattern_ok(t->p, t->len, t->pat));
            }
        }
        if ((op & 4095) == 4095) {
            CHECK(myalloc_check() == 0);
        }
    }

    for (size_t i = 0; i < SLOTS; i++) {
        const Slot *s = &slots[i];
        if (s->p != NULL) {
            CHECK(pattern_ok(s->p, s->len, s->pat));
            myalloc_free(s->p);
            slots[i].p = NULL;
        }
    }

    myalloc_stats_t st;
    myalloc_stats(&st);
    CHECK(st.live_blocks == 0);
    CHECK(st.allocated_bytes == 0);
    CHECK(st.large_blocks == 0);
    CHECK(st.free_blocks >= 1);
    CHECK(myalloc_check() == 0);
    myalloc_destroy();
}

/* ------------------------------------------------------------------ */
/* Multithreaded stress                                                */
/* ------------------------------------------------------------------ */

#define THREAD_COUNT 8
#define THREAD_OPS 10000
#define THREAD_SLOTS 48

typedef struct ThreadArg {
    int id;
} ThreadArg;

static _Atomic int g_thread_failures;

static void *thread_worker(void *arg)
{
    const ThreadArg *ta = (const ThreadArg *)arg;
    uint64_t seed = UINT64_C(0x9e3779b97f4a7c15) ^
                    ((uint64_t)(unsigned)ta->id * UINT64_C(0x100000001b3));
    Slot slots[THREAD_SLOTS];
    memset(slots, 0, sizeof(slots));

    for (int op = 0; op < THREAD_OPS; op++) {
        size_t idx = rng_range(&seed, THREAD_SLOTS);
        Slot *s = &slots[idx];
        uint64_t r = rng_next(&seed);

        if (s->p != NULL) {
            if (!pattern_ok(s->p, s->len, s->pat)) {
                atomic_fetch_add(&g_thread_failures, 1);
            }
            if ((r & 7u) == 0) {
                size_t oldlen = s->len;
                unsigned char oldpat = s->pat;
                size_t newsize = 1u + rng_range(&seed, 2048u);
                unsigned char newpat = (unsigned char)(rng_next(&seed) & 0xFFu);
                unsigned char *np = (unsigned char *)myalloc_realloc(s->p, newsize);
                if (np == NULL) {
                    atomic_fetch_add(&g_thread_failures, 1);
                    continue;
                }
                size_t common = (oldlen < newsize) ? oldlen : newsize;
                if (!pattern_ok(np, common, oldpat)) {
                    atomic_fetch_add(&g_thread_failures, 1);
                }
                memset(np, newpat, newsize);
                s->p = np;
                s->len = newsize;
                s->pat = newpat;
            } else {
                myalloc_free(s->p);
                s->p = NULL;
                s->len = 0;
                s->pat = 0;
            }
        } else if ((r & 3u) != 0) {
            size_t len = 1u + rng_range(&seed, (r % 61u == 0) ? 90000u : 2048u);
            unsigned char pat = (unsigned char)(rng_next(&seed) & 0xFFu);
            unsigned char *p = (unsigned char *)myalloc_alloc(len);
            if (p == NULL) {
                atomic_fetch_add(&g_thread_failures, 1);
                continue;
            }
            memset(p, pat, len);
            s->p = p;
            s->len = len;
            s->pat = pat;
        }
    }

    for (size_t i = 0; i < THREAD_SLOTS; i++) {
        Slot *s = &slots[i];
        if (s->p != NULL) {
            if (!pattern_ok(s->p, s->len, s->pat)) {
                atomic_fetch_add(&g_thread_failures, 1);
            }
            myalloc_free(s->p);
        }
    }
    return NULL;
}

static void test_threads(void)
{
    destroy_and_check_clean();
    atomic_store(&g_thread_failures, 0);

    pthread_t tids[THREAD_COUNT];
    ThreadArg args[THREAD_COUNT];
    int created[THREAD_COUNT];
    for (int i = 0; i < THREAD_COUNT; i++) {
        args[i].id = i;
        created[i] = (pthread_create(&tids[i], NULL, thread_worker, &args[i]) == 0);
        CHECK(created[i] == 1);
    }
    for (int i = 0; i < THREAD_COUNT; i++) {
        if (created[i]) {
            CHECK(pthread_join(tids[i], NULL) == 0);
        }
    }

    CHECK(atomic_load(&g_thread_failures) == 0);
    myalloc_stats_t st;
    myalloc_stats(&st);
    CHECK(st.live_blocks == 0);
    CHECK(st.allocated_bytes == 0);
    CHECK(st.large_blocks == 0);
    CHECK(myalloc_check() == 0);
    myalloc_destroy();
}

/* ------------------------------------------------------------------ */
/* Debug-only checks: poisoning, canary layout                        */
/* ------------------------------------------------------------------ */

#ifdef MYALLOC_DEBUG
static void test_debug_poison(void)
{
    destroy_and_check_clean();
    unsigned char *p = (unsigned char *)myalloc_alloc(64);
    CHECK(p != NULL);
    if (p != NULL) {
        size_t u = myalloc_usable_size(p);
        CHECK(u >= 64);
        memset(p, 0xAA, u);
        myalloc_free(p);

        unsigned char *q = (unsigned char *)myalloc_alloc(64);
        CHECK(q == p);
        if (q != NULL) {
            /* The first 16 payload bytes hold free-list links; the rest of
             * the payload is poisoned while free and left untouched on
             * reuse. */
            int all_poison = 1;
            for (size_t i = 16; i < u; i++) {
                if (q[i] != 0xDD) {
                    all_poison = 0;
                }
            }
            CHECK(all_poison);
            CHECK(myalloc_check() == 0);
            myalloc_free(q);
        }
    }
    CHECK(myalloc_check() == 0);
    myalloc_destroy();
}
#endif

int main(void)
{
    printf("myalloc test suite (%s build)\n",
#ifdef MYALLOC_DEBUG
           "debug"
#else
           "release"
#endif
    );

    test_alignment_and_usable();
    test_zero_size_semantics();
    test_calloc();
    test_large_allocations();
    test_realloc_semantics();
    test_coalescing_and_reuse();
    test_limit_and_oom();
    test_chunk_growth();
    test_random_fragmentation();
    test_threads();
    test_fork_checks();
#ifdef MYALLOC_DEBUG
    test_debug_poison();
#endif

    myalloc_destroy();
    if (g_failures != 0) {
        fprintf(stderr, "FAILED: %d failure(s) out of %d checks\n", g_failures, g_checks);
        return 1;
    }
    printf("All tests passed: %d checks\n", g_checks);
    return 0;
}
