/**
 * @file ai_context.c
 * @brief Sliding-window AI conversation context helpers.
 *
 * Extracted from ai.c.
 *
 * @copyright MIT License
 */

#include "csilk/drivers/ai.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csilk/core/log.h"

/* --- Context Helpers Implementation --- */

/** @brief Create a new conversation context with sliding-window history.
 *
 * Allocates a context struct that manages a rolling window of
 * message history. When max_history messages are reached, the
 * oldest message is evicted on each new add().
 *
 * @param max_history Maximum number of messages to retain (0 = unlimited).
 * @return A new context handle, or NULL on allocation failure.
 * @note The caller must free the handle with csilk_ai_context_free(). */
csilk_ai_context_t*
csilk_ai_context_new(size_t max_history)
{
    csilk_ai_context_t* ctx = calloc(1, sizeof(csilk_ai_context_t));
    if (ctx) {
        ctx->max_history = max_history;
        CSILK_LOG_D("Created new AI context (max_history: %zu)", max_history);
    } else {
        CSILK_LOG_E("Failed to allocate memory for new AI context");
    }
    return ctx;
}

/** @brief Add a message to the conversation context with sliding-window
 * eviction.
 *
 * Algorithm:
 * 1. If the internal message array is full, double its capacity.
 * 2. If max_history > 0 and count >= max_history, remove the oldest
 *    message (free its role and content strings, shift remaining messages
 *    left via memmove, decrement count).
 * 3. strdup the role and content, append to the message array.
 *
 * @param ctx     Conversation context.
 * @param role    Message role (e.g., "user", "assistant", "system").
 * @param content Message content text.
 * @note The role and content strings are deep-copied internally. */
static void
ai_context_free_msg(csilk_ai_message_t* m)
{
    if (!m) {
        return;
    }
    free((char*)m->role);
    free((char*)m->content);
    if (m->tool_calls) {
        for (size_t j = 0; j < m->tool_call_count; j++) {
            free(m->tool_calls[j].id);
            free(m->tool_calls[j].name);
            free(m->tool_calls[j].arguments);
        }
        free((void*)m->tool_calls);
    }
    free((char*)m->tool_call_id);
    memset(m, 0, sizeof(*m));
}

/* Evict the oldest message (and if it is an assistant message with tool_calls,
 * evict the paired following role=="tool" messages atomically so orphaned tool
 * messages are never left at index 0). */
static void
ai_context_evict_oldest(csilk_ai_context_t* ctx)
{
    if (ctx->count == 0) {
        return;
    }
    size_t drop = 1;
    if (ctx->messages[0].role && strcmp(ctx->messages[0].role, "assistant") == 0 &&
        ctx->messages[0].tool_call_count > 0) {
        while (drop < ctx->count && ctx->messages[drop].role &&
               strcmp(ctx->messages[drop].role, "tool") == 0) {
            drop++;
        }
    }
    for (size_t i = 0; i < drop; i++) {
        ai_context_free_msg(&ctx->messages[i]);
    }
    if (drop < ctx->count) {
        memmove(&ctx->messages[0],
                &ctx->messages[drop],
                sizeof(csilk_ai_message_t) * (ctx->count - drop));
        memset(&ctx->messages[ctx->count - drop], 0, sizeof(csilk_ai_message_t) * drop);
    }
    ctx->count -= drop;
}

static bool
ai_context_ensure_cap(csilk_ai_context_t* ctx, size_t needed)
{
    if (needed <= ctx->capacity) {
        return true;
    }
    if (needed > SIZE_MAX / sizeof(csilk_ai_message_t)) {
        return false;
    }
    size_t old_cap = ctx->capacity;
    size_t new_cap = old_cap == 0 ? 8 : old_cap;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2 / sizeof(csilk_ai_message_t)) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }
    csilk_ai_message_t* new_msgs = realloc(ctx->messages, sizeof(csilk_ai_message_t) * new_cap);
    if (!new_msgs) {
        return false;
    }
    memset(new_msgs + old_cap, 0, sizeof(csilk_ai_message_t) * (new_cap - old_cap));
    ctx->messages = new_msgs;
    ctx->capacity = new_cap;
    return true;
}

void
csilk_ai_context_add(csilk_ai_context_t* ctx, const char* role, const char* content)
{
    if (!ctx || !role || !content) {
        CSILK_LOG_E("Invalid arguments provided to csilk_ai_context_add");
        return;
    }

    char* role_dup = strdup(role);
    char* content_dup = strdup(content);
    if (!role_dup || !content_dup) {
        free(role_dup);
        free(content_dup);
        return;
    }

    /* Sliding window check */
    while (ctx->max_history > 0 && ctx->count >= ctx->max_history) {
        CSILK_LOG_D("AI context sliding window reached limit (%zu). Evicting oldest message.",
                    ctx->max_history);
        ai_context_evict_oldest(ctx);
    }

    if (ctx->count == SIZE_MAX || !ai_context_ensure_cap(ctx, ctx->count + 1)) {
        CSILK_LOG_E("Failed to allocate memory to expand AI context messages array");
        free(role_dup);
        free(content_dup);
        return;
    }

    memset(&ctx->messages[ctx->count], 0, sizeof(csilk_ai_message_t));
    ctx->messages[ctx->count].role = role_dup;
    ctx->messages[ctx->count].content = content_dup;
    CSILK_LOG_T("Added message to AI context. Role: '%s', Content: '%.30s...'", role, content);
    ctx->count++;
}

