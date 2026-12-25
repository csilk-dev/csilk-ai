/**
 * @file mcp_server.c
 * @brief MCP server implementation (stdio and HTTP/SSE transports).
 *
 * Implements the Model Context Protocol server: a registry of tools and
 * workflows guarded by a mutex, a JSON-RPC request dispatcher that handles
 * the standard "initialize", "tools/list", and "tools/call" methods, and
 * transport bindings for a blocking stdio loop and an HTTP POST route.
 *
 * @copyright MIT License
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csilk/core/platform.h"
#include "csilk/protocols/mcp.h"
#include "csilk/protocols/websocket.h"
#include "csilk/app/app.h"
#include "mcp_internal.h"
#include "csilk/core/ctx/context.h"
#include "csilk/core/plugin_spi.h"

/**
 * @brief Resolve the per-server MCP server for a request context.
 *
 * The HTTP/SSE and WebSocket handlers registered by csilk_mcp_server_bind_app()
 * carry no per-request server pointer in their signature.  bind_app() stashes
 * the csilk_mcp_server_t* in the owning HTTP server's per-server mcp_server
 * slot, so a handler recovers it via csilk_ctx_get_server(c)->mcp_server.
 * Falls back to the legacy csilk_ctx_get_param(c, "_mcp_server") path-param and
 * the csilk_get(c, "_mcp_server") ctx-storage path for compatibility with
 * callers that inject the server manually (e.g. tests, raw handlers).
 *
 * @param c The request context.
 * @return The bound csilk_mcp_server_t*, or NULL if none was bound.
 */
static csilk_mcp_server_t*
_csilk_mcp_server_for_ctx(csilk_ctx_t* c)
{
    if (!c) {
        return NULL;
    }
    csilk_server_t* srv = csilk_ctx_get_server(c);
    if (srv) {
        csilk_mcp_server_t* mcp = (csilk_mcp_server_t*)csilk_server_get_ext(srv, "mcp");
        if (mcp) {
            return mcp;
        }
    }
    csilk_mcp_server_t* via_param = (csilk_mcp_server_t*)csilk_ctx_get_param(c, "_mcp_server");
    if (via_param) {
        return via_param;
    }
    return (csilk_mcp_server_t*)csilk_get(c, "_mcp_server");
}

static void
mcp_secure_zero(void* ptr, size_t len)
{
    volatile unsigned char* p = (volatile unsigned char*)ptr;
    while (len-- > 0) {
        *p++ = 0;
    }
}

/** @brief Compare two tokens without an early length/byte-exit side channel. */
static int
mcp_token_equal(const char* expected, const char* supplied)
{
    size_t        elen = strlen(expected);
    size_t        slen = strlen(supplied);
    size_t        n = elen > slen ? elen : slen;
    unsigned char diff = (elen == slen) ? 0U : 1U;
    for (size_t i = 0; i < n; i++) {
        unsigned char a = (i < elen) ? (unsigned char)expected[i] : 0U;
        unsigned char b = (i < slen) ? (unsigned char)supplied[i] : 0U;
        diff |= (unsigned char)(a ^ b);
    }
    return elen > 0 && diff == 0;
}

static int
mcp_origin_allowed(csilk_ctx_t* c)
{
    const char* origin = csilk_ctx_get_header(c, "Origin");
    if (!origin || origin[0] == '\0') {
        return 1; /* Non-browser CLI/C clients omit Origin. */
    }
    const char* host = NULL;
    if (strncasecmp(origin, "http://", 7) == 0) {
        host = origin + 7;
    } else if (strncasecmp(origin, "https://", 8) == 0) {
        host = origin + 8;
    } else {
        return 0;
    }

    const char* rest = NULL;
    if (strncasecmp(host, "localhost", 9) == 0) {
        rest = host + 9;
    } else if (strncmp(host, "127.0.0.1", 9) == 0) {
        rest = host + 9;
    } else if (strncmp(host, "[::1]", 5) == 0) {
        rest = host + 5;
    } else {
        return 0;
    }

    if (*rest == '\0') {
        return 1;
    }
    if (*rest != ':') {
        return 0;
    }
    rest++;
    if (*rest == '\0') {
        return 0;
    }
    for (const char* p = rest; *p; p++) {
        if (*p < '0' || *p > '9') {
            return 0;
        }
    }
    return 1;
}

static void
mcp_reject_forbidden(csilk_ctx_t* c, const char* msg)
{
    csilk_ctx_set_status(c, 403);
    csilk_ctx_set_header(c, "Content-Type", "application/json");
    csilk_ctx_set_response_body(c, msg, strlen(msg), 0);
}

static int
mcp_content_type_is_json(const char* ct)
{
    if (!ct || ct[0] == '\0') {
        return 1; /* Allow absent Content-Type for minimal/legacy clients. */
    }
    if (strncasecmp(ct, "application/json", 16) != 0) {
        return 0;
    }
    char next = ct[16];
    return next == '\0' || next == ';' || next == ' ' || next == '\t';
}

static void
mcp_server_ext_detach_cb(csilk_server_t* srv)
{
    if (!srv) {
        return;
    }
    csilk_mcp_server_t* server = (csilk_mcp_server_t*)csilk_server_get_ext(srv, "mcp");
    if (!server) {
        return;
    }
    csilk_mutex_lock(&server->mutex);
    if (server->bound_http_server == srv) {
        server->bound_http_server = NULL;
    }
    csilk_mutex_unlock(&server->mutex);
}

