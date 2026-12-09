# Model Context Protocol (MCP) Deep Dive

> **Version**: 2.0.1 | **Last updated**: 2026-12-09

csilk supports the Model Context Protocol (MCP), letting AI models and LLMs reach external tools and context over a standard protocol. This document dissects the MCP transport layer, tool registration, and client implementation.

> Note: Most C snippets in this document are **illustrative pseudocode** (they describe architecture and data flow; some API names are from the legacy `contrib/` era). The authoritative interface is `packages/mcp/include/csilk/protocols/mcp.h`; tools are expressed as `csilk_wf_tool_entry_t` entries (name, description, JSON-Schema parameter string, C callback `csilk_wf_tool_fn`, `user_data`) registered via `csilk_mcp_server_register_tool(server, tool)`. §7.2 and §8 are **unimplemented proposals** for design reference only.

---

## 1. Protocol Overview

```mermaid
graph TB
    subgraph client["MCP Client"]
        PYTHON["Python / MCP SDK"]
        CSILK["csilk MCP Server"]
    end
    
    subgraph transport["Transport Layer"]
        STDIO["STDIO<br/>Standard I/O Streams"]
        SSE["SSE<br/>Server-Sent Events"]
        HTTP["HTTP<br/>REST API"]
    end
    
    subgraph server["MCP Server"]
        JSONRPC["JSON-RPC 2.0"]
        TOOLS["Tool Registry"]
        CONTEXT["Context Management"]
    end
    
    client --> transport
    transport --> server
```

---

## 2. Transport Layer Implementation

### 2.1 STDIO Transport

```c
// packages/mcp/src/mcp_client.c (illustrative)
typedef struct csilk_mcp_stdio_s {
    int stdin_fd;
    int stdout_fd;
    FILE* input;
    FILE* output;
    csilk_mcp_session_t* session;
} csilk_mcp_stdio_t;

int csilk_mcp_client_connect_stdio(csilk_mcp_client_t* client, 
                                    const char* command,
                                    char** args) {
    int pipe_in[2], pipe_out[2];
    
    // Create pipes
    pipe(pipe_in);
    pipe(pipe_out);
    
    pid_t pid = fork();
    if (pid == 0) {
        // Child process: redirect IO
        dup2(pipe_in[0], STDIN_FILENO);
        dup2(pipe_out[1], STDOUT_FILENO);
        close(pipe_in[0]);
        close(pipe_out[1]);
        
        execvp(command, args);
        exit(1);
    }
    
    // Parent process
    client->stdin_fd = pipe_out[0];
    client->stdout_fd = pipe_in[1];
    client->pid = pid;
    
    return 0;
}
```

### 2.2 SSE Transport

```c
// packages/mcp/src/mcp_server.c (illustrative)
typedef struct csilk_mcp_sse_s {
    csilk_io_loop_t* loop;
    csilk_io_tcp_t* server;
    csilk_mcp_session_t* session;
    csilk_buf_t* buffer;
} csilk_mcp_sse_t;

static void on_sse_connection(csilk_io_tcp_t* handle, int status) {
    csilk_mcp_sse_t* sse = handle->data;
    
    csilk_client_t* client = connection_new(sse->loop, handle);
    client->is_mcp = true;
    client->mcp_session = sse->session;
    
    // Set SSE response headers
    csilk_set_response_header(client->ctx, "Content-Type", "text/event-stream");
    csilk_set_response_header(client->ctx, "Cache-Control", "no-cache");
    csilk_set_response_header(client->ctx, "Connection", "keep-alive");
    
    csilk_io_read((csilk_io_stream_t*)client, on_mcp_message);
}
```

---

## 3. JSON-RPC 2.0 Implementation

### 3.1 Message Format

```c
// MCP uses JSON-RPC 2.0 as its wire protocol
typedef struct csilk_mcp_jsonrpc_s {
    char* jsonrpc;        // "2.0"
    char* method;         // Method name
    union {
        cJSON* params;    // Parameters
        void* empty;
    } u;
    cJSON* id;            // Request ID
    
    // Response fields
    cJSON* result;
    struct {
        int code;
        char* message;
    } error;
} csilk_mcp_jsonrpc_t;
```

### 3.2 Request Handling

