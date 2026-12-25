# csilk-vector (`csilk_vector`)

<!-- csilk-contrib-meta
Owner: quintin
Tier: maintenance
Review-By: 2027-06-30
-->

Standalone embedded HNSW vector index, SIMD distance kernels (AVX2 on x86, NEON on ARM64/Apple Silicon, scalar fallback), and Milvus/Qdrant HTTP drivers extracted from `csilk`.

## Targets

| CMake Target | Contents | Extra Dependencies |
|---|---|---|
| `csilk_vector::hnsw` (`csilk_vector_hnsw`) | Embedded HNSW engine, snapshot/mmap I/O, SIMD distance kernels, embedded DB facades (`csilk_vector_db_new_embedded*`, `save_embedded`, upsert/search/free dispatch) | none beyond csilk |
| `csilk_vector::vector` (`csilk_vector`) | Umbrella: `csilk_vector::hnsw` + the global driver registry and `csilk_vector_db_new()` with the Milvus/Qdrant remote drivers | `libcurl` |

The embedded HNSW backend is extracted into the standalone
`csilk_vector_hnsw` sub-target (present on current `v2.1.2` and carried into
upcoming `v2.2.0`). If you only use the embedded backend, link
`csilk_vector::hnsw` directly and your build no longer needs libcurl. The
umbrella target is unchanged for existing consumers — link `csilk_vector::vector`
exactly as before and you get both the embedded backend and the remote
drivers.

## Dependencies

- **csilk**: `csilk::runtime`, `csilk::base` (`>= 2.0.0`)
- **System**: `libcurl` (`CURL::libcurl`, umbrella target only), `libm`

## Build & Test

```bash
cmake -B build -S . -DCMAKE_PREFIX_PATH=/path/to/csilk-prefix
cmake --build build -j
ctest --test-dir build --output-on-failure
cmake --install build --prefix /path/to/csilk-prefix
```

## Downstream Usage

```cmake
find_package(csilk_vector REQUIRED)

# full backend: embedded HNSW + Milvus/Qdrant remote drivers (unchanged)
target_link_libraries(my_app PRIVATE csilk_vector::vector)

# or: embedded HNSW only, no libcurl required
target_link_libraries(my_app PRIVATE csilk_vector::hnsw)
```

## Migration notes (v2.2.0 → v3.0)

- **Deprecated**: passing the literal driver name `"embedded"` to
  `csilk_vector_db_new()` — it hard-codes a 1536-dim / cosine index.
  Migrate to `csilk_vector_db_new_embedded(dim, metric)` (or the `_cfg` /
  `_mmap` variants). The generic call remains supported through the v3.0
  ABI bump (SOVERSION 6), when the embedded backend moves to an external
  plugin.
- **Migration window**: both `csilk_vector::vector` (umbrella, with curl)
  and `csilk_vector::hnsw` (standalone) are installed and exported side by
  side; new code should prefer the explicit embedded constructors and the
  sub-target that matches its needs.

## Tuning the Embedded HNSW Index

The embedded driver exposes three HNSW parameters via `csilk_hnsw_config_t`. The distance kernels use the widest SIMD tier the build targets — AVX2 (8-wide) on x86-64, NEON (4-wide) on AArch64/Apple Silicon, and a portable scalar tail otherwise — with a runtime probe available via `csilk_simd_has_avx2()` / `csilk_simd_has_neon()`.

```c
#include <csilk/drivers/vector.h>

csilk_hnsw_config_t cfg = { .M = 32, .ef_construction = 200, .ef_search = 128 };
csilk_vector_db_t* db = csilk_vector_db_new_embedded_cfg(1536, 0, &cfg);

/* Query-time candidate list can be retuned on a heap-allocated index. */
csilk_vector_db_set_ef_search(db, 256);
```

- `M` (default 16, clamped to `[2, 256]`) only takes effect before the first upsert; it controls the graph width and therefore recall vs. memory trade-off.
- `ef_construction` (default 200) sizes the candidate list while inserting; higher values build a denser graph.
- `ef_search` (default 64) sizes the candidate list per query; higher values improve recall at the cost of latency.
- `csilk_vector_db_set_ef_search()` returns `-1` for `mmap`-opened read-only snapshots and remote-driver instances (fail closed).