/**
 * @brief Authorize an HTTP/SSE/WS MCP request.
 *
 * Fail closed: a request is accepted only when a custom authorizer accepts it,
 * a configured bearer token matches, or anonymous access was explicitly
 * enabled.  See csilk_mcp_server_set_auth_token().
 *
 * @return 0 when authorized, -1 otherwise.
 */
static int
mcp_authorize(csilk_ctx_t* c, csilk_mcp_server_t* server)
{
    if (!c || !server) {
        return -1;
    }

    char token[sizeof(server->auth_token)];
    int  allow_anonymous;
    int (*authorizer)(csilk_ctx_t* c, void* user_data);
    void* authorizer_ud;

    csilk_mutex_lock(&server->mutex);
    memcpy(token, server->auth_token, sizeof(token));
    allow_anonymous = server->allow_anonymous;
    authorizer = server->authorizer;
    authorizer_ud = server->authorizer_user_data;
    csilk_mutex_unlock(&server->mutex);

    if (authorizer != NULL) {
        mcp_secure_zero(token, sizeof(token));
        return authorizer(c, authorizer_ud) == 0 ? 0 : -1;
    }

    int ok = 0;
    if (token[0] != '\0') {
        const char* hdr = csilk_ctx_get_header(c, "Authorization");
        if (hdr != NULL && strncasecmp(hdr, "Bearer ", 7) == 0 && mcp_token_equal(token, hdr + 7)) {
            ok = 1;
        }
    } else if (allow_anonymous) {
        ok = 1;
    }
    mcp_secure_zero(token, sizeof(token));
    return ok ? 0 : -1;
}

static void
mcp_reject_unauthorized(csilk_ctx_t* c)
{
    const char* body = "{\"error\":\"Unauthorized\"}";
    csilk_ctx_set_status(c, 401);
    csilk_ctx_set_header(c, "WWW-Authenticate", "Bearer realm=\"mcp\"");
    csilk_ctx_set_header(c, "Content-Type", "application/json");
    csilk_ctx_set_response_body(c, body, strlen(body), 0);
}

/**
 * @brief Create a new MCP server instance.
 *
 * Allocates and zero-initializes the server, applying default name/version
 * when the supplied values are NULL, and initializes the registry mutex.
 *
 * @param[in] name    Server name (defaults to "csilk-mcp-server" if NULL).
 * @param[in] version Server version (defaults to "1.0.0" if NULL).
 * @return A newly allocated csilk_mcp_server_t, or NULL on allocation failure.
 */
csilk_mcp_server_t*
csilk_mcp_server_new(const char* name, const char* version)
{
    csilk_mcp_server_t* server = (csilk_mcp_server_t*)calloc(1, sizeof(csilk_mcp_server_t));
    if (!server) {
        return NULL;
    }

    snprintf(server->name, sizeof(server->name), "%s", name ? name : "csilk-mcp-server");
    snprintf(server->version, sizeof(server->version), "%s", version ? version : "1.0.0");
    csilk_mutex_init(&server->mutex);

    return server;
}

/**
 * @brief Destroy an MCP server and release all registered tools.
 *
 * Frees the name/description/parameters_json strings of each registered tool
 * entry, the tools and workflows arrays, and the mutex. Safe to call with a
 * NULL pointer.
 *
 * @param[in] server The MCP server to free (may be NULL).
 */
void
csilk_mcp_server_free(csilk_mcp_server_t* server)
{
    if (!server) {
        return;
    }

    csilk_mutex_lock(&server->mutex);
    csilk_server_t* bound = server->bound_http_server;
    server->bound_http_server = NULL;
    csilk_mutex_unlock(&server->mutex);
    if (bound && csilk_server_get_ext(bound, "mcp") == server) {
        csilk_server_set_ext(bound, "mcp", NULL, NULL);
    }

    csilk_mutex_lock(&server->mutex);
    if (server->tools) {
        for (size_t i = 0; i < server->tool_count; i++) {
            if (server->tools[i]) {
                free(server->tools[i]->name);
                free(server->tools[i]->description);
                free(server->tools[i]->parameters_json);
                free(server->tools[i]);
            }
        }
        free(server->tools);
    }
    if (server->resources) {
        for (size_t i = 0; i < server->resource_count; i++) {
            if (server->resources[i]) {
                free(server->resources[i]->uri);
                free(server->resources[i]->name);
                free(server->resources[i]->mime_type);
                free(server->resources[i]->static_text);
                free(server->resources[i]);
            }
        }
        free(server->resources);
    }
    if (server->prompts) {
        for (size_t i = 0; i < server->prompt_count; i++) {
            if (server->prompts[i]) {
                free(server->prompts[i]->name);
                free(server->prompts[i]->description);
                free(server->prompts[i]->prompt_template);
                free(server->prompts[i]);
            }
        }
        free(server->prompts);
    }
    if (server->workflows) {
        free(server->workflows);
    }
    csilk_mutex_unlock(&server->mutex);
    csilk_mutex_destroy(&server->mutex);
    free(server);
}

