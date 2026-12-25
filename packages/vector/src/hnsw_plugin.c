/**
 * @file hnsw_plugin.c
 * @brief HNSW driver vtable implementation.
 *
 * Wraps the internal _csilk_hnsw_* graph API behind the standard
 * csilk_vector_db_driver_t interface so that embedded handles dispatch
 * through the same uniform vtable path as remote drivers (qdrant, milvus).
 *
 * Lives in the csilk_vector_hnsw sub-target: the vtable and the shared
 * embedded-handle constructor (_csilk_vector_embedded_new) are compiled
 * into the same static library as the HNSW engine itself.  The umbrella
 * target (csilk_vector::vector) pulls the driver in via its explicit
 * lazy-init call (_csilk_vector_hnsw_plugin_init).
 * @copyright MIT License
 */

#include "hnsw_plugin.h"
#include "vector_internal.h"
#include <stdlib.h>
#include <string.h>

/* ── driver vtable callbacks ───────────────────────────────────────────── */

/** @brief init is only used by the generic csilk_vector_db_new("hnsw", ...)
 *  path, where no dimension or metric is supplied.  Fall back to a 1536-dim
 *  cosine index (same legacy default as the old "embedded" string). */
static void*
hnsw_driver_init(const char* endpoint, const char* api_key)
{
    (void)endpoint;
    (void)api_key;
    return _csilk_hnsw_index_new(1536, 0);
}

static int
hnsw_driver_upsert(void*                       state,
                   const char*                 collection,
                   const csilk_vector_point_t* points,
                   size_t                      count)
{
    (void)collection;
    csilk_hnsw_index_t* idx = (csilk_hnsw_index_t*)state;
    if (!_csilk_hnsw_points_valid(idx, points, count)) {
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        if (_csilk_hnsw_insert(idx, points[i].id, points[i].vector) != 0) {
            return -1;
        }
    }
    return 0;
}

static int
hnsw_driver_search(void*                           state,
                   const char*                     collection,
                   const float*                    vector,
                   size_t                          dimension,
                   int                             limit,
                   csilk_vector_search_response_t* res)
{
    (void)collection;
    csilk_hnsw_index_t* idx = (csilk_hnsw_index_t*)state;
    if (dimension != idx->dim) {
        return -1;
    }
    char** doc_ids = NULL;
    float* scores  = NULL;
    size_t count   = 0;
    if (_csilk_hnsw_search(idx, vector, (size_t)limit, &doc_ids, &scores, &count) != 0) {
        return -1;
    }
    if (count > 0) {
        res->results = calloc(count, sizeof(csilk_vector_search_result_t));
        if (!res->results) {
            for (size_t i = 0; i < count; i++) {
                free(doc_ids[i]);
            }
            free(scores);
            free(doc_ids);
            return -1;
        }
        for (size_t i = 0; i < count; i++) {
            res->results[i].id      = doc_ids[i];
            res->results[i].score   = scores[i];
            res->results[i].payload = NULL;
        }
    } else {
        res->results = NULL;
    }
    res->count = count;
    free(scores);
    free(doc_ids);
    return 0;
}

static void
hnsw_driver_free(void* state)
{
    _csilk_hnsw_index_free((csilk_hnsw_index_t*)state);
}

/* ── public vtable symbol ─────────────────────────────────────────────── */

const csilk_vector_db_driver_t csilk_hnsw_driver = {
    .name   = "hnsw",
    .init   = hnsw_driver_init,
    .upsert = hnsw_driver_upsert,
    .search = hnsw_driver_search,
    .free   = hnsw_driver_free,
};

/* ── shared embedded-handle constructor ───────────────────────────────── */

csilk_vector_db_t*
_csilk_vector_embedded_new(void* hnsw_state)
{
    if (!hnsw_state) {
        return NULL;
    }
    csilk_vector_db_t* db = calloc(1, sizeof(csilk_vector_db_t));
    if (!db) {
        _csilk_hnsw_index_free((csilk_hnsw_index_t*)hnsw_state);
        return NULL;
    }
    db->driver = &csilk_hnsw_driver;
    db->state  = hnsw_state;
    return db;
}
