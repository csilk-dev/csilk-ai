#pragma once
/**
 * @file vector.h
 * @brief Unified pluggable interface for Vector Database integration.
 *
 * Provides an abstraction for vector indexing and similarity search (RAG).
 *
 * @copyright MIT License
 */

#include <stddef.h>
#include <stdint.h>
#include "csilk/core/json/json.h"
#include "csilk/core/types.h"

/** @brief A single vector point. */
typedef struct {
    const char*   id;        /**< String ID (UUID usually). */
    const float*  vector;    /**< Floating point vector array. */
    size_t        dimension; /**< Vector dimension. */
    csilk_json_t* payload;   /**< Optional metadata payload (JSON). */
} csilk_vector_point_t;

/** @brief A single vector search result. */
typedef struct {
    char*         id;      /**< Found point ID (heap-allocated). */
    float         score;   /**< Similarity score. */
    csilk_json_t* payload; /**< Metadata payload (heap-allocated). */
} csilk_vector_search_result_t;

/** @brief Response data for a vector search. */
typedef struct {
    csilk_vector_search_result_t* results;       /**< Array of results (heap-allocated). */
    size_t                        count;         /**< Number of results. */
    char*                         error_message; /**< Error message (if failed). */
} csilk_vector_search_response_t;

/** @brief Opaque handle for a Vector DB instance. */
typedef struct csilk_vector_db_s csilk_vector_db_t;

/**
 * @brief Virtual function table implemented by each Vector DB driver.
 */
typedef struct {
    const char* name; /**< Driver identifier (e.g., "qdrant"). */

    /** @brief Initialize driver-specific state.
     *  @param endpoint  Endpoint URL (e.g., "http://localhost:6333").
     *  @param api_key   Optional API key.
     *  @return Opaque driver state handle, or NULL on failure. */
    void* (*init)(const char* endpoint, const char* api_key);

    /** @brief Upsert (insert or update) points into a collection.
     *  @param state      Driver state.
     *  @param collection Collection name.
     *  @param points     Array of points to upsert.
     *  @param count      Number of points.
     *  @return 0 on success, -1 on failure. */
    int (*upsert)(void*                       state,
                  const char*                 collection,
                  const csilk_vector_point_t* points,
                  size_t                      count);

    /** @brief Search for similar vectors.
     *  @param state      Driver state.
     *  @param collection Collection name.
     *  @param vector     Query vector.
     *  @param dimension  Dimension of the query vector.
     *  @param limit      Maximum number of results to return.
     *  @param res        [out] Search response.
     *  @return 0 on success, -1 on failure. */
    int (*search)(void*                           state,
                  const char*                     collection,
                  const float*                    vector,
                  size_t                          dimension,
                  int                             limit,
                  csilk_vector_search_response_t* res);

    /** @brief Clean up all driver-specific state. */
    void (*free)(void* state);
} csilk_vector_db_driver_t;

/** @brief Probes CPU support for AVX2 SIMD instructions. */
int csilk_simd_has_avx2(void);

/** @brief Probes whether the build targets NEON SIMD instructions (Apple
 *  Silicon / 64-bit ARM: always available). */
int csilk_simd_has_neon(void);

/** @brief Create a native embedded SIMD HNSW vector database driver with the
 *  built-in default parameters (M=16, ef_construction=200, ef_search=64).
 *  @deprecated The embedded HNSW backend has been extracted into the
 *  csilk_vector_hnsw sub-target (csilk_vector::hnsw, since v2.2.0): link
 *  that target directly when you only need the embedded backend (no CURL /,
 *  remote drivers). Full extraction into an external plugin is still
 *  scheduled at the next major csilk ABI bump (SOVERSION 6 / v3.0), after
 *  which this constructor (and its _cfg/_mmap variants) will live in that
 *  plugin. Until then the function remains fully supported:
 *  - call csilk_vector_db_new_embedded_cfg() when you need to tune M / ef_*,
 *  - do NOT use the generic csilk_vector_db_new("embedded", ...) as a
 *    substitute: it hard-codes a 1536-dim / cosine default index.
 *  @param dim     Vector dimension (e.g. 1536).
 *  @param metric  Distance metric: 0=COSINE, 1=L2, 2=IP.
 *  @return Handle or NULL. */
csilk_vector_db_t* csilk_vector_db_new_embedded(size_t dim, int metric);

/**
 * @brief HNSW tuning parameters for the embedded vector DB.
 *
 * Zero (or negative) fields fall back to the built-in defaults.
 */
typedef struct {
    int M;               /**< Max neighbours per node. 0 -> default 16 (clamped to [2, 256]). */
    int ef_construction; /**< Candidate list size during insertion. 0 -> default 200
                          *  (clamped to [1, 4096]). */
    int ef_search;       /**< Candidate list size at query time. 0 -> default 64
                          *  (clamped to [1, 4096]). */
} csilk_hnsw_config_t;

