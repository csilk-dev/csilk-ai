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
#include "csilk/core/sync.h"
#include "hnsw_plugin.h"
#include "vector_internal.h"
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_VECTOR_DRIVERS = 16 };

static const csilk_vector_db_driver_t* vector_drivers[MAX_VECTOR_DRIVERS];
static int                             vector_driver_count = 0;

static csilk_mutex_t g_vector_registry_mutex;
static csilk_once_t  g_vector_registry_once = CSILK_ONCE_INIT;
static csilk_once_t  g_vector_defaults_once = CSILK_ONCE_INIT;
static csilk_once_t  g_vector_curl_once = CSILK_ONCE_INIT;
/* Set while the built-in drivers register: built-ins never replace a driver
 * of the same name that the application registered first (user overrides
 * keep winning, as they did when lookup returned the first match). */
static _Thread_local int g_vector_registering_defaults = 0;

static void
vector_registry_sync_init(void)
{
    csilk_mutex_init(&g_vector_registry_mutex);
}

static void
vector_curl_global_init_cb(void)
{
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

/** @brief Process-wide, thread-safe curl_global_init() (see curl_common.h). */
void
_csilk_vector_curl_global_init_once(void)
{
    csilk_once(&g_vector_curl_once, vector_curl_global_init_cb);
}

/**
 * @brief Register a vector-DB driver in the global registry.
 *
 * The driver vtable is stored by pointer (not copied) and must remain valid
 * for the process lifetime. Registering a driver whose name is already
 * present replaces the previous entry (built-in drivers never replace an
 * application-registered driver of the same name). At most
 * MAX_VECTOR_DRIVERS (16) distinct drivers can be registered. Thread-safe.
 *
 * @param driver Driver vtable to register (name and init must be set). */
void
csilk_vector_db_register_driver(const csilk_vector_db_driver_t* driver)
{
    if (!driver || !driver->name || !driver->init) {
        return;
    }
    csilk_once(&g_vector_registry_once, vector_registry_sync_init);
    csilk_mutex_lock(&g_vector_registry_mutex);
    for (int i = 0; i < vector_driver_count; i++) {
        if (strcmp(vector_drivers[i]->name, driver->name) == 0) {
            if (!g_vector_registering_defaults) {
                vector_drivers[i] = driver;
            }
            csilk_mutex_unlock(&g_vector_registry_mutex);
            return;
        }
    }
    if (vector_driver_count < MAX_VECTOR_DRIVERS) {
        vector_drivers[vector_driver_count++] = driver;
    }
    csilk_mutex_unlock(&g_vector_registry_mutex);
}

extern void _csilk_vector_qdrant_init(void);
extern void _csilk_vector_milvus_init(void);

static void
vector_register_default_drivers(void)
{
    g_vector_registering_defaults = 1;
    csilk_vector_db_register_driver(&csilk_hnsw_driver);
    _csilk_vector_qdrant_init();
    _csilk_vector_milvus_init();
    g_vector_registering_defaults = 0;
}

static const csilk_vector_db_driver_t*
vector_find_driver(const char* name)
{
    const csilk_vector_db_driver_t* found = NULL;
    csilk_mutex_lock(&g_vector_registry_mutex);
    for (int i = 0; i < vector_driver_count; i++) {
        if (strcmp(vector_drivers[i]->name, name) == 0) {
            found = vector_drivers[i];
            break;
        }
    }
    csilk_mutex_unlock(&g_vector_registry_mutex);
    return found;
}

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

    csilk_once(&g_vector_registry_once, vector_registry_sync_init);
    csilk_once(&g_vector_defaults_once, vector_register_default_drivers);

    if (strcmp(driver_name, "embedded") == 0) {
        return csilk_vector_db_new_embedded(1536, 0);
    }

    const csilk_vector_db_driver_t* driver = vector_find_driver(driver_name);
    if (!driver) {
        return NULL;
    }

    void* state = driver->init(endpoint, api_key);
    if (!state) {
        return NULL;
    }

    csilk_vector_db_t* db = malloc(sizeof(csilk_vector_db_t));
    if (!db) {
        if (driver->free) {
            driver->free(state);
        }
        return NULL;
    }

    db->driver = driver;
    db->state = state;
    return db;
}
