#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csilk/csilk.h"
#include "csilk/drivers/ai.h"
#include "csilk/drivers/ai/tool_registry.h"

void
test_ai_init()
{
    printf("Testing AI initialization...\n");
    static const char* const keyed_drivers[] = {
        "openai",
        "openai_responses",
        "anthropic",
        "claude",
        "gemini",
        "dashscope",
    };
    for (size_t i = 0; i < sizeof(keyed_drivers) / sizeof(keyed_drivers[0]); i++) {
        csilk_ai_t* ai = csilk_ai_new(keyed_drivers[i], "mock-key", nullptr);
        assert(ai != nullptr);
        csilk_ai_free(ai);
    }

    csilk_ai_t* ollama = csilk_ai_new("ollama", nullptr, nullptr);
    assert(ollama != nullptr);
    csilk_ai_free(ollama);
    printf("AI initialization passed\n");
}

void
test_ai_invalid_driver()
{
    printf("Testing invalid AI driver...\n");
    csilk_ai_t* ai = csilk_ai_new("non-existent", "key", nullptr);
    assert(ai == nullptr);
    printf("Invalid AI driver test passed\n");
}

static void*
bad_driver_init(const char* api_key, const char* base_url)
{
    (void)api_key;
    (void)base_url;
    return (void*)1;
}

static void*
async_copy_init(const char* api_key, const char* base_url)
{
    (void)api_key;
    (void)base_url;
    return (void*)1;
}

static int
async_copy_chat(void* state, const csilk_ai_chat_request_t* req, csilk_ai_chat_response_t* res)
{
    (void)state;
    assert(req->reasoning_effort != NULL && strcmp(req->reasoning_effort, "high") == 0);
    assert(req->stop_count == 1 && req->stop != NULL && strcmp(req->stop[0], "STOP") == 0);
    assert(req->tool_count == 1 && req->tools != NULL);
    assert(req->tools[0].type != NULL && strcmp(req->tools[0].type, "function") == 0);
    assert(req->tools[0].function.name != NULL &&
           strcmp(req->tools[0].function.name, "lookup") == 0);
    assert(req->tools[0].function.description != NULL &&
           strcmp(req->tools[0].function.description, "desc") == 0);
    res->content = strdup("ok");
    return 0;
}

static void
async_copy_done(int status, csilk_ai_chat_response_t* res, void* user_data)
{
    (void)res;
    *(int*)user_data = (status == 0) ? 1 : -1;
}

static void
test_ai_guards_and_async_deepcopy(void)
{
    /* NULL driver name must not segfault */
    assert(csilk_ai_new(NULL, "key", NULL) == nullptr);

    /* Driver missing chat() must be rejected */
    static const csilk_ai_driver_t bad_drv = {
        .name = "bad_missing_chat",
        .init = bad_driver_init,
        .chat = NULL,
    };
    csilk_ai_register_driver(&bad_drv);
    assert(csilk_ai_new("bad_missing_chat", "k", NULL) == nullptr);

    /* Double-free safety on response helpers */
    csilk_ai_chat_response_t cres = {0};
    cres.content = strdup("hello");
    cres.error_message = strdup("err");
    csilk_ai_chat_response_free(&cres);
    csilk_ai_chat_response_free(&cres);

    csilk_ai_embeddings_response_t eres = {0};
    eres.values = calloc(2, sizeof(float));
    eres.error_message = strdup("err");
    csilk_ai_embeddings_response_free(&eres);
    csilk_ai_embeddings_response_free(&eres);

    /* Async chat must deep-copy reasoning_effort, stop, and tools */
    static const csilk_ai_driver_t copy_drv = {
        .name = "test_async_copy",
        .init = async_copy_init,
        .chat = async_copy_chat,
    };
    csilk_ai_register_driver(&copy_drv);
    csilk_ai_t* ai = csilk_ai_new("test_async_copy", NULL, NULL);
    assert(ai != nullptr);

    char               effort[] = "high";
    char               stop_tok[] = "STOP";
    const char*        stops[1] = {stop_tok};
    char               ttype[] = "function";
    char               tname[] = "lookup";
    char               tdesc[] = "desc";
    csilk_json_t*      schema = csilk_json_parse("{\"type\":\"object\"}");
    csilk_ai_tool_t    tool = {.type = ttype,
                               .function = {.name = tname,
                                            .description = tdesc,
                                            .parameters_json = schema}};
    csilk_ai_message_t msg = {.role = "user", .content = "hi"};
    csilk_ai_chat_request_t req = {0};
    req.model = "m";
    req.messages = &msg;
    req.message_count = 1;
    req.reasoning_effort = effort;
    req.stop = stops;
    req.stop_count = 1;
    req.tools = &tool;
    req.tool_count = 1;

    int done = 0;
    csilk_ai_chat_async(ai, &req, async_copy_done, &done);

    /* Immediately mutate/free caller buffers before the loop runs the worker */
    memset(effort, 'X', sizeof(effort) - 1);
    memset(stop_tok, 'Y', sizeof(stop_tok) - 1);
    memset(ttype, 'Z', sizeof(ttype) - 1);
    memset(tname, 'W', sizeof(tname) - 1);
    memset(tdesc, 'V', sizeof(tdesc) - 1);
    csilk_json_free(schema);

    csilk_io_run(csilk_io_default_loop(), CSILK_IO_RUN_DEFAULT);
    assert(done == 1);
    csilk_ai_free(ai);
    printf("AI guards and async deep-copy test passed\n");
}

