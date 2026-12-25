/**
 * @file tool_registry.c
 * @brief Self-contained AI tool registry with JSON Schema parameter validation
 *        and dispatch.
 *
 * @copyright MIT License
 */

#include "csilk/drivers/ai/tool_registry.h"
#include "csilk/core/sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char*                 name;
    char*                 description;
    csilk_json_t*         schema_obj;
    csilk_ai_tool_exec_fn fn;
    void*                 user_data;
    size_t                in_flight;
    int                   removed;
    size_t                refcount;
} tool_item_t;

struct csilk_ai_tool_registry_s {
    csilk_mutex_t mutex;
    csilk_cond_t  cond;
    tool_item_t** items;
    size_t        count;
    size_t        cap;
};

static void
tool_item_free(tool_item_t* item)
{
    if (!item) {
        return;
    }
    free(item->name);
    free(item->description);
    if (item->schema_obj) {
        csilk_json_free(item->schema_obj);
    }
    free(item);
}

static void
tool_item_unref_locked(tool_item_t* item)
{
    if (item && --item->refcount == 0) {
        tool_item_free(item);
    }
}

static ssize_t
tool_find_idx_locked(const csilk_ai_tool_registry_t* reg, const char* name)
{
    for (size_t i = 0; i < reg->count; i++) {
        if (reg->items[i] && reg->items[i]->name && strcmp(reg->items[i]->name, name) == 0) {
            return (ssize_t)i;
        }
    }
    return -1;
}

csilk_ai_tool_registry_t*
csilk_ai_tool_registry_new(void)
{
    csilk_ai_tool_registry_t* reg = calloc(1, sizeof(csilk_ai_tool_registry_t));
    if (!reg) {
        return NULL;
    }
    if (csilk_mutex_init(&reg->mutex) != 0) {
        free(reg);
        return NULL;
    }
    if (csilk_cond_init(&reg->cond) != 0) {
        csilk_mutex_destroy(&reg->mutex);
        free(reg);
        return NULL;
    }
    return reg;
}

void
csilk_ai_tool_registry_free(csilk_ai_tool_registry_t* reg)
{
    if (!reg) {
        return;
    }
    csilk_mutex_lock(&reg->mutex);
    for (size_t i = 0; i < reg->count; i++) {
        tool_item_unref_locked(reg->items[i]);
    }
    free(reg->items);
    reg->items = NULL;
    reg->count = 0;
    reg->cap = 0;
    csilk_mutex_unlock(&reg->mutex);
    csilk_cond_destroy(&reg->cond);
    csilk_mutex_destroy(&reg->mutex);
    free(reg);
}

int
csilk_ai_tool_registry_register(csilk_ai_tool_registry_t* reg,
                                const char*               name,
                                const char*               description,
                                const char*               parameters_schema_json,
                                csilk_ai_tool_exec_fn     fn,
                                void*                     user_data)
{
    if (!reg || !name || !name[0] || !fn) {
        return -1;
    }

    tool_item_t* item = calloc(1, sizeof(tool_item_t));
    if (!item) {
        return -1;
    }
    item->name = strdup(name);
    item->description = description ? strdup(description) : NULL;
    if (!item->name || (description && !item->description)) {
        tool_item_free(item);
        return -1;
    }
    if (parameters_schema_json) {
        item->schema_obj = csilk_json_parse(parameters_schema_json);
        if (!item->schema_obj || !csilk_json_is_object(item->schema_obj)) {
            tool_item_free(item);
            return -1;
        }
    }
    item->fn = fn;
    item->user_data = user_data;
    item->refcount = 1;

    csilk_mutex_lock(&reg->mutex);
    if (tool_find_idx_locked(reg, name) >= 0) {
        csilk_mutex_unlock(&reg->mutex);
        tool_item_free(item);
        return -1;
    }
    if (reg->count >= reg->cap) {
        size_t        new_cap = reg->cap ? reg->cap * 2 : 8;
        tool_item_t** new_items = realloc(reg->items, new_cap * sizeof(tool_item_t*));
        if (!new_items) {
            csilk_mutex_unlock(&reg->mutex);
            tool_item_free(item);
            return -1;
        }
        reg->items = new_items;
        reg->cap = new_cap;
    }
    reg->items[reg->count++] = item;
    csilk_mutex_unlock(&reg->mutex);
    return 0;
}

int
csilk_ai_tool_registry_unregister(csilk_ai_tool_registry_t* reg, const char* name)
{
    if (!reg || !name || !name[0]) {
        return -1;
    }
    csilk_mutex_lock(&reg->mutex);
    ssize_t idx = tool_find_idx_locked(reg, name);
    if (idx < 0) {
        csilk_mutex_unlock(&reg->mutex);
        return -1;
    }
    tool_item_t* removed = reg->items[idx];
    removed->removed = 1;
    for (size_t i = (size_t)idx; i + 1 < reg->count; i++) {
        reg->items[i] = reg->items[i + 1];
    }
    reg->count--;
    /* Drain active dispatches so callers may safely free user_data on return. */
    while (removed->in_flight > 0) {
        csilk_cond_wait(&reg->cond, &reg->mutex);
    }
    tool_item_unref_locked(removed);
    csilk_mutex_unlock(&reg->mutex);
    return 0;
}