/** @brief Add a tool-result sequence to the context.
 *
 * Serializes the assistant response (with tool_calls) as an assistant message,
 * then appends one tool message per call result. All strings are deep-copied.
 *
 * @param ctx Conversation context.
 * @param res Chat response containing tool_calls (must have tool_call_count > 0). */
void
csilk_ai_context_add_tool_result(csilk_ai_context_t* ctx, const csilk_ai_chat_response_t* res)
{
    if (!ctx || !res || res->tool_call_count == 0 || !res->tool_calls) {
        return;
    }

    size_t add_count = res->tool_call_count;
    if (add_count > SIZE_MAX - 1 || ctx->count > SIZE_MAX - (add_count + 1)) {
        return;
    }
    size_t total_add = add_count + 1;

    while (ctx->max_history > 0 && ctx->count > 0 && ctx->count + total_add > ctx->max_history) {
        ai_context_evict_oldest(ctx);
    }

    if (!ai_context_ensure_cap(ctx, ctx->count + total_add)) {
        CSILK_LOG_E("Failed to expand AI context for tool result");
        return;
    }

    size_t start = ctx->count;
    bool   oom = false;

    /* Assistant message with deep-copied tool_calls */
    csilk_ai_message_t* ai_msg = &ctx->messages[start];
    memset(ai_msg, 0, sizeof(*ai_msg));
    ai_msg->role = strdup("assistant");
    ai_msg->content = strdup(res->content ? res->content : "");
    ai_msg->tool_calls = calloc(add_count, sizeof(csilk_ai_tool_call_t));
    if (!ai_msg->role || !ai_msg->content || !ai_msg->tool_calls) {
        oom = true;
    } else {
        ai_msg->tool_call_count = add_count;
        for (size_t i = 0; i < add_count && !oom; i++) {
            ai_msg->tool_calls[i].id = strdup(res->tool_calls[i].id ? res->tool_calls[i].id : "");
            ai_msg->tool_calls[i].name =
                strdup(res->tool_calls[i].name ? res->tool_calls[i].name : "");
            ai_msg->tool_calls[i].arguments =
                strdup(res->tool_calls[i].arguments ? res->tool_calls[i].arguments : "{}");
            if (!ai_msg->tool_calls[i].id || !ai_msg->tool_calls[i].name ||
                !ai_msg->tool_calls[i].arguments) {
                oom = true;
            }
        }
    }

    /* One tool message per call */
    for (size_t i = 0; i < add_count && !oom; i++) {
        csilk_ai_message_t* tm = &ctx->messages[start + 1 + i];
        memset(tm, 0, sizeof(*tm));
        tm->role = strdup("tool");
        tm->content = strdup("{}");
        tm->tool_call_id = strdup(res->tool_calls[i].id ? res->tool_calls[i].id : "");
        if (!tm->role || !tm->content || !tm->tool_call_id) {
            oom = true;
        }
    }

    if (oom) {
        for (size_t i = 0; i < total_add; i++) {
            ai_context_free_msg(&ctx->messages[start + i]);
        }
        return;
    }
    ctx->count += total_add;
}

/** @brief Clear all messages from the conversation context.
 *  Frees each message's role and content strings and resets the
 *  message count to zero. The internal array capacity is preserved
 *  to avoid repeated reallocation.
 *  @param ctx Conversation context (may be NULL). */
void
csilk_ai_context_clear(csilk_ai_context_t* ctx)
{
    if (!ctx) {
        return;
    }
    for (size_t i = 0; i < ctx->count; i++) {
        free((char*)ctx->messages[i].role);
        ctx->messages[i].role = NULL;
        free((char*)ctx->messages[i].content);
        ctx->messages[i].content = NULL;
        if (ctx->messages[i].tool_calls) {
            for (size_t j = 0; j < ctx->messages[i].tool_call_count; j++) {
                free(ctx->messages[i].tool_calls[j].id);
                ctx->messages[i].tool_calls[j].id = NULL;
                free(ctx->messages[i].tool_calls[j].name);
                ctx->messages[i].tool_calls[j].name = NULL;
                free(ctx->messages[i].tool_calls[j].arguments);
                ctx->messages[i].tool_calls[j].arguments = NULL;
            }
            free(ctx->messages[i].tool_calls);
            ctx->messages[i].tool_calls = NULL;
            ctx->messages[i].tool_call_count = 0;
        }
        free((char*)ctx->messages[i].tool_call_id);
        ctx->messages[i].tool_call_id = NULL;
    }
    ctx->count = 0;
}

/** @brief Free a conversation context and all associated resources.
 *  Clears messages, frees the message array, and frees the context struct.
 *  @param ctx Context to free (may be NULL). */
void
csilk_ai_context_free(csilk_ai_context_t* ctx)
{
    if (!ctx) {
        return;
    }
    CSILK_LOG_D("Freeing AI context with %zu messages", ctx->count);
    csilk_ai_context_clear(ctx);
    free(ctx->messages);
    free(ctx);
}
