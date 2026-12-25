#include "myalloc.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void print_stats(const char *label)
{
    myalloc_stats_t st;
    myalloc_stats(&st);
    printf("%-22s chunks=%zu mapped=%zu B  live=%zu  allocated=%zu B  free=%zu B in %zu blocks\n",
           label, st.chunks, st.mapped_bytes, st.live_blocks, st.allocated_bytes,
           st.free_bytes, st.free_blocks);
}

static int check_ok(const char *where)
{
    int rc = myalloc_check();
    if (rc != 0) {
        fprintf(stderr, "myalloc_check failed at %s\n", where);
    }
    return rc == 0;
}

int main(void)
{
    myalloc_destroy();
    print_stats("initial");

    /* 1. Trace-backed dynamic array: calloc + realloc growth. */
    size_t cap = 8;
    size_t len = 0;
    int *values = (int *)myalloc_calloc(cap, sizeof(*values));
    if (values == NULL) {
        perror("myalloc_calloc");
        return 1;
    }
    for (int i = 0; i < 40; i++) {
        if (len == cap) {
            cap *= 2;
            int *grown = (int *)myalloc_realloc(values, cap * sizeof(*values));
            if (grown == NULL) {
                perror("myalloc_realloc");
                myalloc_free(values);
                return 1;
            }
            values = grown;
        }
        values[len++] = i * i;
    }
    long long sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum += values[i];
    }
    printf("array: %zu ints in capacity %zu, sum=%lld, usable=%zu B\n",
           len, cap, sum, myalloc_usable_size(values));

    /* 2. A short string allocated from the arena. */
    const char *greeting = "hello from myalloc";
    char *copy = (char *)myalloc_alloc(strlen(greeting) + 1);
    if (copy == NULL) {
        perror("myalloc_alloc");
        myalloc_free(values);
        return 1;
    }
    memcpy(copy, greeting, strlen(greeting) + 1);
    printf("string: \"%s\" (usable=%zu B)\n", copy, myalloc_usable_size(copy));

    /* 3. A large allocation gets its own mmap mapping. */
    size_t large_size = 512u * 1024u;
    unsigned char *large = (unsigned char *)myalloc_alloc(large_size);
    if (large == NULL) {
        perror("myalloc_alloc large");
        myalloc_free(copy);
        myalloc_free(values);
        return 1;
    }
    memset(large, 0x5A, large_size);
    printf("large: %zu B requested, %zu B usable (dedicated mmap)\n",
           large_size, myalloc_usable_size(large));

    print_stats("while live");
    if (!check_ok("live allocations")) {
        return 1;
    }

    /* 4. The limit is enforced gracefully: NULL + ENOMEM, no corruption. */
    myalloc_stats_t st;
    myalloc_stats(&st);
    myalloc_set_limit(st.mapped_bytes + 4096u);
    errno = 0;
    void *too_big = myalloc_alloc(1024u * 1024u);
    printf("limit test: alloc(1 MiB) with mapped+4 KiB limit -> %s (errno=%d)\n",
           too_big == NULL ? "NULL" : "unexpected pointer", errno);
    if (too_big == NULL) {
        myalloc_set_limit(SIZE_MAX);
    } else {
        myalloc_free(too_big);
    }
    myalloc_set_limit(SIZE_MAX);

    /* 5. Free everything and release the arenas. */
    myalloc_free(large);
    myalloc_free(copy);
    myalloc_free(values);
    print_stats("after frees");
    if (!check_ok("after frees")) {
        return 1;
    }

    myalloc_destroy();
    print_stats("after destroy");
    return check_ok("after destroy") ? 0 : 1;
}
