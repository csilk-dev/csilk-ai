#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <csilk/core/sys_io.h>

#include "test_port.h"
#include "csilk/workflow/workflow.h"

static int g_attempts = 0;
static int g_done = 0;

/* --- Handlers --- */

csilk_data_t*
flakey_handler(csilk_wf_ctx_t* ctx, csilk_data_t* input, void* user_data)
{
    (void)input;
    (void)user_data;
    g_attempts++;
    printf("[FlakeyNode] Attempt %d\n", g_attempts);

    if (g_attempts < 3) {
        printf("[FlakeyNode] Failing deliberately\n");
        return nullptr;
    }

    printf("[FlakeyNode] Succeeding on attempt %d!\n", g_attempts);
    return csilk_wf_data_new(ctx, "text", csilk_wf_strdup(ctx, "success"));
}

void
on_retry_complete(csilk_data_t* result)
{
    assert(result != nullptr);
    assert(strcmp((char*)result->value, "success") == 0);
    g_done = 1;
}

void
test_workflow_automatic_retries()
{
    printf("Testing automatic node retries...\n");
    g_attempts = 0;
    g_done = 0;

    csilk_wf_t* wf = csilk_wf_new("retry_wf");

    csilk_wf_node_t* n1 = csilk_wf_add(wf, "flakey", flakey_handler, nullptr);
    csilk_wf_node_set_retry(n1, 3, 50); // 3 retries, 50ms delay

    csilk_wf_node_set_entry(n1, 1);

    csilk_wf_run(wf, nullptr, on_retry_complete);

    /* Use CSILK_IO_RUN_ONCE to avoid indefinite blocking if timers hang */
    for (int i = 0; i < 100; i++) {
        csilk_io_run(csilk_io_default_loop(), CSILK_IO_RUN_ONCE);
        if (g_done) {
            break;
        }
    }

    assert(g_attempts == 3);
    assert(g_done == 1);

    csilk_wf_free(wf);
    printf("test_workflow_automatic_retries: PASS\n");
}

static _Atomic int g_timeout_retry_attempts = 0;
static int         g_timeout_retry_done = 0;

static csilk_data_t*
timeout_then_succeed_handler(csilk_wf_ctx_t* ctx, csilk_data_t* input, void* user_data)
{
    (void)input;
    (void)user_data;
    int attempt = atomic_fetch_add(&g_timeout_retry_attempts, 1) + 1;
    if (attempt == 1) {
        csilk_test_usleep(200000); /* exceed 80ms timeout on attempt 1 */
        return csilk_wf_data_new(ctx, "text", csilk_wf_strdup(ctx, "too_late"));
    }
    return csilk_wf_data_new(ctx, "text", csilk_wf_strdup(ctx, "recovered"));
}

static void
on_timeout_retry_done(csilk_data_t* result)
{
    assert(result != nullptr);
    assert(strcmp((char*)result->value, "recovered") == 0);
    g_timeout_retry_done = 1;
}

static void
test_workflow_timeout_then_retry(void)
{
    printf("Testing timeout reset on retry...\n");
    atomic_store(&g_timeout_retry_attempts, 0);
    g_timeout_retry_done = 0;

    csilk_wf_t*      wf = csilk_wf_new("timeout_retry_wf");
    csilk_wf_node_t* n1 = csilk_wf_add(wf, "flakey_to", timeout_then_succeed_handler, nullptr);
    csilk_wf_node_set_timeout(n1, 80);
    csilk_wf_node_set_retry(n1, 2, 20);
    csilk_wf_node_set_entry(n1, 1);

    csilk_wf_run(wf, nullptr, on_timeout_retry_done);
    for (int i = 0; i < 100; i++) {
        csilk_io_run(csilk_io_default_loop(), CSILK_IO_RUN_ONCE);
        if (g_timeout_retry_done) {
            break;
        }
    }
    assert(atomic_load(&g_timeout_retry_attempts) == 2);
    assert(g_timeout_retry_done == 1);
    csilk_wf_free(wf);
    printf("test_workflow_timeout_then_retry: PASS\n");
}

int
main()
{
    test_workflow_automatic_retries();
    test_workflow_timeout_then_retry();
    return 0;
}
