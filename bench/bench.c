/*
 * myalloc vs glibc malloc micro-benchmarks.
 *
 * Build: make bench/bench
 * Run:   ./bench/bench    (or: make bench)
 *
 * Reports the median of REPS measured runs after WARMUP warmup runs.
 * "speedup" is glibc_time / myalloc_time: > 1 means myalloc is faster.
 */

#include "myalloc.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WARMUP 1
#define REPS 5

typedef struct Api {
    const char *name;
    void *(*alloc)(size_t);
    void *(*realloc)(void *, size_t);
    void (*free)(void *);
} Api;

static const Api g_glibc = {"glibc", malloc, realloc, free};
static const Api g_myalloc = {"myalloc", myalloc_alloc, myalloc_realloc, myalloc_free};

static volatile long long g_sink = 0;
static volatile unsigned char g_byte_sink = 0;

static uint64_t now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        exit(1);
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static uint64_t rng_next(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static inline void touch(void *p, size_t size, unsigned char value)
{
    volatile unsigned char *b = (volatile unsigned char *)p;
    b[0] = value;
    b[size - 1] = (unsigned char)(value ^ 0x5Au);
}

static void fatal(const char *what)
{
    fprintf(stderr, "bench: %s failed\n", what);
    exit(1);
}

static uint64_t median_u64(uint64_t *values, int n)
{
    for (int i = 1; i < n; i++) {
        uint64_t key = values[i];
        int j = i - 1;
        while (j >= 0 && values[j] > key) {
            values[j + 1] = values[j];
            j--;
        }
        values[j + 1] = key;
    }
    return values[n / 2];
}

/* (a) Fixed-size small allocations: allocate N blocks, then free them all. */
static uint64_t run_fixed(const Api *api, size_t n, size_t bsize)
{
    void **slots = malloc(n * sizeof(*slots));
    if (slots == NULL) {
        fatal("malloc slots");
    }

    uint64_t t0 = now_ns();
    for (size_t i = 0; i < n; i++) {
        void *p = api->alloc(bsize);
        if (p == NULL) {
            fatal("fixed alloc");
        }
        touch(p, bsize, (unsigned char)i);
        slots[i] = p;
    }
    for (size_t i = 0; i < n; i++) {
        api->free(slots[i]);
    }
    uint64_t t1 = now_ns();
    free(slots);
    return t1 - t0;
}

/* (b) Random mixed sizes with a bounded live set of `slots_n` pointers. */
static uint64_t run_random(const Api *api, size_t slots_n, size_t ops)
{
    static const size_t sizes[] = {
        8, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024
    };
    const size_t nsizes = sizeof(sizes) / sizeof(sizes[0]);
    void **slots = calloc(slots_n, sizeof(*slots));
    if (slots == NULL) {
        fatal("calloc slots");
    }

    uint64_t rng = UINT64_C(0xd1b54a32d192ed03);
    uint64_t t0 = now_ns();
    for (size_t op = 0; op < ops; op++) {
        uint64_t r1 = rng_next(&rng);
        uint64_t r2 = rng_next(&rng);
        size_t idx = (size_t)(r1 % (uint64_t)slots_n);
        if (slots[idx] != NULL) {
            api->free(slots[idx]);
            slots[idx] = NULL;
        }
        if ((r2 & 3u) != 0) {
            size_t len = sizes[(size_t)((r2 >> 8) % (uint64_t)nsizes)];
            void *p = api->alloc(len);
            if (p == NULL) {
                fatal("random alloc");
            }
            touch(p, len, (unsigned char)op);
            slots[idx] = p;
        }
    }
    for (size_t i = 0; i < slots_n; i++) {
        if (slots[i] != NULL) {
            api->free(slots[i]);
        }
    }
    uint64_t t1 = now_ns();
    free(slots);
    return t1 - t0;
}

/* (c) Growing an int vector by doubling capacity with realloc. */
static uint64_t run_grow(const Api *api, size_t n_elems)
{
    uint64_t t0 = now_ns();
    size_t cap = 16;
    int *arr = (int *)api->realloc(NULL, cap * sizeof(int));
    if (arr == NULL) {
        fatal("grow initial realloc");
    }
    for (size_t i = 0; i < n_elems; i++) {
        if (i == cap) {
            cap *= 2;
            int *next = (int *)api->realloc(arr, cap * sizeof(int));
            if (next == NULL) {
                fatal("grow realloc");
            }
            arr = next;
        }
        arr[i] = (int)(i * 2654435761u);
    }
    uint64_t t1 = now_ns();

    long long checksum = 0;
    for (size_t i = 0; i < n_elems; i++) {
        checksum += arr[i];
    }
    g_sink ^= checksum;
    api->free(arr);
    return t1 - t0;
}

/* (d) Multithreaded fixed-size batches (shared allocator). */
#define MT_THREADS 4
#define MT_BATCH 1024
#define MT_ITERS 100

typedef struct MtArg {
    const Api *api;
    unsigned char sink;
} MtArg;

static void *mt_worker(void *arg)
{
    MtArg *ma = (MtArg *)arg;
    void *slots[MT_BATCH];
    unsigned char acc = 0;

    for (int it = 0; it < MT_ITERS; it++) {
        for (int i = 0; i < MT_BATCH; i++) {
            void *p = ma->api->alloc(64);
            if (p == NULL) {
                fatal("mt alloc");
            }
            touch(p, 64, (unsigned char)(it + i));
            slots[i] = p;
        }
        for (int i = 0; i < MT_BATCH; i++) {
            volatile unsigned char *vp = (volatile unsigned char *)slots[i];
            acc ^= vp[0];
            ma->api->free(slots[i]);
        }
    }
    ma->sink = acc;
    return NULL;
}

static uint64_t run_mt(const Api *api)
{
    pthread_t tids[MT_THREADS];
    MtArg args[MT_THREADS];
    unsigned char sum = 0;

    uint64_t t0 = now_ns();
    for (int i = 0; i < MT_THREADS; i++) {
        args[i].api = api;
        args[i].sink = 0;
        if (pthread_create(&tids[i], NULL, mt_worker, &args[i]) != 0) {
            fatal("pthread_create");
        }
    }
    for (int i = 0; i < MT_THREADS; i++) {
        if (pthread_join(tids[i], NULL) != 0) {
            fatal("pthread_join");
        }
        sum ^= args[i].sink;
    }
    uint64_t t1 = now_ns();
    g_byte_sink ^= sum;
    return t1 - t0;
}

typedef uint64_t (*measure_fn)(const Api *, void *);

typedef struct Row {
    const char *workload;
    const char *op_unit;
    uint64_t glibc_ns;
    uint64_t myalloc_ns;
    double ops_per_run;
    const char *ops_label;
} Row;

static void print_row(const Row *r)
{
    double g_ns_op = (double)r->glibc_ns / r->ops_per_run;
    double m_ns_op = (double)r->myalloc_ns / r->ops_per_run;
    double g_ops_s = (r->ops_per_run * 1e9) / (double)r->glibc_ns;
    double m_ops_s = (r->ops_per_run * 1e9) / (double)r->myalloc_ns;
    double speedup = (double)r->glibc_ns / (double)r->myalloc_ns;

    printf("%-34s | %12.2f | %14.2f | %13.0f | %14.0f | %8.2fx\n",
           r->workload, g_ns_op, m_ns_op, g_ops_s, m_ops_s, speedup);
}

static void run_workload(const char *name, const char *ops_label, double ops_per_run,
                         uint64_t (*run)(const Api *, void *), void *ctx)
{
    uint64_t glibc_times[REPS];
    uint64_t myalloc_times[REPS];

    for (int w = 0; w < WARMUP; w++) {
        (void)run(&g_glibc, ctx);
        (void)run(&g_myalloc, ctx);
    }
    for (int r = 0; r < REPS; r++) {
        glibc_times[r] = run(&g_glibc, ctx);
        myalloc_times[r] = run(&g_myalloc, ctx);
    }

    Row row;
    row.workload = name;
    row.op_unit = ops_label;
    row.glibc_ns = median_u64(glibc_times, REPS);
    row.myalloc_ns = median_u64(myalloc_times, REPS);
    row.ops_per_run = ops_per_run;
    row.ops_label = ops_label;
    print_row(&row);
}

typedef struct FixedCtx {
    size_t n;
    size_t bsize;
} FixedCtx;

typedef struct RandomCtx {
    size_t slots;
    size_t ops;
} RandomCtx;

typedef struct GrowCtx {
    size_t elems;
} GrowCtx;

static uint64_t measure_fixed(const Api *api, void *ctx)
{
    const FixedCtx *c = (const FixedCtx *)ctx;
    return run_fixed(api, c->n, c->bsize);
}

static uint64_t measure_random(const Api *api, void *ctx)
{
    const RandomCtx *c = (const RandomCtx *)ctx;
    return run_random(api, c->slots, c->ops);
}

static uint64_t measure_grow(const Api *api, void *ctx)
{
    const GrowCtx *c = (const GrowCtx *)ctx;
    return run_grow(api, c->elems);
}

static uint64_t measure_mt(const Api *api, void *ctx)
{
    (void)ctx;
    return run_mt(api);
}

int main(void)
{
    printf("myalloc benchmark\n");
    printf("compiler: gcc %s, build: -O2 -g, timer: CLOCK_MONOTONIC, median of %d runs (%d warmup)\n",
           __VERSION__, REPS, WARMUP);
    printf("speedup = glibc time / myalloc time (>1.00x means myalloc is faster)\n\n");

    printf("%-34s | %12s | %14s | %13s | %14s | %8s\n",
           "workload", "glibc ns/op", "myalloc ns/op", "glibc ops/s", "myalloc ops/s", "speedup");
    printf("-----------------------------------+--------------+----------------+---------------+----------------+---------\n");

    FixedCtx fixed_ctx = {200000u, 64u};
    run_workload("(a) fixed 64 B alloc+free x200k", "alloc+free pairs", 200000.0,
                 measure_fixed, &fixed_ctx);

    RandomCtx random_ctx = {1024u, 1000000u};
    run_workload("(b) random mixed, 1024 live slots", "random steps", 1000000.0,
                 measure_random, &random_ctx);

    GrowCtx grow_ctx = {1u << 20};
    run_workload("(c) growing int array via realloc", "elements appended", 1048576.0,
                 measure_grow, &grow_ctx);

    double mt_ops = (double)MT_THREADS * (double)MT_ITERS * (double)MT_BATCH;
    run_workload("(d) 4 threads, 64 B batches", "alloc+free pairs", mt_ops,
                 measure_mt, NULL);

    printf("\nOps definitions:\n");
    printf("  (a) one op = one allocation + one free pair; total time includes both passes.\n");
    printf("  (b) one op = one random step (possibly free + allocate) over a 1024-slot live set.\n");
    printf("  (c) one op = one int appended; time covers realloc-driven growth + writes.\n");
    printf("  (d) one op = one alloc+free pair across all threads (wall time).\n");

    myalloc_destroy();
    /* Keep the volatile sinks observable. */
    if (g_sink == 0x7fffffffffffffffLL && g_byte_sink == 0xFF) {
        printf("unreachable\n");
    }
    return 0;
}
