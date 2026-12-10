/**
 * @file vector.c
 * @brief Vector-DB driver registry and the generic constructor.
 *
 * Part of the csilk_vector umbrella target: the embedded HNSW facades, the
 * upsert/search/free dispatch and the embedded snapshot APIs live in
 * vector_embedded.c (csilk_vector_hnsw sub-target). This file only owns the
 * global driver registry and csilk_vector_db_new() for the named remote
 * backends (qdrant, milvus, ...).
 * @copyright MIT License
 */

#include "csilk/drivers/vector.h"
#include "hnsw_plugin.h"
#include "vector_internal.h"
#include <stdlib.h>
#include <string.h>

enum { MAX_VECTOR_DRIVERS = 4 };

static const csilk_vector_db_driver_t* vector_drivers[MAX_VECTOR_DRIVERS];
static int                             vector_driver_count = 0;

/**
 * @brief Register a vector-DB driver in the global registry.
 *
 * The driver vtable is stored by pointer (not copied) and must remain valid
 * for the process lifetime. At most MAX_VECTOR_DRIVERS (4) drivers can be
 * registered.
 *
 * @param driver Driver vtable to register (name must be set). */
void
csilk_vector_db_register_driver(const csilk_vector_db_driver_t* driver)
{
    if (vector_driver_count < MAX_VECTOR_DRIVERS) {
        vector_drivers[vector_driver_count++] = driver;
    }
}

extern void _csilk_vector_qdrant_init(void);
extern void _csilk_vector_milvus_init(void);

/**
 * @brief Create a vector DB, either embedded or via a named remote driver.
 *
 * For the driver names "hnsw" or the deprecated "embedded" this looks up the
 * HNSW driver in the registry. The "embedded" string delegates to
 * csilk_vector_db_new_embedded() with a default 1536-dimension / cosine
 * configuration for backward compatibility. Otherwise the driver registry is
 * lazily initialised (Qdrant, Milvus, HNSW) and the matching driver's init()
 * callback is invoked with the endpoint and API key.
 *
 * @param driver_name Backend name ("hnsw", "embedded", "qdrant", "milvus", ...).
 * @param endpoint    Remote endpoint URL (ignored for embedded/hnsw).
 * @param api_key     Optional API key (ignored for embedded/hnsw).
 * @return Newly allocated DB handle, or NULL if the driver is unknown,
 *         init() fails, or allocation fails. */
csilk_vector_db_t*
csilk_vector_db_new(const char* driver_name, const char* endpoint, const char* api_key)
{
    if (!driver_name) {
        return NULL;
    }

    static int initialized = 0;
    if (!initialized) {
        csilk_vector_db_register_driver(&csilk_hnsw_driver);
        _csilk_vector_qdrant_init();
        _csilk_vector_milvus_init();
        initialized = 1;
    }

    if (strcmp(driver_name, "embedded") == 0) {
        return csilk_vector_db_new_embedded(1536, 0);
    }

    const csilk_vector_db_driver_t* driver = NULL;
    for (int i = 0; i < vector_driver_count; i++) {
        if (strcmp(vector_drivers[i]->name, driver_name) == 0) {
            driver = vector_drivers[i];
            break;
        }
    }

    if (!driver) {
        return NULL;
    }

    void* state = driver->init(endpoint, api_key);
    if (!state) {
        return NULL;
    }

    csilk_vector_db_t* db = malloc(sizeof(csilk_vector_db_t));
    if (!db) {
        driver->free(state);
        return NULL;
    }

    db->driver = driver;
    db->state = state;
    return db;
}