/**
 * @brief Register a tool handler with the MCP server.
 *
 * Copies the tool's name, description, and parameters JSON and stores its
 * function pointer and user data. The server's tool array is grown via
 * realloc. Thread-safe (takes the registry mutex).
 *
 * @param[in,out] server The MCP server to register with.
 * @param[in]     tool   The tool entry (name must be non-NULL).
 * @return 0 on success, or -1 on invalid arguments or allocation failure.
 */
int
csilk_mcp_server_register_tool(csilk_mcp_server_t* server, csilk_wf_tool_entry_t* tool)
{
    if (!server || !tool || !tool->name) {
        return -1;
    }

    csilk_mutex_lock(&server->mutex);
    csilk_wf_tool_entry_t** new_tools = (csilk_wf_tool_entry_t**)realloc(
        server->tools, sizeof(csilk_wf_tool_entry_t*) * (server->tool_count + 1));
    if (!new_tools) {
        csilk_mutex_unlock(&server->mutex);
        return -1;
    }
    server->tools = new_tools;

    csilk_wf_tool_entry_t* entry = (csilk_wf_tool_entry_t*)calloc(1, sizeof(csilk_wf_tool_entry_t));
    if (!entry) {
        csilk_mutex_unlock(&server->mutex);
        return -1;
    }

    entry->name = strdup(tool->name);
    entry->description = tool->description ? strdup(tool->description) : NULL;
    entry->parameters_json = tool->parameters_json ? strdup(tool->parameters_json) : NULL;
    if (!entry->name || (tool->description && !entry->description) ||
        (tool->parameters_json && !entry->parameters_json)) {
        free(entry->name);
        free(entry->description);
        free(entry->parameters_json);
        free(entry);
        csilk_mutex_unlock(&server->mutex);
        return -1;
    }
    entry->fn = tool->fn;
    entry->user_data = tool->user_data;

    server->tools = new_tools;
    server->tools[server->tool_count++] = entry;
    csilk_mutex_unlock(&server->mutex);

    return 0;
}

int
csilk_mcp_server_register_resource(csilk_mcp_server_t* server,
                                   const char*         uri,
                                   const char*         name,
                                   const char*         mime_type,
                                   const char*         static_text,
                                   char* (*read_fn)(const char* uri, void* user_data),
                                   void* user_data)
{
    if (!server || !uri || !name) {
        return -1;
    }

    csilk_mutex_lock(&server->mutex);
    csilk_mcp_resource_entry_t** next = realloc(
        server->resources, sizeof(csilk_mcp_resource_entry_t*) * (server->resource_count + 1));
    if (!next) {
        csilk_mutex_unlock(&server->mutex);
        return -1;
    }
    server->resources = next;

    csilk_mcp_resource_entry_t* r = calloc(1, sizeof(csilk_mcp_resource_entry_t));
    if (!r) {
        csilk_mutex_unlock(&server->mutex);
        return -1;
    }
    r->uri = strdup(uri);
    r->name = strdup(name);
    r->mime_type = strdup(mime_type ? mime_type : "text/plain");
    r->static_text = static_text ? strdup(static_text) : NULL;
    if (!r->uri || !r->name || !r->mime_type || (static_text && !r->static_text)) {
        free(r->uri);
        free(r->name);
        free(r->mime_type);
        free(r->static_text);
        free(r);
        csilk_mutex_unlock(&server->mutex);
        return -1;
    }
    r->read_fn = read_fn;
    r->user_data = user_data;

    server->resources[server->resource_count++] = r;
    csilk_mutex_unlock(&server->mutex);
    return 0;
}

int
csilk_mcp_server_register_prompt(csilk_mcp_server_t* server,
                                 const char*         name,
                                 const char*         description,
                                 const char*         prompt_template)
{
    if (!server || !name || !prompt_template) {
        return -1;
    }

    csilk_mutex_lock(&server->mutex);
    csilk_mcp_prompt_entry_t** next =
        realloc(server->prompts, sizeof(csilk_mcp_prompt_entry_t*) * (server->prompt_count + 1));
    if (!next) {
        csilk_mutex_unlock(&server->mutex);
        return -1;
    }
    server->prompts = next;

    csilk_mcp_prompt_entry_t* p = calloc(1, sizeof(csilk_mcp_prompt_entry_t));
    if (!p) {
        csilk_mutex_unlock(&server->mutex);
        return -1;
    }
    p->name = strdup(name);
    p->description = description ? strdup(description) : NULL;
    p->prompt_template = strdup(prompt_template);
    if (!p->name || (description && !p->description) || !p->prompt_template) {
        free(p->name);
        free(p->description);
        free(p->prompt_template);
        free(p);
        csilk_mutex_unlock(&server->mutex);
        return -1;
    }

    server->prompts[server->prompt_count++] = p;
    csilk_mutex_unlock(&server->mutex);
    return 0;
}

/**
 * @brief Register a workflow with the MCP server.
 *
 * Appends the workflow pointer to the server's workflow array (grown via
 * realloc). Thread-safe (takes the registry mutex).
 *
 * @param[in,out] server The MCP server to register with.
 * @param[in]     wf     The workflow to register (must be non-NULL).
 * @return 0 on success, or -1 on invalid arguments or allocation failure.
 */