csilk_ai_tool_t*
csilk_ai_tool_registry_export_tools(csilk_ai_tool_registry_t* reg, size_t* out_count)
{
    if (!reg || !out_count) {
        return NULL;
    }

    csilk_mutex_lock(&reg->mutex);
    size_t count = reg->count;
    if (count == 0) {
        csilk_mutex_unlock(&reg->mutex);
        *out_count = 0;
        return NULL;
    }

    csilk_ai_tool_t* tools = calloc(count, sizeof(csilk_ai_tool_t));
    if (!tools) {
        csilk_mutex_unlock(&reg->mutex);
        *out_count = 0;
        return NULL;
    }

    for (size_t i = 0; i < count; i++) {
        const tool_item_t* item = reg->items[i];
        csilk_ai_tool_t*   dst = &tools[i];
        dst->type = "function";
        dst->function.name = strdup(item->name);
        dst->function.description = item->description ? strdup(item->description) : NULL;
        dst->function.parameters_json =
            item->schema_obj ? csilk_json_copy(item->schema_obj) : csilk_json_object();
        if (!dst->function.name || (item->description && !dst->function.description) ||
            !dst->function.parameters_json) {
            csilk_mutex_unlock(&reg->mutex);
            csilk_ai_tools_free(tools, i + 1);
            *out_count = 0;
            return NULL;
        }
    }
    csilk_mutex_unlock(&reg->mutex);
    *out_count = count;
    return tools;
}

void
csilk_ai_tools_free(csilk_ai_tool_t* tools, size_t count)
{
    if (!tools) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free((void*)tools[i].function.name);
        free((void*)tools[i].function.description);
        if (tools[i].function.parameters_json) {
            csilk_json_free((csilk_json_t*)tools[i].function.parameters_json);
        }
    }
    free(tools);
}

char*
csilk_ai_tool_dispatch(csilk_ai_tool_registry_t* reg, const char* name, const char* args_json)
{
    if (!reg || !name) {
        return NULL;
    }
    if (!name[0]) {
        return strdup("{\"error\":\"tool not found\"}");
    }

    tool_item_t*          active_item = NULL;
    csilk_ai_tool_exec_fn fn = NULL;
    void*                 user_data = NULL;
    csilk_json_t*         schema_copy = NULL;
    int                   has_schema = 0;

    csilk_mutex_lock(&reg->mutex);
    ssize_t idx = tool_find_idx_locked(reg, name);
    if (idx >= 0 && reg->items[idx] && reg->items[idx]->fn) {
        active_item = reg->items[idx];
        active_item->refcount++;
        active_item->in_flight++;
        fn = active_item->fn;
        user_data = active_item->user_data;
        if (active_item->schema_obj) {
            has_schema = 1;
            schema_copy = csilk_json_copy(active_item->schema_obj);
        }
    }
    csilk_mutex_unlock(&reg->mutex);

    if (!fn) {
        return strdup("{\"error\":\"tool not found\"}");
    }

    char* result = NULL;
    if (has_schema && !schema_copy) {
        result = strdup("{\"error\":\"out of memory validating arguments\"}");
        goto done;
    }

    const char* effective_args = args_json ? args_json : "{}";
    csilk_json_t* args = csilk_json_parse(effective_args);
    if (!args || !csilk_json_is_object(args)) {
        csilk_json_free(args);
        csilk_json_free(schema_copy);
        result = strdup("{\"error\":\"invalid JSON arguments\"}");
        goto done;
    }

    /* JSON Schema required-field validation if schema is present */
    if (schema_copy) {
        csilk_json_t* required = csilk_json_get(schema_copy, "required");
        if (required && csilk_json_is_array(required)) {
            size_t n_req = csilk_json_array_size(required);
            for (size_t r = 0; r < n_req; r++) {
                csilk_json_t* req_field = csilk_json_array_get(required, r);
                const char*   fname = csilk_json_string_value(req_field);
                if (fname && !csilk_json_get(args, fname)) {
                    csilk_json_t* err_obj = csilk_json_object();
                    char*         msg = NULL;
                    size_t        mlen = strlen("missing required parameter: ") + strlen(fname) + 1;
                    msg = malloc(mlen);
                    if (err_obj && msg) {
                        snprintf(msg, mlen, "missing required parameter: %s", fname);
                        csilk_json_add_string(err_obj, "error", msg);
                        result = csilk_json_serialize(err_obj, NULL);
                    }
                    free(msg);
                    csilk_json_free(err_obj);
                    if (!result) {
                        result = strdup("{\"error\":\"missing required parameter\"}");
                    }
                    csilk_json_free(args);
                    csilk_json_free(schema_copy);
                    goto done;
                }
            }
        }
    }
    csilk_json_free(args);
    csilk_json_free(schema_copy);

    result = fn(effective_args, user_data);

done:
    csilk_mutex_lock(&reg->mutex);
    active_item->in_flight--;
    if (active_item->in_flight == 0 && active_item->removed) {
        csilk_cond_broadcast(&reg->cond);
    }
    tool_item_unref_locked(active_item);
    csilk_mutex_unlock(&reg->mutex);
    return result;
}

size_t
csilk_ai_tool_registry_get_count(csilk_ai_tool_registry_t* reg)
{
    if (!reg) {
        return 0;
    }
    csilk_mutex_lock(&reg->mutex);
    size_t count = reg->count;
    csilk_mutex_unlock(&reg->mutex);
    return count;
}
