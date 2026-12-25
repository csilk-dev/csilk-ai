# csilk-ai

Standalone AI, Agent Workflow, Vector Index, Consensus (Raft), and MCP extension suite for the [csilk](https://github.com/csilk-dev/csilk) C23 web framework.

Extracted from `csilk-dev/csilk` (`contrib/`) with full git history preserved.

## Compatibility

| `csilk-ai` | Required `csilk` | Notes |
|---|---|---|
| `v2.2.x` (unreleased) | `csilk >= 2.0.0` (`SOVERSION 5`) | Linux / macOS build+test; Windows (UCRT) runs portable unit tests via `ctest` (POSIX-dependent tests self-skip). See [RELEASE_NOTES.md](RELEASE_NOTES.md) for the platform capability matrix. `workflow` additionally requires `-DCSILK_ENABLE_MQ=ON` (or `-DCSILK_BUILD_STABLE=ON`) |
| `v2.1.x` (current: `2.1.2`) | `csilk >= 2.0.0` (`SOVERSION 5`) | Builds & tests on Linux, macOS, and Windows (UCRT/MSYS2; portable tests run via `ctest`, POSIX-dependent tests self-skip). `workflow` additionally requires `-DCSILK_ENABLE_MQ=ON` (or `-DCSILK_BUILD_STABLE=ON`) |
| `v2.0.x` | `csilk >= 2.0.0` (`SOVERSION 5`) | `workflow` additionally requires `-DCSILK_ENABLE_MQ=ON` (or `-DCSILK_BUILD_STABLE=ON`) |

## Packages & Topological Order

| Package | CMake Target | Dependencies on `csilk` | Upstream `csilk-ai` Packages |
|---|---|---|---|
| [`packages/vector`](packages/vector/README.md) | `csilk_vector::vector` (+ `csilk_vector::hnsw` sub-target) | `csilk::runtime`, `csilk::base` | None |
| [`packages/raft`](packages/raft/README.md) | `csilk_raft::raft` | `csilk::runtime`, `csilk::base` | None |
| [`packages/ai`](packages/ai/README.md) | `csilk_ai::ai` | `csilk::http`, `csilk::runtime`, `csilk::base` | None |
| [`packages/workflow`](packages/workflow/README.md) | `csilk_workflow::workflow` | `csilk::app`, `csilk::http`, `csilk::runtime`, `csilk::base`, `csilk::mq` | `csilk_ai`, `csilk_vector`, `csilk_raft` |
| [`packages/mcp`](packages/mcp/README.md) | `csilk_mcp::mcp` | `csilk::app`, `csilk::http`, `csilk::runtime`, `csilk::base` | `csilk_ai`, `csilk_workflow` |

## Quick Start

First build and install `csilk` (with `CSILK_BUILD_STABLE=ON` or `CSILK_ENABLE_MQ=ON`):

```bash
cmake -B build_csilk -S /path/to/csilk -DCSILK_BUILD_STABLE=ON -DCSILK_BUILD_TESTS=OFF
cmake --build build_csilk -j
cmake --install build_csilk --prefix /tmp/csilk-prefix
```

Then build, test, and install all `csilk-ai` packages in topological order:

```bash
./scripts/build_all.sh /tmp/csilk-prefix
# Optional shared libraries, clang-tidy, and libFuzzer smoke run (Clang):
CC=clang ./scripts/build_all.sh --shared --tidy --fuzzers /tmp/csilk-prefix
```

Consuming from a downstream CMake project:

```cmake
find_package(csilk 2.0.0 REQUIRED)
find_package(csilk_ai 2.1.0 REQUIRED)
find_package(csilk_workflow 2.1.0 REQUIRED)
target_link_libraries(my_app PRIVATE csilk::app csilk_ai::ai csilk_workflow::workflow)
```