/**
 * @brief Create an embedded HNSW vector DB with explicit graph/search parameters.
 *
 * Unlike csilk_vector_db_new_embedded(), the graph width (M), the insertion
 * candidate list size (ef_construction) and the query candidate list size
 * (ef_search) can be tuned. M only takes effect before any vector is
 * inserted; ef_search can still be changed later with
 * csilk_vector_db_set_ef_search().
 *
 * @param dim     Vector dimension (e.g. 1536).
 * @param metric  Distance metric: 0=COSINE, 1=L2, 2=IP.
 * @param cfg     Tuning parameters; NULL selects all defaults.
 * @return Handle or NULL.
 */
csilk_vector_db_t*
csilk_vector_db_new_embedded_cfg(size_t dim, int metric, const csilk_hnsw_config_t* cfg);

/**
 * @brief Tune the query-time candidate list size (ef_search) of an existing
 *        heap-allocated embedded HNSW index.
 *
 * @param db        Embedded (non-mmap, non-remote) vector DB handle.
 * @param ef_search New candidate list size (>= 1, clamped to 4096).
 * @return 0 on success, -1 when @p db is NULL, a remote driver instance, a
 *         read-only mmap snapshot, or when @p ef_search < 1.
 */
int csilk_vector_db_set_ef_search(csilk_vector_db_t* db, int ef_search);

/**
 * @brief Open an existing embedded HNSW vector database snapshot using zero-copy mmap.
 *
 * Maps the vector index file directly into the process address space without
 * loading vectors into the heap, providing sub-millisecond cold start times.
 *
 * @param filepath Path to the HNSW snapshot file.
 * @return Handle to vector DB instance, or NULL on failure.
 */
csilk_vector_db_t* csilk_vector_db_new_embedded_mmap(const char* filepath);

/**
 * @brief Persist an embedded HNSW vector database to an mmap-compatible snapshot file.
 *
 * @param db       Vector DB handle (must be embedded HNSW driver).
 * @param filepath Destination path for the snapshot file.
 * @return 0 on success, -1 on failure.
 */
int csilk_vector_db_save_embedded(csilk_vector_db_t* db, const char* filepath);

/** @brief Create a new Vector DB instance.
 * @param driver_name "qdrant", "milvus", "embedded", etc.
 * @param endpoint    API endpoint.
 * @param api_key     Optional API key.
 * @return Handle or NULL.
 *
 * @note The "embedded" driver_name is @deprecated: it hard-codes a
 * 1536-dim / cosine index and is kept only for backward compatibility.
 * Migrate to csilk_vector_db_new_embedded(dim, metric) (or the _cfg /
 * _mmap variants) and link the csilk_vector_hnsw sub-target directly when
 * you do not need the remote drivers.
 */
csilk_vector_db_t*
csilk_vector_db_new(const char* driver_name, const char* endpoint, const char* api_key);

/**
 * @brief Insert or update high-dimensional vector points in a collection.
 *
 * @param[in,out] db         Vector DB instance handle.
 * @param[in]     collection Target collection name.
 * @param[in]     points     Array of vector points to upsert.
 * @param[in]     count      Number of points in the @p points array.
 * @return 0 on success, or -1 on error.
 *
 * @note The points array and underlying floats are borrowed for the duration of the call.
 */
int csilk_vector_db_upsert(csilk_vector_db_t*          db,
                           const char*                 collection,
                           const csilk_vector_point_t* points,
                           size_t                      count);

/**
 * @brief Search for nearest vector points using cosine, L2 or inner product similarity.
 *
 * @param[in,out] db         Vector DB instance handle.
 * @param[in]     collection Collection name to search within.
 * @param[in]     vector     Query vector float array.
 * @param[in]     dimension  Dimensionality of the query vector (must match index dimension).
 * @param[in]     limit      Maximum number of top-k nearest neighbors to return.
 * @param[out]    res        Pointer to response structure to be populated.
 * @return 0 on success, or -1 on error (with error_message set in @p res).
 *
 * @note Memory Ownership: The @p res structure contains heap-allocated results and strings.
 *       The caller MUST release it by calling csilk_vector_search_response_free(res).
 */
int csilk_vector_db_search(csilk_vector_db_t*              db,
                           const char*                     collection,
                           const float*                    vector,
                           size_t                          dimension,
                           int                             limit,
                           csilk_vector_search_response_t* res);

/**
 * @brief Destroy a Vector DB instance and free its underlying resources.
 *
 * @param[in,out] db Vector DB handle to free (safe to call with NULL).
 */
void csilk_vector_db_free(csilk_vector_db_t* db);

/**
 * @brief Free heap memory allocated inside a vector search response structure.
 *
 * Frees result IDs, metadata JSON payloads, error message strings, and the results array.
 *
 * @param[in,out] res Pointer to the response structure to clean up.
 */
void csilk_vector_search_response_free(csilk_vector_search_response_t* res);

/**
 * @brief Register a pluggable Vector DB driver implementation into the global registry.
 *
 * @param[in] driver Driver vtable structure (must remain valid for the process lifetime).
 */
void csilk_vector_db_register_driver(const csilk_vector_db_driver_t* driver);
