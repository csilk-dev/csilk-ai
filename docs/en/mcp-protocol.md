# Model Context Protocol (MCP) Deep Dive

> **Version**: 2.0.1 | **Last updated**: 2026-12-09

csilk provides first-class support for the Model Context Protocol (MCP), allowing AI agents and LLMs to interact with application tools and context over standard JSON-RPC 2.0 transports.

---

## 1. Protocol Architecture

```mermaid
graph TB
    subgraph client["MCP Client"]
        PYTHON["Python / AI Agents"]
        CSILK["csilk MCP Server"]
    end
    
    subgraph transport["Transport Layer"]
        STDIO["STDIO<br/>Standard I/O Streams"]
        SSE["SSE<br/>Server-Sent Events"]
        HTTP["HTTP<br/>REST / POST Endpoints"]
    end
    
    subgraph server["MCP Server Engine"]
        JSONRPC["JSON-RPC 2.0 Engine"]
        TOOLS["Tool Registry"]
        CONTEXT["Context Store"]
    end
    
    client --> transport
    transport --> server
```

---

## 2. Transports & JSON-RPC 2.0

csilk supports dual MCP transports:
- **STDIO Transport**: Pipe-based communication for local CLI subagents and spawned processes.
- **SSE Transport**: Asynchronous streaming over HTTP Server-Sent Events for networked web clients and remote agents.

---

## 3. Tool Registration & Execution

> The code samples throughout this document are **illustrative pseudocode**
> describing the architecture and data flow. The authoritative API is
> `packages/mcp/include/csilk/protocols/mcp.h`; tools are expressed as
> `csilk_wf_tool_entry_t` entries (name, description, JSON-Schema parameters
> string, C callback `csilk_wf_tool_fn`, opaque `user_data`) registered with
> `csilk_mcp_server_register_tool(server, tool)`.

```c
// Actual API (csilk_mcp_server_t + csilk_wf_tool_entry_t)
typedef struct csilk_wf_tool_entry_s {
    char* name;
    char* description;
    char* parameters_json;     /* JSON Schema string */
    csilk_wf_tool_fn fn;       /* C callback invoked for tool execution */
    void* user_data;           /* Opaque context forwarded to fn */
} csilk_wf_tool_entry_t;

// Server registration: tools / resources / prompts / workflows
int csilk_mcp_server_register_tool(csilk_mcp_server_t* server, csilk_wf_tool_entry_t* tool);
```

---

## 4. Source Files

| File | Purpose |
|------|---------|
| `packages/mcp/src/mcp_server.c` | MCP server (stdio / SSE / WS transports, tool/resource/prompt registration, fail-closed auth) |
| `packages/mcp/src/mcp_jsonrpc.c` | JSON-RPC 2.0 frame handling |
| `packages/mcp/src/mcp_client.c` | MCP client (stdio subprocess, SSE, WebSocket) |
| `packages/mcp/src/mcp_stdio_pool.c` | Keyed stdio subprocess pool |
| `packages/mcp/tests/test_mcp_server_client.c` | Working server + client round-trip test |
