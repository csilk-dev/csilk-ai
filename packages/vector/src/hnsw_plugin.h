/**
 * @file hnsw_plugin.h
 * @brief Internal header exposing the HNSW driver vtable and the shared
 *        embedded-handle constructor.
 *
 * Used by vector_embedded.c (csilk_vector::hnsw sub-target) to set
 * db->driver on embedded handles and by vector.c (csilk_vector::vector
 * umbrella) to register the driver in the global registry.
 * @copyright MIT License
 */

#ifndef CSILK_VECTOR_HNSW_PLUGIN_H
#define CSILK_VECTOR_HNSW_PLUGIN_H

#include "csilk/drivers/vector.h"

/** @brief HNSW driver vtable.  Wraps the _csilk_hnsw_* internal API behind
 *  the standard csilk_vector_db_driver_t interface so that embedded handles
 *  dispatch through the same code path as remote drivers. */
extern const csilk_vector_db_driver_t csilk_hnsw_driver;

/** @brief Allocate a csilk_vector_db_t around an already-constructed HNSW
 *  index, tagging it with the HNSW driver.
 *
 *  Ownership of @p hnsw_state is always transferred: on success it belongs to
 *  the returned handle, and on OOM it is freed here before NULL is returned.
 *  Callers must therefore never free @p hnsw_state after calling this. */
csilk_vector_db_t*
_csilk_vector_embedded_new(void* hnsw_state);

#endif /* CSILK_VECTOR_HNSW_PLUGIN_H */
