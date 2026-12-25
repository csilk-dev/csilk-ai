# csilk-ai Release Notes

Per-release notes and the platform capability matrix. Current CMake project
versions are `2.1.2` (`v2.1.x`); the `v2.2.0` section below tracks upcoming
unreleased changes.

## v2.2.0 (Unreleased)

Cross-platform hardening release: Windows/UCRT gains real functionality
(POSIX-dependent tests self-skip), macOS enforces the skill sandbox,
and the embedded HNSW backend becomes a standalone linkable sub-target.

### Platform capability matrix

| Capability | Linux | macOS | Windows (UCRT/MSYS2) |
|---|---|---|---|
| Build & ctest | ✅ build+test+tidy+fuzz+ASan | ✅ build+test | ⚠️ portable tests run via `ctest`; POSIX-dependent tests self-skip |
| CI jobs | ✅ Linux (3) | ✅ macOS | ✅ Windows |
| `csilk_vector` embedded HNSW | ✅ | ✅ (NEON kernels) | ✅ (CreateFileMapping mmap) |
| `csilk_vector::hnsw` sub-target (no CURL) | ✅ | ✅ | ✅ |
| HNSW SIMD tier | AVX2 / scalar | **NEON** / scalar | scalar |
| `csilk_raft` WAL / transport | ✅ | ✅ | ✅ |
| `csilk_ai` + stdio-MCP driver | ✅ fork/exec | ✅ fork/exec | ✅ **CreateProcess + Job Object** |
| stdio MCP subprocess pool | ✅ | ✅ | ✅ (process alive/EOF via Win32 handles) |
| Skill local exec (`fork`/`exec`) | ✅ | ✅ | ❌ unsupported (fail-fast) |
| Skill sandbox (NET/FULL) | ✅ seccomp + namespaces | ✅ **Seatbelt** network deny | ❌ refused (exit 125, by design) |
| `csilk_mcp` SSE/WS transports | ✅ | ✅ | ✅ |
| Fuzzers (libFuzzer) | ✅ | — | — |
| ASan/UBSan CI | ✅ | — | — |

### Highlights

- **Windows stdio-MCP** (`08c1475`): `mcp_client_spawn_stdio` now spawns the
  server via `CreateProcessW` + two inheritable pipes + a `KILL_ON_JOB_CLOSE`
  job object (no orphaned servers); round-trip uses `WriteFile`/`ReadFile`
  with a 5 s deadline; the pool's liveness/EOF probes use `WaitForSingleObject`.
- **Windows HNSW mmap** (`b0aa96b`): `_csilk_hnsw_mmap_open` maps the
  snapshot read-only via `CreateFileMapping` + `MapViewOfFile` (mapping
  handle stored in the index, released on free); zero-copy snapshot
  persistence now works on Windows.
- **macOS Seatbelt skill sandbox** (`158234b`): `CSILK_SKILL_SANDBOX_*`
  is enforced on macOS with `sandbox_init()` (network deny) instead of the
  refuse-to-run stub; the skill-sandbox tests treat Apple as an enforcing
  platform.
- **NEON distance kernels** (`b1a05ca`): cosine/L2/dot use the 4-wide NEON
  tier on AArch64/Apple Silicon (was scalar); `csilk_simd_has_neon()` added
  and `csilk_simd_has_avx2()`'s return normalized to a true 0/1.
- **HNSW sub-target** (`86ec20a`): embedded backend extracted to
  `csilk_vector_hnsw` / `csilk_vector::hnsw` (no libcurl); the umbrella
  `csilk_vector::vector` is unchanged for existing consumers.
- **CI**: new ASan/UBSan job (`eba7d43`), which immediately caught and
  fixed a trace-struct leak in `csilk_ai_chat_ctx()`.
- **Test stability**: `test_raft_failover` replication waits are bounded
  by a retry budget instead of a single fixed 2.5 s window.

### Known limitations

- Windows POSIX-dependent tests (those requiring `fork(2)` / `sys/wait.h` or a
  python mock server) currently self-skip, while portable unit tests run via
  `ctest` in CI; the stdio-MCP backend itself is functional.
- Skill local execution and the SECCOMP/PID sandbox sub-flags are
  unavailable on Windows (documented refuse-to-run).