int
csilk_mcp_server_register_workflow(csilk_mcp_server_t* server, csilk_wf_t* wf)
{
    if (!server || !wf) {
        return -1;
    }

    csilk_mutex_lock(&server->mutex);
    csilk_wf_t** new_wfs = (csilk_wf_t**)realloc(
        server->workflows, sizeof(csilk_wf_t*) * (server->workflow_count + 1));
    if (!new_wfs) {
        csilk_mutex_unlock(&server->mutex);
        return -1;
    }

    server->workflows = new_wfs;
    server->workflows[server->workflow_count++] = wf;
    csilk_mutex_unlock(&server->mutex);

    return 0;
}

/** @brief Dispatch a single parsed JSON-RPC request, returning a response/error frame. */
static csilk_mcp_msg_t*
handle_mcp_request(csilk_mcp_server_t* server, const csilk_mcp_msg_t* req)
{
    if (!req || !req->method) {
        if (req && !req->id) {
            return NULL;
        }
        return _csilk_mcp_msg_create_error(
            req ? req->id : NULL, CSILK_MCP_INVALID_REQUEST, "Invalid Request");
    }

    /* JSON-RPC 2.0 notifications have no id and must not receive a response. */
    if (!req->id) {
        return NULL;
    }

    if (strcmp(req->method, "initialize") == 0) {
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_string(res, "protocolVersion", "2024-11-05");

        csilk_json_t* server_info = csilk_json_object();
        csilk_json_add_string(server_info, "name", server->name);
        csilk_json_add_string(server_info, "version", server->version);
        csilk_json_add_object(res, "serverInfo", server_info);

        csilk_json_t* caps = csilk_json_object();
        csilk_json_t* tools_cap = csilk_json_object();
        csilk_json_add_bool(tools_cap, "listChanged", false);
        csilk_json_add_object(caps, "tools", tools_cap);

        csilk_json_t* res_cap = csilk_json_object();
        csilk_json_add_bool(res_cap, "subscribe", false);
        csilk_json_add_bool(res_cap, "listChanged", false);
        csilk_json_add_object(caps, "resources", res_cap);

        csilk_json_t* prompt_cap = csilk_json_object();
        csilk_json_add_bool(prompt_cap, "listChanged", false);
        csilk_json_add_object(caps, "prompts", prompt_cap);

        csilk_json_add_object(res, "capabilities", caps);

        return _csilk_mcp_msg_create_response(req->id, res);
    }

    if (strcmp(req->method, "ping") == 0) {
        return _csilk_mcp_msg_create_response(req->id, csilk_json_object());
    }

    if (strcmp(req->method, "tools/list") == 0) {
        csilk_json_t* res = csilk_json_object();
        csilk_json_t* tools_arr = csilk_json_array();

        csilk_mutex_lock(&server->mutex);
        for (size_t i = 0; i < server->tool_count; i++) {
            csilk_wf_tool_entry_t* t = server->tools[i];
            csilk_json_t*          t_obj = csilk_json_object();
            csilk_json_add_string(t_obj, "name", t->name);
            csilk_json_add_string(t_obj, "description", t->description ? t->description : "");

            if (t->parameters_json) {
                csilk_json_t* schema = csilk_json_parse(t->parameters_json);
                if (schema) {
                    csilk_json_add_object(t_obj, "inputSchema", schema);
                } else {
                    csilk_json_add_object(t_obj, "inputSchema", csilk_json_object());
                }
            } else {
                csilk_json_add_object(t_obj, "inputSchema", csilk_json_object());
            }
            csilk_json_array_append(tools_arr, t_obj);
        }
        csilk_mutex_unlock(&server->mutex);

        csilk_json_add_object(res, "tools", tools_arr);
        return _csilk_mcp_msg_create_response(req->id, res);
    }

    if (strcmp(req->method, "tools/call") == 0) {
        if (!req->params) {
            return _csilk_mcp_msg_create_error(req->id, CSILK_MCP_INVALID_PARAMS, "Missing params");
        }

        csilk_json_t* j_name = csilk_json_get(req->params, "name");
        csilk_json_t* j_args = csilk_json_get(req->params, "arguments");
        if (!j_name || !csilk_json_is_string(j_name)) {
            return _csilk_mcp_msg_create_error(
                req->id, CSILK_MCP_INVALID_PARAMS, "Missing tool name");
        }

        const char*            name = csilk_json_string_value(j_name);
        csilk_wf_tool_entry_t* matched = NULL;

        csilk_mutex_lock(&server->mutex);
        for (size_t i = 0; i < server->tool_count; i++) {
            if (strcmp(server->tools[i]->name, name) == 0) {
                matched = server->tools[i];
                break;
            }
        }
        csilk_mutex_unlock(&server->mutex);

        if (!matched || !matched->fn) {
            return _csilk_mcp_msg_create_error(
                req->id, CSILK_MCP_METHOD_NOT_FOUND, "Tool not found");
        }

        char* args_str = j_args ? csilk_json_serialize(j_args, NULL) : strdup("{}");
        char* tool_res = matched->fn(args_str, matched->user_data);
        free(args_str);

        csilk_json_t* res = csilk_json_object();
        csilk_json_t* content_arr = csilk_json_array();
        csilk_json_t* item = csilk_json_object();
        csilk_json_add_string(item, "type", "text");
        csilk_json_add_string(item, "text", tool_res ? tool_res : "");
        csilk_json_array_append(content_arr, item);
        csilk_json_add_object(res, "content", content_arr);
        csilk_json_add_bool(res, "isError", false);

        if (tool_res) {
            free(tool_res);
        }

        return _csilk_mcp_msg_create_response(req->id, res);
    }

    if (strcmp(req->method, "resources/list") == 0) {
        csilk_json_t* res = csilk_json_object();
        csilk_json_t* arr = csilk_json_array();

        csilk_mutex_lock(&server->mutex);
        for (size_t i = 0; i < server->resource_count; i++) {
            csilk_mcp_resource_entry_t* r = server->resources[i];
            csilk_json_t*               item = csilk_json_object();
            csilk_json_add_string(item, "uri", r->uri);
            csilk_json_add_string(item, "name", r->name);
            csilk_json_add_string(item, "mimeType", r->mime_type ? r->mime_type : "text/plain");
            csilk_json_array_append(arr, item);
        }
        csilk_mutex_unlock(&server->mutex);

        csilk_json_add_object(res, "resources", arr);
        return _csilk_mcp_msg_create_response(req->id, res);
    }

    if (strcmp(req->method, "resources/read") == 0) {
        if (!req->params) {
            return _csilk_mcp_msg_create_error(req->id, CSILK_MCP_INVALID_PARAMS, "Missing params");
        }
        const char* uri = csilk_json_get_string(req->params, "uri");
        if (!uri || !uri[0]) {
            return _csilk_mcp_msg_create_error(req->id, CSILK_MCP_INVALID_PARAMS, "Missing uri");
        }

        char* (*read_fn)(const char* uri, void* user_data) = NULL;
        void* read_ud = NULL;
        char* uri_copy = NULL;
        char* mime_copy = NULL;
        char* static_copy = NULL;

        csilk_mutex_lock(&server->mutex);
        csilk_mcp_resource_entry_t* matched = NULL;
        for (size_t i = 0; i < server->resource_count; i++) {
            if (strcmp(server->resources[i]->uri, uri) == 0) {
                matched = server->resources[i];
                break;
            }
        }

        if (!matched) {
            csilk_mutex_unlock(&server->mutex);
            return _csilk_mcp_msg_create_error(
                req->id, CSILK_MCP_INVALID_PARAMS, "Resource not found");
        }

        read_fn = matched->read_fn;
        read_ud = matched->user_data;
        uri_copy = strdup(matched->uri);
        mime_copy = strdup(matched->mime_type ? matched->mime_type : "text/plain");
        if (!read_fn) {
            static_copy = strdup(matched->static_text ? matched->static_text : "");
        }
        csilk_mutex_unlock(&server->mutex);

        if (!uri_copy || !mime_copy || (!read_fn && !static_copy)) {
            free(uri_copy);
            free(mime_copy);
            free(static_copy);
            return _csilk_mcp_msg_create_error(req->id, CSILK_MCP_INTERNAL_ERROR, "Out of memory");
        }

        char*       dyn_text = read_fn ? read_fn(uri_copy, read_ud) : NULL;
        const char* final_text = dyn_text ? dyn_text : (static_copy ? static_copy : "");

        csilk_json_t* res = csilk_json_object();
        csilk_json_t* arr = csilk_json_array();
        csilk_json_t* item = csilk_json_object();
        csilk_json_add_string(item, "uri", uri_copy);
        csilk_json_add_string(item, "mimeType", mime_copy);
        csilk_json_add_string(item, "text", final_text);
        csilk_json_array_append(arr, item);
        csilk_json_add_object(res, "contents", arr);

        free(dyn_text);
        free(uri_copy);
        free(mime_copy);
        free(static_copy);
        return _csilk_mcp_msg_create_response(req->id, res);
    }

    if (strcmp(req->method, "prompts/list") == 0) {
        csilk_json_t* res = csilk_json_object();
        csilk_json_t* arr = csilk_json_array();

        csilk_mutex_lock(&server->mutex);
        for (size_t i = 0; i < server->prompt_count; i++) {
            csilk_mcp_prompt_entry_t* p = server->prompts[i];
            csilk_json_t*             item = csilk_json_object();
            csilk_json_add_string(item, "name", p->name);
            csilk_json_add_string(item, "description", p->description ? p->description : "");
            csilk_json_array_append(arr, item);
        }
        csilk_mutex_unlock(&server->mutex);

        csilk_json_add_object(res, "prompts", arr);
        return _csilk_mcp_msg_create_response(req->id, res);
    }

    if (strcmp(req->method, "prompts/get") == 0) {
        if (!req->params) {
            return _csilk_mcp_msg_create_error(req->id, CSILK_MCP_INVALID_PARAMS, "Missing params");
        }
        const char* name = csilk_json_get_string(req->params, "name");
        if (!name || !name[0]) {
            return _csilk_mcp_msg_create_error(
                req->id, CSILK_MCP_INVALID_PARAMS, "Missing prompt name");
        }

        csilk_mutex_lock(&server->mutex);
        csilk_mcp_prompt_entry_t* matched = NULL;
        for (size_t i = 0; i < server->prompt_count; i++) {
            if (strcmp(server->prompts[i]->name, name) == 0) {
                matched = server->prompts[i];
                break;
            }
        }

        if (!matched) {
            csilk_mutex_unlock(&server->mutex);
            return _csilk_mcp_msg_create_error(
                req->id, CSILK_MCP_INVALID_PARAMS, "Prompt not found");
        }

        csilk_json_t* res = csilk_json_object();
        csilk_json_add_string(res, "description", matched->description ? matched->description : "");
        csilk_json_t* msgs = csilk_json_array();
        csilk_json_t* m = csilk_json_object();
        csilk_json_add_string(m, "role", "user");
        csilk_json_t* cnt = csilk_json_object();
        csilk_json_add_string(cnt, "type", "text");
        csilk_json_add_string(
            cnt, "text", matched->prompt_template ? matched->prompt_template : "");
        csilk_json_add_object(m, "content", cnt);
        csilk_json_array_append(msgs, m);
        csilk_json_add_object(res, "messages", msgs);
        csilk_mutex_unlock(&server->mutex);

        return _csilk_mcp_msg_create_response(req->id, res);
    }

    return _csilk_mcp_msg_create_error(
        req->id, CSILK_MCP_METHOD_NOT_FOUND, "Method not implemented");
}

