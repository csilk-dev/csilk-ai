# csilk-vector (`csilk_vector`)

<!-- csilk-contrib-meta
Owner: quintin
Tier: maintenance
Review-By: 2027-06-30
-->

Standalone embedded HNSW vector index, SIMD distance kernels, and Milvus/Qdrant HTTP drivers extracted from `csilk`.

## Dependencies

- **csilk**: `csilk::runtime`, `csilk::base` (`>= 2.0.0`)
- **System**: `libcurl` (`CURL::libcurl`), `libm`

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
target_link_libraries(my_app PRIVATE csilk_vector::vector)
```

## Tuning the Embedded HNSW Index

The embedded driver exposes three HNSW parameters via `csilk_hnsw_config_t`:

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
