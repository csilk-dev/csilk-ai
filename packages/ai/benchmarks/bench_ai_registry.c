#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "csilk/csilk.h"
#include "csilk/drivers/ai.h"
#include "csilk/core/sync.h"

#define LOOKUP_ITERS 10000
#define NUM_THREADS 8
#define THREAD_ITERS 500

static void*
bench_mock_init(const char* api_key, const char* base_url)
{
    (void)api_key;
    (void)base_url;
    return (void*)0x1;
}

static int
bench_mock_chat(void* state, const csilk_ai_chat_request_t* req, csilk_ai_chat_response_t* res)
{
    (void)state;
    (void)req;
    res->content = strdup("bench_ok");
    res->total_tokens = 2;
    return 0;
}

static void
bench_mock_free(void* state)
{
    (void)state;
}

static const csilk_ai_driver_t s_bench_mock_driver = {
    .name = "bench_mock",
    .init = bench_mock_init,
    .chat = bench_mock_chat,
    .embeddings = NULL,
    .free = bench_mock_free,
};

static double
timeval_sec(struct timespec* start, struct timespec* end)
{
    return (double)(end->tv_sec - start->tv_sec)
           + (double)(end->tv_nsec - start->tv_nsec) / 1e9;
}

static void
bench_sequential_new_free(void)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < LOOKUP_ITERS; i++) {
        csilk_ai_t* ai = csilk_ai_new("bench_mock", "key", "http://localhost");
        csilk_ai_free(ai);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double sec = timeval_sec(&t0, &t1);
    printf("  sequential new/free: %d iters in %.3f s (%.0f ops/s)\n",
           LOOKUP_ITERS, sec, LOOKUP_ITERS / sec);
}

typedef struct {
    int thread_id;
} bench_thread_arg_t;

static void
bench_thread_func(void* arg)
{
    bench_thread_arg_t* a = (bench_thread_arg_t*)arg;
    (void)a;
    for (int i = 0; i < THREAD_ITERS; i++) {
        csilk_ai_t* ai = csilk_ai_new("bench_mock", "key", "http://localhost");
        csilk_ai_free(ai);
    }
}

static void
bench_concurrent_new_free(void)
{
    struct timespec t0, t1;
    csilk_thread_t threads[NUM_THREADS];
    bench_thread_arg_t args[NUM_THREADS];

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < NUM_THREADS; i++) {
        args[i].thread_id = i;
        csilk_thread_create(&threads[i], bench_thread_func, &args[i]);
    }
    for (int i = 0; i < NUM_THREADS; i++) {
        csilk_thread_join(&threads[i]);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);

    double sec = timeval_sec(&t0, &t1);
    int total = NUM_THREADS * THREAD_ITERS;
    printf("  concurrent new/free: %d threads x %d iters = %d ops in %.3f s (%.0f ops/s)\n",
           NUM_THREADS, THREAD_ITERS, total, sec, total / sec);
}

int
main(void)
{
    csilk_ai_register_driver(&s_bench_mock_driver);

    printf("bench_ai_registry:\n");
    bench_sequential_new_free();
    bench_concurrent_new_free();
    printf("bench_ai_registry: done\n");
    return 0;
}