/**
 * @brief Run a blocking JSON-RPC stdio server loop.
 *
 * Reads one line at a time from stdin, parses each as a JSON-RPC request,
 * dispatches it via handle_mcp_request(), and writes the serialized response
 * followed by a newline to stdout (flushed). The loop ends on EOF (stdin
 * closed). Memory for each request/response is freed before the next read.
 *
 * @param[in,out] server The MCP server handling the requests.
 * @return 0 on a clean EOF-driven exit, or -1 if @p server is NULL.
 */
static int
mcp_read_stdin_line(char** out_line, size_t* out_len)
{
    enum { MCP_SERVER_MAX_LINE = 4 * 1024 * 1024 };
    size_t cap = 4096;
    size_t len = 0;
    char*  buf = malloc(cap);
    if (!buf) {
        return -1;
    }
    int ch;
    int got_any = 0;
    while ((ch = fgetc(stdin)) != EOF) {
        got_any = 1;
        if (ch == '\n') {
            break;
        }
        if (len + 2 >= cap) {
            if (cap >= MCP_SERVER_MAX_LINE) {
                /* Discard remainder of oversized line. */
                while ((ch = fgetc(stdin)) != EOF && ch != '\n') {
                }
                free(buf);
                return -2;
            }
            size_t next_cap = cap * 2;
            if (next_cap > MCP_SERVER_MAX_LINE) {
                next_cap = MCP_SERVER_MAX_LINE;
            }
            char* nb = realloc(buf, next_cap);
            if (!nb) {
                free(buf);
                return -1;
            }
            buf = nb;
            cap = next_cap;
        }
        buf[len++] = (char)ch;
    }
    if (!got_any && ch == EOF) {
        free(buf);
        return 0; /* clean EOF */
    }
    buf[len] = '\0';
    *out_line = buf;
    *out_len = len;
    return 1;
}

