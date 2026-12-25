/**
 * @file wf_monitor.c
 * @brief Workflow monitoring: WebSocket-based real-time event broadcasting.
 */

#include "../workflow_internal.h"
#include "csilk/protocols/sse.h"

/* --- Monitoring --- */

typedef struct wf_monitor_dispatch_s {
    csilk_ctx_t* ctx;
    char*        event;
    char*        json;
    size_t       len;
} wf_monitor_dispatch_t;

static void
_wf_monitor_dispatch_cb(void* arg)
{
    wf_monitor_dispatch_t* t = (wf_monitor_dispatch_t*)arg;
    if (!t) {
        return;
    }
    if (!csilk_ctx_is_closed(t->ctx)) {
        if (csilk_is_sse(t->ctx)) {
            (void)csilk_sse_send(t->ctx, t->event, t->json);
        } else {
            csilk_ws_send(t->ctx, (const uint8_t*)t->json, t->len, 0x1);
        }
    }
    csilk_ctx_unref(t->ctx);
    free(t->event);
    free(t->json);
    free(t);
}

/**
 * @brief Registers a WebSocket context client to receive real-time workflow monitor events.
 *
 * Registered monitor clients are sent structured JSON messages for event occurrences
 * (e.g. node execution starts/finishes, workflow paused/ended).
 *
 * @param wf The workflow instance.
 * @param c  Pointer to the WebSocket client context.
 */
void
csilk_wf_register_monitor(csilk_wf_t* wf, csilk_ctx_t* c)
{
    if (!wf || !c) {
        return;
    }
    csilk_mutex_lock(&wf->monitor_mutex);
    for (size_t i = 0; i < wf->monitor_count; i++) {
        if (wf->monitors[i] == c) {
            csilk_mutex_unlock(&wf->monitor_mutex);
            return;
        }
    }
    if (csilk_ctx_ref(c) <= 0) {
        csilk_mutex_unlock(&wf->monitor_mutex);
        return;
    }
    if (wf->monitor_count >= wf->monitor_capacity) {
        size_t        new_cap = wf->monitor_capacity == 0 ? 4 : wf->monitor_capacity * 2;
        csilk_ctx_t** new_monitors = realloc(wf->monitors, sizeof(csilk_ctx_t*) * new_cap);
        if (new_monitors) {
            wf->monitors = new_monitors;
            wf->monitor_capacity = new_cap;
        }
    }
    int added = 0;
    if (wf->monitor_count < wf->monitor_capacity) {
        wf->monitors[wf->monitor_count++] = c;
        added = 1;
    }
    csilk_mutex_unlock(&wf->monitor_mutex);
    if (!added) {
        csilk_ctx_unref(c);
    }
}

/**
 * @brief Unregisters a WebSocket context client from receiving workflow monitor events.
 *
 * @param wf The workflow instance.
 * @param c  Pointer to the WebSocket client context to unregister.
 */
void
csilk_wf_unregister_monitor(csilk_wf_t* wf, csilk_ctx_t* c)
{
    if (!wf || !c) {
        return;
    }
    int removed = 0;
    csilk_mutex_lock(&wf->monitor_mutex);
    for (size_t i = 0; i < wf->monitor_count; i++) {
        if (wf->monitors[i] == c) {
            for (size_t j = i; j + 1 < wf->monitor_count; j++) {
                wf->monitors[j] = wf->monitors[j + 1];
            }
            wf->monitor_count--;
            removed = 1;
            break;
        }
    }
    csilk_mutex_unlock(&wf->monitor_mutex);
    if (removed) {
        csilk_ctx_unref(c);
    }
}

/** @brief Internal: broadcast a JSON event to all registered WebSocket/SSE monitors.
 *
 * Constructs a JSON payload with event type, optional node_id, and optional
 * data payload string, then marshals delivery onto each monitor's event loop
 * via csilk_dispatch_try() so worker threads never perform I/O directly. */
