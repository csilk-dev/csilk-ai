#if defined(_WIN32) && !defined(__CYGWIN__)
#include <stdio.h>
int main(void)
{
    printf("SKIP: test_ai_thread_safety requires POSIX features (not ported to Windows)\n");
    return 0;
}
#else

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csilk/csilk.h"
#include "csilk/drivers/ai.h"
#include "csilk/core/sync.h"

#define NUM_THREADS 8
#define ITERS_PER_THREAD 200

static volatile int g_mock_chat_calls = 0;

static void*
ts_mock_init(const char* api_key, const char* base_url)
{
    (void)api_key;
    (void)base_url;
    return (void*)0x1;
}

static int
ts_mock_chat(void* state, const csilk_ai_chat_request_t* req, csilk_ai_chat_response_t* res)
{
    (void)state;
    (void)req;
    __atomic_add_fetch(&g_mock_chat_calls, 1, __ATOMIC_RELAXED);
    res->content = strdup("ts_mock_ok");
    res->prompt_tokens = 1;
    res->completion_tokens = 1;
    res->total_tokens = 2;
    return 0;
}

static void
ts_mock_free(void* state)
{
    (void)state;
}

static const csilk_ai_driver_t s_ts_mock_driver = {
    .name = "ts_mock",
    .init = ts_mock_init,
    .chat = ts_mock_chat,
    .embeddings = NULL,
    .free = ts_mock_free,
};

/* ── Test 1: concurrent csilk_ai_new() / csilk_ai_free() ────────────── */

typedef struct {
    int thread_id;
} newfree_arg_t;

static void
thread_newfree(void* arg)
{
    newfree_arg_t* a = (newfree_arg_t*)arg;
    (void)a;
    for (int i = 0; i < ITERS_PER_THREAD; i++) {
        csilk_ai_t* ai = csilk_ai_new("ts_mock", "key", "http://localhost");
        assert(ai != NULL);
        csilk_ai_free(ai);
    }
}

static void
test_concurrent_new_free(void)
{
    printf("  [1] %d threads x %d new/free cycles...\n", NUM_THREADS, ITERS_PER_THREAD);
    csilk_thread_t threads[NUM_THREADS];
    newfree_arg_t  args[NUM_THREADS];

    for (int i = 0; i < NUM_THREADS; i++) {
        args[i].thread_id = i;
        assert(csilk_thread_create(&threads[i], thread_newfree, &args[i]) == 0);
    }
    for (int i = 0; i < NUM_THREADS; i++) {
        csilk_thread_join(&threads[i]);
    }
    printf("  [1] PASS\n");
}

/* ── Test 2: concurrent csilk_ai_chat() on one handle ───────────────── */

typedef struct {
    csilk_ai_t* ai;
    int         thread_id;
} chat_arg_t;

static void
thread_chat(void* arg)
{
    chat_arg_t* a = (chat_arg_t*)arg;
    for (int i = 0; i < ITERS_PER_THREAD; i++) {
        csilk_ai_chat_request_t req = {
            .model = "ts-mock",
            .user = "test",
        };
        csilk_ai_chat_response_t res = {0};
        int rc = csilk_ai_chat(a->ai, &req, &res);
        assert(rc == 0);
        assert(res.content != NULL);
        assert(strcmp(res.content, "ts_mock_ok") == 0);
        free(res.content);
    }
}

static void
test_concurrent_chat(void)
{
    printf("  [2] %d threads x %d chat calls on shared handle...\n", NUM_THREADS, ITERS_PER_THREAD);
    g_mock_chat_calls = 0;

    csilk_ai_t* ai = csilk_ai_new("ts_mock", "key", "http://localhost");
    assert(ai != NULL);

    csilk_thread_t threads[NUM_THREADS];
    chat_arg_t     args[NUM_THREADS];

    for (int i = 0; i < NUM_THREADS; i++) {
        args[i].ai = ai;
        args[i].thread_id = i;
        assert(csilk_thread_create(&threads[i], thread_chat, &args[i]) == 0);
    }
    for (int i = 0; i < NUM_THREADS; i++) {
        csilk_thread_join(&threads[i]);
    }

    assert(g_mock_chat_calls == NUM_THREADS * ITERS_PER_THREAD);
    csilk_ai_free(ai);
    printf("  [2] PASS (%d chat calls serialized)\n", g_mock_chat_calls);
}

/* ── Test 3: concurrent register_driver + find_driver ───────────────── */

static const csilk_ai_driver_t s_extra_drivers[] = {
    { .name = "ts_extra_a", .init = ts_mock_init, .chat = ts_mock_chat, .embeddings = NULL, .free = ts_mock_free },
    { .name = "ts_extra_b", .init = ts_mock_init, .chat = ts_mock_chat, .embeddings = NULL, .free = ts_mock_free },
    { .name = "ts_extra_c", .init = ts_mock_init, .chat = ts_mock_chat, .embeddings = NULL, .free = ts_mock_free },
    { .name = "ts_extra_d", .init = ts_mock_init, .chat = ts_mock_chat, .embeddings = NULL, .free = ts_mock_free },
};

static void
thread_register_and_find(void* arg)
{
    int idx = *(int*)arg;
    csilk_ai_register_driver(&s_extra_drivers[idx % 4]);

    for (int i = 0; i < 50; i++) {
        csilk_ai_t* ai = csilk_ai_new("ts_mock", "key", "http://localhost");
        assert(ai != NULL);
        csilk_ai_free(ai);
    }
}

static void
test_concurrent_register_and_find(void)
{
    printf("  [3] concurrent register + find across %d threads...\n", NUM_THREADS);
    csilk_thread_t threads[NUM_THREADS];
    int            indices[NUM_THREADS];

    for (int i = 0; i < NUM_THREADS; i++) {
        indices[i] = i;
        assert(csilk_thread_create(&threads[i], thread_register_and_find, &indices[i]) == 0);
    }
    for (int i = 0; i < NUM_THREADS; i++) {
        csilk_thread_join(&threads[i]);
    }
    printf("  [3] PASS\n");
}

/* ── main ───────────────────────────────────────────────────────────── */

int
main(void)
{
    csilk_ai_register_driver(&s_ts_mock_driver);

    printf("test_ai_thread_safety:\n");
    test_concurrent_new_free();
    test_concurrent_chat();
    test_concurrent_register_and_find();
    printf("test_ai_thread_safety: ALL PASS\n");
    return 0;
}

#endif /* !_WIN32 */