static int
mcp_line_is_blank(const char* line, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char c = line[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            return 0;
        }
    }
    return 1;
}

int
csilk_mcp_server_start_stdio(csilk_mcp_server_t* server)
{
    if (!server) {
        return -1;
    }

    for (;;) {
        char*  line = NULL;
        size_t len = 0;
        int    rrc = mcp_read_stdin_line(&line, &len);
        if (rrc == 0) {
            break;
        }
        if (rrc == -2) {
            static const char k_parse_err[] =
                "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,"
                "\"message\":\"Parse error\"}}\n";
            fputs(k_parse_err, stdout);
            fflush(stdout);
            continue;
        }
        if (rrc < 0) {
            break;
        }
        if (mcp_line_is_blank(line, len)) {
            free(line);
            continue;
        }

        csilk_mcp_msg_t* req = _csilk_mcp_msg_parse(line, len, NULL);
        free(line);
        if (!req) {
            static const char k_parse_err[] =
                "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,"
                "\"message\":\"Parse error\"}}\n";
            fputs(k_parse_err, stdout);
            fflush(stdout);
            continue;
        }

        csilk_mcp_msg_t* resp = handle_mcp_request(server, req);
        if (resp) {
            char* out = _csilk_mcp_msg_serialize(resp, NULL);
            if (out) {
                fprintf(stdout, "%s\n", out);
                fflush(stdout);
                free(out);
            }
            _csilk_mcp_msg_destroy(resp, NULL);
        }
        _csilk_mcp_msg_destroy(req, NULL);
    }

    return 0;
}