```c
static void on_mcp_request(csilk_mcp_session_t* session, 
                            const char* json, size_t len) {
    cJSON* root = cJSON_Parse(json);
    if (!root) return;
    
    csilk_mcp_jsonrpc_t* req = calloc(1, sizeof(csilk_mcp_jsonrpc_t));
    req->jsonrpc = cJSON_GetStringValue(cJSON_GetObjectItem(root, "jsonrpc"));
    req->method = cJSON_GetStringValue(cJSON_GetObjectItem(root, "method"));
    req->params = cJSON_GetObjectItem(root, "params");
    req->id = cJSON_GetObjectItem(root, "id");
    
    // Dispatch to handlers
    if (strcmp(req->method, "initialize") == 0) {
        mcp_handle_initialize(session, req);
    } else if (strcmp(req->method, "tools/list") == 0) {
        mcp_handle_tools_list(session, req);
    } else if (strcmp(req->method, "tools/call") == 0) {
        mcp_handle_tools_call(session, req);
    }
    
    cJSON_Delete(root);
    free(req);
}
```

---

## 4. Tool Registration

### 4.1 Tool Description

```c
typedef struct csilk_mcp_tool_s {
    char* name;                    // Tool name
    char* description;            // Tool description
    cJSON* input_schema;          // JSON Schema parameter definition
    
    // Callback
    int (*execute)(csilk_mcp_session_t* session,
                   csilk_mcp_tool_call_t* call,
                   cJSON** result);
    
    // Metadata
    void* user_data;
    void (*free)(void* data);
} csilk_mcp_tool_t;
```

### 4.2 Tool Registration API

The actual interface (`packages/mcp/include/csilk/protocols/mcp.h`):

```c
// Tools are expressed as workflow tool entries (JSON-Schema parameter string + C callback)
int csilk_mcp_server_register_tool(csilk_mcp_server_t* server, csilk_wf_tool_entry_t* tool);

// Server creation & transports
csilk_mcp_server_t* csilk_mcp_server_new(const char* name, const char* version);
int csilk_mcp_server_start_stdio(csilk_mcp_server_t* server);                       // non-blocking stdio
int csilk_mcp_server_bind_app(csilk_mcp_server_t* server, csilk_app_t* app, const char* prefix); // SSE/HTTP
int csilk_mcp_server_bind_ws(csilk_mcp_server_t* server, csilk_app_t* app, const char* ws_path);

// Client
csilk_mcp_client_t* csilk_mcp_client_connect_stdio(const char* command, char* const argv[]);
char* csilk_mcp_client_call_tool(csilk_mcp_client_t* client, const char* name, const char* args_json);
int csilk_mcp_client_import_tools(csilk_mcp_client_t* client, csilk_wf_t* wf); // import into workflow
```

---

## 5. Tool Invocation Flow

```mermaid
sequenceDiagram
    participant A as AI Client
    participant M as MCP Server
    participant C as csilk Server
    participant DB as Database
    
    A->>M: tools/call {name: "db_query", args: {...}}
    M->>M: Validate parameters
    M->>C: csilk_mcp_execute()
    C->>DB: Execute query
    DB-->>C: Return result
    C-->>M: JSON result
    M-->>A: {result: {...}}
```

### 5.1 Call Handler

```c
static void mcp_handle_tools_call(csilk_mcp_session_t* session,
                                   csilk_mcp_jsonrpc_t* req) {
    cJSON* name = cJSON_GetObjectItem(req->params, "name");
    cJSON* arguments = cJSON_GetObjectItem(req->params, "arguments");
    
    // Look up the tool
    csilk_mcp_tool_t* tool = mcp_find_tool(session, cJSON_GetStringValue(name));
    if (!tool) {
        mcp_send_error(req->id, -32601, "Tool not found");
        return;
    }
    
    // Execute the tool
    cJSON* result = NULL;
    int ret = tool->execute(session, tool, arguments, &result);
    
    if (ret == 0) {
        mcp_send_response(req->id, result);
    } else {
        mcp_send_error(req->id, ret, "Tool execution failed");
    }
}
```

---

## 6. csilk Integration

### 6.1 Route Registration