static char*
dummy_tool_fn(const char* args_json, void* user_data)
{
    (void)user_data;
    return strdup(args_json ? args_json : "{}");
}

static void
test_tool_registry_and_context_hardening(void)
{
    csilk_ai_tool_registry_t* reg = csilk_ai_tool_registry_new();
    assert(reg != nullptr);
    /* Invalid or non-object schema must be rejected */
    assert(csilk_ai_tool_registry_register(reg, "bad1", "d", "{bad", dummy_tool_fn, NULL) == -1);
    assert(csilk_ai_tool_registry_register(reg, "bad2", "d", "[]", dummy_tool_fn, NULL) == -1);
    assert(csilk_ai_tool_registry_register(
               reg, "ok", "d", "{\"type\":\"object\",\"required\":[\"a\\\"b\"]}", dummy_tool_fn,
               NULL) == 0);

    /* Non-object args must be rejected */
    char* r1 = csilk_ai_tool_dispatch(reg, "ok", "[]");
    assert(r1 && strstr(r1, "invalid JSON arguments") != NULL);
    free(r1);
    char* r2 = csilk_ai_tool_dispatch(reg, "ok", "null");
    assert(r2 && strstr(r2, "invalid JSON arguments") != NULL);
    free(r2);

    /* Missing required parameter containing quotes must stay valid JSON */
    char*         r3 = csilk_ai_tool_dispatch(reg, "ok", "{}");
    csilk_json_t* j3 = csilk_json_parse(r3);
    assert(j3 != nullptr && csilk_json_get(j3, "error") != nullptr);
    csilk_json_free(j3);
    free(r3);
    csilk_ai_tool_registry_free(reg);

    /* Sliding window must evict assistant(tool_calls)+tool pairs atomically */
    csilk_ai_context_t* ctx = csilk_ai_context_new(3);
    assert(ctx != nullptr);
    csilk_ai_tool_call_t     tc = {.id = "c1", .name = "fn", .arguments = "{}"};
    csilk_ai_chat_response_t resp = {.content = "", .tool_calls = &tc, .tool_call_count = 1};
    csilk_ai_context_add_tool_result(ctx, &resp);
    csilk_ai_context_add(ctx, "user", "next");
    csilk_ai_context_add(ctx, "assistant", "reply");
    assert(ctx->count <= 3);
    assert(ctx->count == 0 || strcmp(ctx->messages[0].role, "tool") != 0);
    csilk_ai_context_free(ctx);
    printf("Tool registry and context hardening test passed\n");
}

int
main()
{
    test_ai_init();
    test_ai_invalid_driver();
    test_ai_guards_and_async_deepcopy();
    test_tool_registry_and_context_hardening();
    printf("test_ai: ALL PASSED\n");
    return 0;
}