/** @brief HTTP route handler: parse the POST body as JSON-RPC, dispatch, and reply. */
static void
mcp_sse_post_handler(csilk_ctx_t* c)
{
    if (!mcp_origin_allowed(c)) {
        mcp_reject_forbidden(c, "{\"error\":\"Forbidden origin\"}");
        return;
    }
    csilk_mcp_server_t* server = _csilk_mcp_server_for_ctx(c);
    if (server == NULL || mcp_authorize(c, server) != 0) {
        mcp_reject_unauthorized(c);
        return;
    }
    if (!mcp_content_type_is_json(csilk_ctx_get_header(c, "Content-Type"))) {
        const char* err_str = "{\"error\":\"Unsupported Media Type\"}";
        csilk_ctx_set_status(c, 415);
        csilk_ctx_set_header(c, "Content-Type", "application/json");
        csilk_ctx_set_response_body(c, err_str, strlen(err_str), 0);
        return;
    }

    size_t      body_len = 0;
    const char* body = csilk_ctx_get_body(c, &body_len);

    if (!body || body_len == 0) {
        csilk_ctx_set_status(c, 400);
        const char* err_str = "{\"error\":\"Invalid request\"}";
        csilk_ctx_set_response_body(c, err_str, strlen(err_str), 0);
        return;
    }

    csilk_mcp_msg_t* req = _csilk_mcp_msg_parse(body, body_len, NULL);
    if (!req) {
        csilk_ctx_set_status(c, 400);
        const char* err_str = "{\"error\":\"Parse error\"}";
        csilk_ctx_set_response_body(c, err_str, strlen(err_str), 0);
        return;
    }

    csilk_mcp_msg_t* resp = handle_mcp_request(server, req);
    if (!resp) {
        /* Notification accepted with no response frame. */
        csilk_ctx_set_status(c, 202);
        csilk_ctx_set_response_body(c, "", 0, 0);
        _csilk_mcp_msg_destroy(req, NULL);
        return;
    }

    char*       out = _csilk_mcp_msg_serialize(resp, NULL);
    const char* payload = out ? out : "{}";
    size_t      payload_len = strlen(payload);

    csilk_ctx_set_status(c, 200);
    csilk_ctx_set_header(c, "Content-Type", "application/json");
    if (out) {
        /* Heap-owned: ctx takes ownership and frees it when the arena resets. */
        csilk_ctx_set_response_body(c, payload, payload_len, 1);
    } else {
        /* Static literal: borrowed, no free needed. */
        csilk_ctx_set_response_body(c, payload, payload_len, 0);
    }

    _csilk_mcp_msg_destroy(resp, NULL);
    _csilk_mcp_msg_destroy(req, NULL);
}

static void
mcp_sse_get_handler(csilk_ctx_t* c)
{
    if (!mcp_origin_allowed(c)) {
        mcp_reject_forbidden(c, "{\"error\":\"Forbidden origin\"}");
        return;
    }
    csilk_mcp_server_t* server = _csilk_mcp_server_for_ctx(c);
    if (server == NULL || mcp_authorize(c, server) != 0) {
        mcp_reject_unauthorized(c);
        return;
    }

    char prefix_buf[sizeof(server->route_prefix)];
    prefix_buf[0] = '\0';
    csilk_mutex_lock(&server->mutex);
    if (server->route_prefix[0] != '\0') {
        snprintf(prefix_buf, sizeof(prefix_buf), "%s", server->route_prefix);
    }
    csilk_mutex_unlock(&server->mutex);

    const char* prefix = prefix_buf[0] != '\0' ? prefix_buf
                                               : (const char*)csilk_ctx_get_param(c, "_mcp_prefix");
    if (!prefix) {
        prefix = "/mcp";
    }

    char endpoint_ev[384];
    snprintf(endpoint_ev, sizeof(endpoint_ev), "event: endpoint\ndata: %s/message\n\n", prefix);
    csilk_string(c, 200, endpoint_ev);
    csilk_ctx_set_header(c, "Content-Type", "text/event-stream");
    csilk_ctx_set_header(c, "Cache-Control", "no-cache");
    csilk_ctx_set_header(c, "Connection", "keep-alive");
}

static void
mcp_ws_on_message(csilk_ctx_t* c, const uint8_t* payload, size_t len, int opcode)
{
    (void)opcode;
    if (!c || !payload || len == 0) {
        return;
    }
    csilk_mcp_server_t* server = _csilk_mcp_server_for_ctx(c);
    if (!server) {
        const char* err =
            "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32603,\"message\":\"Invalid server\"}}";
        csilk_ws_send(c, (const uint8_t*)err, strlen(err), 0x1);
        return;
    }

    csilk_mcp_msg_t* req = _csilk_mcp_msg_parse((const char*)payload, len, NULL);
    if (!req) {
        const char* err =
            "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32700,\"message\":\"Parse error\"}}";
        csilk_ws_send(c, (const uint8_t*)err, strlen(err), 0x1);
        return;
    }

    csilk_mcp_msg_t* resp = handle_mcp_request(server, req);
    if (resp) {
        char*       out = _csilk_mcp_msg_serialize(resp, NULL);
        const char* out_payload = out ? out : "{}";
        csilk_ws_send(c, (const uint8_t*)out_payload, strlen(out_payload), 0x1);
        free(out);
        _csilk_mcp_msg_destroy(resp, NULL);
    }
    _csilk_mcp_msg_destroy(req, NULL);
}

static void
mcp_ws_handler(csilk_ctx_t* c)
{
    if (!mcp_origin_allowed(c)) {
        mcp_reject_forbidden(c, "{\"error\":\"Forbidden origin\"}");
        return;
    }
    csilk_mcp_server_t* server = _csilk_mcp_server_for_ctx(c);
    if (server == NULL || mcp_authorize(c, server) != 0) {
        mcp_reject_unauthorized(c);
        return;
    }

    csilk_ws_handshake(c);
    if (csilk_is_websocket(c)) {
        csilk_ctx_set_on_ws_message(c, mcp_ws_on_message);
    }
}

