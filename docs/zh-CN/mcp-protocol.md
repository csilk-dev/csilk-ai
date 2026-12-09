# MCP 协议支持深度解析

> **Version**: 2.0.1 | **Last updated**: 2026-12-09

csilk 支持 Model Context Protocol (MCP)，允许 AI 模型通过标准协议访问外部工具和上下文。本文档深入解析 MCP 传输层、工具注册和客户端实现。

> 说明：本文中的 C 代码片段多为**示意性伪代码**（描述架构与数据流，部分 API 名为旧 `contrib/` 时代的签名）。权威接口以 `packages/mcp/include/csilk/protocols/mcp.h` 为准；工具以 `csilk_wf_tool_entry_t`（名称、描述、JSON-Schema 参数串、C 回调 `csilk_wf_tool_fn`、`user_data`）通过 `csilk_mcp_server_register_tool(server, tool)` 注册。§7.2 与 §8 为**未实现的提案**，仅供设计参考。

---

## 1. MCP 协议概览

```mermaid
graph TB
    subgraph client["MCP Client"]
        PYTHON["Python/MCP SDK"]
        CSILK["csilk MCP Server"]
    end
    
    subgraph transport["传输层"]
        STDIO["STDIO<br/>标准输入输出"]
        SSE["SSE<br/>Server-Sent Events"]
        HTTP["HTTP<br/>REST API"]
    end
    
    subgraph server["MCP Server"]
        JSONRPC["JSON-RPC 2.0"]
        TOOLS["工具注册表"]
        CONTEXT["上下文管理"]
    end
    
    client --> transport
    transport --> server
```

---

## 2. 传输层实现

### 2.1 STDIO 传输

```c
// packages/mcp/src/mcp_client.c（示意）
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
    
    // 创建管道
    pipe(pipe_in);
    pipe(pipe_out);
    
    pid_t pid = fork();
    if (pid == 0) {
        // 子进程: 重定向 IO
        dup2(pipe_in[0], STDIN_FILENO);
        dup2(pipe_out[1], STDOUT_FILENO);
        close(pipe_in[0]);
        close(pipe_out[1]);
        
        execvp(command, args);
        exit(1);
    }
    
    // 父进程
    client->stdin_fd = pipe_out[0];
    client->stdout_fd = pipe_in[1];
    client->pid = pid;
    
    return 0;
}
```

### 2.2 SSE 传输

```c
// packages/mcp/src/mcp_server.c（示意）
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
    
    // 设置 SSE 响应头
    csilk_set_response_header(client->ctx, "Content-Type", "text/event-stream");
    csilk_set_response_header(client->ctx, "Cache-Control", "no-cache");
    csilk_set_response_header(client->ctx, "Connection", "keep-alive");
    
    csilk_io_read((csilk_io_stream_t*)client, on_mcp_message);
}
```

---

## 3. JSON-RPC 2.0 实现

### 3.1 消息格式

```c
// MCP 使用 JSON-RPC 2.0 作为序列化协议
typedef struct csilk_mcp_jsonrpc_s {
    char* jsonrpc;        // "2.0"
    char* method;         // 方法名
    union {
        cJSON* params;    // 参数
        void* empty;
    } u;
    cJSON* id;            // 请求 ID
    
    // 响应字段
    cJSON* result;
    struct {
        int code;
        char* message;
    } error;
} csilk_mcp_jsonrpc_t;
```

### 3.2 请求处理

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
    
    // 分发到处理器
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

## 4. 工具注册

### 4.1 工具描述

```c
typedef struct csilk_mcp_tool_s {
    char* name;                    // 工具名称
    char* description;             // 工具描述
    cJSON* input_schema;           // JSON Schema 参数定义
    
    // 回调
    int (*execute)(csilk_mcp_session_t* session,
                   csilk_mcp_tool_call_t* call,
                   cJSON** result);
    
    // 元数据
    void* user_data;
    void (*free)(void* data);
} csilk_mcp_tool_t;
```

### 4.2 工具注册 API

实际接口（`packages/mcp/include/csilk/protocols/mcp.h`）：

```c
// 工具以 workflow 包的工具条目表达（JSON-Schema 参数串 + C 回调）
int csilk_mcp_server_register_tool(csilk_mcp_server_t* server, csilk_wf_tool_entry_t* tool);

// 服务器创建与传输
csilk_mcp_server_t* csilk_mcp_server_new(const char* name, const char* version);
int csilk_mcp_server_start_stdio(csilk_mcp_server_t* server);                       // 非阻塞 stdio
int csilk_mcp_server_bind_app(csilk_mcp_server_t* server, csilk_app_t* app, const char* prefix); // SSE/HTTP
int csilk_mcp_server_bind_ws(csilk_mcp_server_t* server, csilk_app_t* app, const char* ws_path);

// 客户端
csilk_mcp_client_t* csilk_mcp_client_connect_stdio(const char* command, char* const argv[]);
char* csilk_mcp_client_call_tool(csilk_mcp_client_t* client, const char* name, const char* args_json);
int csilk_mcp_client_import_tools(csilk_mcp_client_t* client, csilk_wf_t* wf); // 导入到 workflow
```

---

## 5. 工具调用流程

