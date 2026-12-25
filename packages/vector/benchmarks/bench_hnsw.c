#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vector_internal.h"

#define DIM 128
#define INSERT_COUNT 10000
#define SEARCH_COUNT 1000
#define TOP_K 10

static uint64_t rng_state = 42;

static float
next_float(void)
{
    rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (float)(rng_state >> 33) / (float)(1ULL << 31) - 1.0f;
}

static double
timeval_sec(struct timespec* start, struct timespec* end)
{
    return (double)(end->tv_sec - start->tv_sec)
           + (double)(end->tv_nsec - start->tv_nsec) / 1e9;
}

int
main(void)
{
    printf("bench_hnsw: dim=%d, insert=%d, search=%d, top_k=%d\n",
           DIM, INSERT_COUNT, SEARCH_COUNT, TOP_K);

    csilk_hnsw_index_t* idx = _csilk_hnsw_index_new_cfg(DIM, 1, 16, 200, 50);
    if (!idx) {
        fprintf(stderr, "failed to create HNSW index\n");
        return 1;
    }

    float (*vectors)[DIM] = calloc(INSERT_COUNT, sizeof(*vectors));
    char** doc_ids = calloc(INSERT_COUNT, sizeof(char*));
    for (int i = 0; i < INSERT_COUNT; i++) {
        for (int d = 0; d < DIM; d++) {
            vectors[i][d] = next_float();
        }
        doc_ids[i] = malloc(32);
        snprintf(doc_ids[i], 32, "doc_%d", i);
    }

    struct timespec t0, t1;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < INSERT_COUNT; i++) {
        _csilk_hnsw_insert(idx, doc_ids[i], vectors[i]);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);

    double insert_sec = timeval_sec(&t0, &t1);
    printf("  insert: %d vectors in %.3f s (%.0f vec/s)\n",
           INSERT_COUNT, insert_sec, INSERT_COUNT / insert_sec);

    float (*queries)[DIM] = calloc(SEARCH_COUNT, sizeof(*queries));
    for (int i = 0; i < SEARCH_COUNT; i++) {
        for (int d = 0; d < DIM; d++) {
            queries[i][d] = next_float();
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < SEARCH_COUNT; i++) {
        char**  out_ids = NULL;
        float*  out_scores = NULL;
        size_t  out_count = 0;
        _csilk_hnsw_search(idx, queries[i], TOP_K, &out_ids, &out_scores, &out_count);
        for (size_t j = 0; j < out_count; j++) {
            free(out_ids[j]);
        }
        free(out_ids);
        free(out_scores);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);

    double search_sec = timeval_sec(&t0, &t1);
    printf("  search: %d queries in %.3f s (%.0f QPS)\n",
           SEARCH_COUNT, search_sec, SEARCH_COUNT / search_sec);

    for (int i = 0; i < INSERT_COUNT; i++) {
        free(doc_ids[i]);
    }
    free(doc_ids);
    free(vectors);
    free(queries);
    _csilk_hnsw_index_free(idx);

    printf("bench_hnsw: done\n");
    return 0;
}