```c
// Register the MCP endpoint in a csilk application
void csilk_app_mcp_init(csilk_app_t* app) {
    // STDIO mode (for CLI tools)
    csilk_mcp_stdio_t* stdio = csilk_mcp_stdio_new();
    csilk_mcp_session_t* session = csilk_mcp_session_new(stdio);
    
    // Register tools
    register_db_tools(session);
    register_ai_tools(session);
    
    // SSE mode (for web clients)
    csilk_mcp_sse_t* sse = csilk_mcp_sse_new(app->loop);
    csilk_app_register_route(app, "POST", "/mcp", mcp_sse_handler);
}
```

### 6.2 Request Handling

```c
static void mcp_sse_handler(csilk_ctx_t* c) {
    csilk_mcp_sse_t* sse = c->app->mcp_sse;
    
    // Check whether this is an SSE connection
    if (csilk_ctx_get_header(c, "Accept") && 
        strstr(csilk_ctx_get_header(c, "Accept"), "text/event-stream")) {
        // Establish the SSE connection
        connection_sse_upgrade(c, sse->session);
        return;
    }
    
    // Otherwise handle a JSON-RPC request
    const char* body = csilk_ctx_get_body_str(c);
    csilk_mcp_session_handle_message(sse->session, body, strlen(body));
    
    csilk_string(c, 200, "OK");
}
```

---

## 7. Security Considerations

> The actual implementation is the auth API in `mcp.h` (Bearer token / custom authorizer, fail-closed by default). The subsections below are legacy design drafts and do not fully match the current implementation.

### 7.1 Tool Access Control

Actual access control for the HTTP/SSE/WS transports (`packages/mcp/include/csilk/protocols/mcp.h`):

```c
// Bearer token auth: requests are rejected by default unless allow_anonymous is set (fail-closed)
int csilk_mcp_server_set_auth_token(csilk_mcp_server_t* server, const char* token);

// Custom authorizer callback (return 0 to allow; any other value yields 401)
int csilk_mcp_server_set_authorizer(csilk_mcp_server_t* server,
                                   int (*authorizer)(csilk_ctx_t* c, void* user_data),
                                   void* user_data);

// Explicitly allow anonymous access (disables the fail-closed default)
int csilk_mcp_server_set_allow_anonymous(csilk_mcp_server_t* server, int allow);
```

> Per-tool ACLs (public/authed/admin tiers) are a legacy design draft, not implemented.

### 7.2 Rate Limiting (Proposal, Unimplemented)

> **Note: The following is a design proposal; no sliding-window rate limiter exists in the current code.**

---

## 8. Performance Optimization (Proposal, Unimplemented)

> **Note: The subsections below are design proposals; `packages/mcp` currently has no batch or result-caching implementation.**

### 8.1 Batching

```c
// Batch tool calls
typedef struct {
    cJSON* id;
    char* tool_name;
    cJSON* arguments;
} mcp_batch_call_t;

static void mcp_handle_batch_call(csilk_mcp_session_t* session,
                                   cJSON* calls) {
    cJSON_ArrayForEach(call, calls) {
        mcp_handle_tools_call(session, call);
    }
}
```

### 8.2 Result Caching

```c
// Tool result cache
typedef struct {
    char* key;
    cJSON* result;
    time_t expires;
} mcp_cache_entry_t;

// LRU cache implementation
csilk_lru_cache_t* mcp_result_cache = NULL;

static cJSON* mcp_cached_execute(csilk_mcp_tool_t* tool, cJSON* args) {
    char* key = mcp_cache_key(tool->name, args);
    cJSON* cached = csilk_lru_cache_get(mcp_result_cache, key);
    
    if (cached) {
        free(key);
        return cached;
    }
    
    cJSON* result = tool->execute(...);
    csilk_lru_cache_set(mcp_result_cache, key, result, 300);  // 5-minute TTL
    return result;
}
```

---

## 9. Reference Implementation

| File | Purpose |
|------|---------|
| `packages/mcp/src/mcp_server.c` | MCP server (stdio / SSE / WS transports, tool/resource/prompt registration, auth) |
| `packages/mcp/src/mcp_jsonrpc.c` | JSON-RPC 2.0 frame handling |
| `packages/mcp/src/mcp_client.c` | MCP client (stdio subprocess, SSE, WebSocket) |
| `packages/mcp/src/mcp_stdio_pool.c` | Keyed stdio subprocess pool |
| `packages/mcp/tests/test_mcp_server_client.c` | Server + client round-trip test |
