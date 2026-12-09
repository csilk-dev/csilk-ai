# csilk-workflow (`csilk_workflow`)

<!-- csilk-contrib-meta
Owner: quintin
Tier: maintenance
Review-By: 2027-06-30
-->

Standalone AI Workflow DAG engine, YAML DSL loader, distributed Grid scheduler, Agent Skill sandbox, and ReAct loop extracted from `csilk`.

## Dependencies

- **csilk**: `csilk::app`, `csilk::http`, `csilk::runtime`, `csilk::base`, `csilk::mq` (`>= 2.0.0`)
- **contrib packages (must be installed first)**:
  - `csilk_ai` (`csilk_ai::ai`)
  - `csilk_vector` (`csilk_vector::vector`)
  - `csilk_raft` (`csilk_raft::raft`)
  - *(Optional)* `csilk_wasm` (`csilk_wasm::wasm`) for WAMR plugin node execution tests (`CSILK_CAP_WASM_RUNTIME_OPS` capability lookup at runtime)
- **System**: `libyaml` (`>= 0.2.0`), `Threads::Threads`, `libm`

## Build & Test

```bash
cmake -B build -S . -DCMAKE_PREFIX_PATH=/path/to/csilk-prefix
cmake --build build -j
ctest --test-dir build --output-on-failure
cmake --install build --prefix /path/to/csilk-prefix
```

## Downstream Usage

```cmake
find_package(csilk_workflow REQUIRED)
target_link_libraries(my_app PRIVATE csilk_workflow::workflow)
```

## UI Route Side Effect

By default the library registers two observability routes when the
shared/static object is loaded — a GCC/Clang constructor (plus a lazy
`csilk_once` path inside `csilk_wf_new()` for the UI route) calls
`csilk_obs_register_route()` once at startup for:

- `GET /workflow/ui` → `csilk_wf_ui_handler`, serving the dashboard from
  `share/csilk/workflow_ui.html`
- `GET /api/v1/workflows/debug` → `csilk_wf_debug_handler` (WebSocket debug endpoint)

These are implicit global side effects for hosting applications. To opt out,
build with the auto-registration switch off:

```bash
cmake -B build -S . -DCSILK_WORKFLOW_UI_AUTO_REGISTER=OFF
```

and register the routes explicitly where the dashboard is actually wanted:

```c
#include <csilk/core/plugin_spi.h>   /* csilk_obs_register_route */
#include <csilk/workflow/workflow.h>  /* csilk_wf_ui_handler */
#include <csilk/workflow/dsl.h>       /* csilk_wf_debug_handler */

csilk_obs_register_route("workflow_ui", "GET", "/workflow/ui", csilk_wf_ui_handler);
csilk_obs_register_route("workflow_debug", "GET", "/api/v1/workflows/debug", csilk_wf_debug_handler);
```