int
csilk_mcp_server_bind_ws(csilk_mcp_server_t* server, csilk_app_t* app, const char* ws_path)
{
    if (!server || !app) {
        return -1;
    }
    csilk_server_t* http_srv = csilk_app_server(app);
    if (http_srv) {
        csilk_mutex_lock(&server->mutex);
        server->bound_http_server = http_srv;
        csilk_mutex_unlock(&server->mutex);
        csilk_server_set_ext(http_srv, "mcp", server, mcp_server_ext_detach_cb);
    }
    const char* path = (ws_path && ws_path[0] != '\0') ? ws_path : "/mcp/ws";
    csilk_app_add_route(app, "GET", path, mcp_ws_handler);
    return 0;
}

/**
 * @brief Bind the MCP JSON-RPC endpoint as an HTTP POST route on an app.
 *
 * Registers a POST handler at "<route_prefix>/message" (default "/mcp") that
 * parses the request body as a JSON-RPC message and replies with the
 * dispatch result. Also registers a GET handler at "<route_prefix>/sse" that
 * emits the standard MCP endpoint event, and a WebSocket route at "<route_prefix>/ws".
 *
 * @param[in,out] server       The MCP server handling dispatched requests.
 * @param[in,out] app          The application to register the route on.
 * @param[in]     route_prefix URL prefix for the endpoint (defaults to
 *                             "/mcp" when NULL).
 * @return 0 on success, or -1 on invalid arguments.
 */
int
csilk_mcp_server_bind_app(csilk_mcp_server_t* server, csilk_app_t* app, const char* route_prefix)
{
    if (!server || !app) {
        return -1;
    }

    const char* pfx = route_prefix ? route_prefix : "/mcp";
    size_t      pfx_len = strlen(pfx);
    if (pfx_len >= sizeof(server->route_prefix) || pfx_len + 16 >= 256) {
        return -1;
    }

    /* Stash the MCP server in the owning HTTP server's per-server slot so the
     * registered handlers can recover it at request time via
     * csilk_ctx_get_server(c)->mcp_server (the handler signature carries no
     * per-request server pointer).  csilk_app_server() returns the app's HTTP
     * server, which exists after csilk_app_new(). */
    csilk_server_t* http_srv = csilk_app_server(app);
    csilk_mutex_lock(&server->mutex);
    snprintf(server->route_prefix, sizeof(server->route_prefix), "%s", pfx);
    if (http_srv) {
        server->bound_http_server = http_srv;
    }
    csilk_mutex_unlock(&server->mutex);
    if (http_srv) {
        csilk_server_set_ext(http_srv, "mcp", server, mcp_server_ext_detach_cb);
    }

    char msg_path[256];
    char sse_path[256];
    char ws_path[256];
    snprintf(msg_path, sizeof(msg_path), "%s/message", pfx);
    snprintf(sse_path, sizeof(sse_path), "%s/sse", pfx);
    snprintf(ws_path, sizeof(ws_path), "%s/ws", pfx);

    csilk_app_add_route(app, "POST", msg_path, mcp_sse_post_handler);
    csilk_app_add_route(app, "GET", sse_path, mcp_sse_get_handler);
    csilk_app_add_route(app, "GET", ws_path, mcp_ws_handler);
    return 0;
}

int
csilk_mcp_server_set_auth_token(csilk_mcp_server_t* server, const char* token)
{
    if (!server) {
        return -1;
    }
    if (token != NULL && strlen(token) >= sizeof(server->auth_token)) {
        return -1;
    }

    csilk_mutex_lock(&server->mutex);
    if (token != NULL) {
        snprintf(server->auth_token, sizeof(server->auth_token), "%s", token);
    } else {
        server->auth_token[0] = '\0';
    }
    csilk_mutex_unlock(&server->mutex);
    return 0;
}

int
csilk_mcp_server_set_authorizer(csilk_mcp_server_t* server,
                                int (*authorizer)(csilk_ctx_t* c, void* user_data),
                                void* user_data)
{
    if (!server) {
        return -1;
    }
    csilk_mutex_lock(&server->mutex);
    server->authorizer = authorizer;
    server->authorizer_user_data = user_data;
    csilk_mutex_unlock(&server->mutex);
    return 0;
}

int
csilk_mcp_server_set_allow_anonymous(csilk_mcp_server_t* server, int allow)
{
    if (!server) {
        return -1;
    }
    csilk_mutex_lock(&server->mutex);
    server->allow_anonymous = allow ? 1 : 0;
    csilk_mutex_unlock(&server->mutex);
    return 0;
}

/**
 * @brief Register a WASM module as an MCP server tool.
 *
 * The MCP package does not link a WASM runtime, so there is no handler that
 * can execute @p wasm_filepath.  Registering a tool without a handler would
 * advertise a tool that always fails at call time; fail closed instead.
 *
 * @return -1 with errno=ENOTSUP.
 */
int
csilk_mcp_server_register_wasm_tool(csilk_mcp_server_t* server,
                                    const char*         wasm_filepath,
                                    const char*         tool_name,
                                    const char*         description)
{
    (void)description;
    if (!server || !wasm_filepath || !tool_name) {
        return -1;
    }

    errno = ENOTSUP;
    return -1;
}