```mermaid
sequenceDiagram
    participant A as AI Client
    participant M as MCP Server
    participant C as csilk Server
    participant DB as Database
    
    A->>M: tools/call {name: "db_query", args: {...}}
    M->>M: 参数验证
    M->>C: csilk_mcp_execute()
    C->>DB: 执行查询
    DB-->>C: 返回结果
    C-->>M: JSON 结果
    M-->>A: {result: {...}}
```

### 5.1 调用处理器

```c
static void mcp_handle_tools_call(csilk_mcp_session_t* session,
                                   csilk_mcp_jsonrpc_t* req) {
    cJSON* name = cJSON_GetObjectItem(req->params, "name");
    cJSON* arguments = cJSON_GetObjectItem(req->params, "arguments");
    
    // 查找工具
    csilk_mcp_tool_t* tool = mcp_find_tool(session, cJSON_GetStringValue(name));
    if (!tool) {
        mcp_send_error(req->id, -32601, "Tool not found");
        return;
    }
    
    // 执行工具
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

## 6. 与 csilk 集成

### 6.1 路由注册

```c
// 在 csilk 应用中注册 MCP 端点
void csilk_app_mcp_init(csilk_app_t* app) {
    // STDIO 模式 (用于 CLI 工具)
    csilk_mcp_stdio_t* stdio = csilk_mcp_stdio_new();
    csilk_mcp_session_t* session = csilk_mcp_session_new(stdio);
    
    // 注册工具
    register_db_tools(session);
    register_ai_tools(session);
    
    // SSE 模式 (用于 Web 客户端)
    csilk_mcp_sse_t* sse = csilk_mcp_sse_new(app->loop);
    csilk_app_register_route(app, "POST", "/mcp", mcp_sse_handler);
}
```

### 6.2 请求处理

```c
static void mcp_sse_handler(csilk_ctx_t* c) {
    csilk_mcp_sse_t* sse = c->app->mcp_sse;
    
    // 检查是否是 SSE 连接
    if (csilk_ctx_get_header(c, "Accept") && 
        strstr(csilk_ctx_get_header(c, "Accept"), "text/event-stream")) {
        // 建立 SSE 连接
        connection_sse_upgrade(c, sse->session);
        return;
    }
    
    // 否则处理 JSON-RPC 请求
    const char* body = csilk_ctx_get_body_str(c);
    csilk_mcp_session_handle_message(sse->session, body, strlen(body));
    
    csilk_string(c, 200, "OK");
}
```

---

## 7. 安全考虑

> 实际实现见 `mcp.h` 认证接口（Bearer token / 自定义 authorizer，默认 fail-closed）。以下小节为旧设计草案，与当前实现不完全对应。

### 7.1 工具访问控制

HTTP/SSE/WS 传输的实际访问控制（`packages/mcp/include/csilk/protocols/mcp.h`）：

```c
// Bearer token 认证：未设置 allow_anonymous 时默认拒绝所有请求（fail-closed）
int csilk_mcp_server_set_auth_token(csilk_mcp_server_t* server, const char* token);

// 自定义授权回调（返回 0 表示放行，其余返回 401）
int csilk_mcp_server_set_authorizer(csilk_mcp_server_t* server,
                                   int (*authorizer)(csilk_ctx_t* c, void* user_data),
                                   void* user_data);

// 显式允许匿名访问（关闭 fail-closed 默认行为）
int csilk_mcp_server_set_allow_anonymous(csilk_mcp_server_t* server, int allow);
```

> 逐工具粒度的 ACL（public/authed/admin 分级）为旧设计草案，当前未实现。

### 7.2 速率限制（提案，未实现）

> **注意：以下为设计提案，当前代码中不存在滑动窗口限流器。**

---

## 8. 性能优化（提案，未实现）

> **注意：以下小节为设计提案，当前 `packages/mcp` 中不存在批处理与结果缓存实现。**

### 8.1 批处理

```c
// 批量工具调用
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

### 8.2 结果缓存

```c
// 工具结果缓存
typedef struct {
    char* key;
    cJSON* result;
    time_t expires;
} mcp_cache_entry_t;

// LRU 缓存实现
csilk_lru_cache_t* mcp_result_cache = NULL;

static cJSON* mcp_cached_execute(csilk_mcp_tool_t* tool, cJSON* args) {
    char* key = mcp_cache_key(tool->name, args);
    cJSON* cached = csilk_lru_cache_get(mcp_result_cache, key);
    
    if (cached) {
        free(key);
        return cached;
    }
    
    cJSON* result = tool->execute(...);
    csilk_lru_cache_set(mcp_result_cache, key, result, 300);  // 5 分钟 TTL
    return result;
}
```

---

## 9. 参考实现

| 文件 | 作用 |
|------|------|
| `packages/mcp/src/mcp_server.c` | MCP 服务器（stdio / SSE / WS 传输、工具/资源/提示注册、认证） |
| `packages/mcp/src/mcp_jsonrpc.c` | JSON-RPC 2.0 帧处理 |
| `packages/mcp/src/mcp_client.c` | MCP 客户端（stdio 子进程、SSE、WebSocket） |
| `packages/mcp/src/mcp_stdio_pool.c` | 带 key 的 stdio 子进程池 |
| `packages/mcp/tests/test_mcp_server_client.c` | 服务器 + 客户端往返测试 |