static void
broadcast_monitor_event(csilk_wf_t* wf, const char* event, const char* node_id, const char* payload)
{
    if (!wf || !event) {
        return;
    }

    csilk_ctx_t*  inline_targets[16];
    csilk_ctx_t*  inline_evicted[16];
    csilk_ctx_t** targets = inline_targets;
    csilk_ctx_t** evicted = inline_evicted;
    size_t        target_count = 0;
    size_t        evicted_count = 0;

    csilk_mutex_lock(&wf->monitor_mutex);
    if (wf->monitor_count == 0) {
        csilk_mutex_unlock(&wf->monitor_mutex);
        return;
    }
    if (wf->monitor_count > 16) {
        targets = malloc(sizeof(csilk_ctx_t*) * wf->monitor_count);
        evicted = malloc(sizeof(csilk_ctx_t*) * wf->monitor_count);
        if (!targets || !evicted) {
            free(targets);
            free(evicted);
            csilk_mutex_unlock(&wf->monitor_mutex);
            return;
        }
    }
    for (size_t i = 0; i < wf->monitor_count;) {
        csilk_ctx_t* mc = wf->monitors[i];
        if (!mc || csilk_ctx_is_closed(mc)) {
            if (mc) {
                evicted[evicted_count++] = mc;
            }
            for (size_t j = i; j + 1 < wf->monitor_count; j++) {
                wf->monitors[j] = wf->monitors[j + 1];
            }
            wf->monitor_count--;
            continue;
        }
        if (csilk_ctx_ref(mc) > 0) {
            targets[target_count++] = mc;
        }
        i++;
    }
    csilk_mutex_unlock(&wf->monitor_mutex);

    for (size_t i = 0; i < evicted_count; i++) {
        csilk_ctx_unref(evicted[i]);
    }

    if (target_count > 0) {
        csilk_json_t* msg = csilk_json_object();
        char*         json = NULL;
        if (msg && csilk_json_add_string(msg, "event", event) == 0 &&
            (!node_id || csilk_json_add_string(msg, "node_id", node_id) == 0) &&
            (!payload || csilk_json_add_string(msg, "data", payload) == 0)) {
            json = csilk_json_serialize(msg, NULL);
        }
        csilk_json_free(msg);

        if (json) {
            size_t json_len = strlen(json);
            for (size_t i = 0; i < target_count; i++) {
                csilk_ctx_t*           mc = targets[i];
                wf_monitor_dispatch_t* t = malloc(sizeof(wf_monitor_dispatch_t));
                char*                  ev_copy = strdup(event);
                char*                  j_copy = malloc(json_len + 1);
                if (!t || !ev_copy || !j_copy) {
                    free(t);
                    free(ev_copy);
                    free(j_copy);
                    csilk_ctx_unref(mc);
                    continue;
                }
                memcpy(j_copy, json, json_len + 1);
                t->ctx = mc;
                t->event = ev_copy;
                t->json = j_copy;
                t->len = json_len;
                if (csilk_dispatch_try(mc, _wf_monitor_dispatch_cb, t) != 0) {
                    csilk_ctx_unref(mc);
                    free(t->event);
                    free(t->json);
                    free(t);
                }
            }
            free(json);
        } else {
            for (size_t i = 0; i < target_count; i++) {
                csilk_ctx_unref(targets[i]);
            }
        }
    }

    if (targets != inline_targets) {
        free(targets);
    }
    if (evicted != inline_evicted) {
        free(evicted);
    }
}

/**
 * @brief Broadcasts an event to all registered workflow monitors.
 *
 * Wrapper that forwards the event to broadcast_monitor_event(), emitting a
 * structured JSON message (via WebSocket or SSE) to every monitor client.
 *
 * @param wf      The workflow instance.
 * @param event   Event name (e.g. "node_start", "workflow_end").
 * @param node_id Originating node id (may be NULL for workflow-level events).
 * @param payload Optional event data string (may be NULL).
 */
CSILK_INTERNAL void
_wf_broadcast(csilk_wf_t* wf, const char* event, const char* node_id, const char* payload)
{
    broadcast_monitor_event(wf, event, node_id, payload);
}
