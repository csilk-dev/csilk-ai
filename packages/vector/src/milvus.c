/**
 * @file milvus.c
 * @brief Milvus Vector Database driver using RESTful API.
 * @copyright MIT License
 */

#include "csilk/drivers/vector.h"
#include "common/curl_common.h"
#include "vector_remote.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "csilk/core/json/json.h"

typedef struct {
    char* endpoint;
    char* api_key;
} milvus_state_t;

/**
 * @brief Initialise a Milvus driver state from an endpoint and API key.
 *
 * Stores the endpoint and optional API key (deep-copied) and performs
 * one-shot libcurl global init. Returns NULL if no endpoint is supplied, the
 * endpoint/key contain control characters (header injection), or allocation
 * fails.
 *
 * @param endpoint Base URL of the Milvus REST API (required).
 * @param api_key Optional bearer token (may be NULL).
 * @return Heap-allocated state pointer, or NULL on failure. */
static void*
milvus_init(const char* endpoint, const char* api_key)
{
    milvus_state_t* state = calloc(1, sizeof(milvus_state_t));
    if (!state) {
        return NULL;
    }
    if (_csilk_vr_init_strings(endpoint, api_key, &state->endpoint, &state->api_key) != 0) {
        free(state);
        return NULL;
    }

    csilk_curl_global_init_once();
    return state;
}

/**
 * @brief Free Milvus driver state and its endpoint/api-key strings.
 *
 * @param state_ptr Driver state returned by milvus_init() (may be NULL). */
static void
milvus_free(void* state_ptr)
{
    milvus_state_t* state = (milvus_state_t*)state_ptr;
    if (!state) {
        return;
    }
    free(state->endpoint);
    free(state->api_key);
    free(state);
}

/**
 * @brief Detect a Milvus application error.
 *
 * The Milvus v2 REST API reports failures (collection not found, auth,
 * schema/dimension mismatch, ...) as HTTP 200 with a non-zero "code" and a
 * "message". @p err_out (optional) receives a heap copy of the message.
 *
 * @return 0 when the response is a success, -1 otherwise. */
static int
milvus_check_code(const csilk_json_t* resp, char** err_out)
{
    csilk_json_t* code = csilk_json_get(resp, "code");
    if (code && csilk_json_is_number(code) && csilk_json_int_value(code) != 0) {
        if (err_out) {
            csilk_json_t* msg = csilk_json_get(resp, "message");
            *err_out = strdup((msg && csilk_json_is_string(msg)) ? csilk_json_string_value(msg)
                                                                 : "Milvus error");
        }
        return -1;
    }
    return 0;
}

/** @brief POST @p body to "<endpoint><path>" and parse the JSON reply.
 *  On failure returns NULL and (optionally) a heap error message. */
static csilk_json_t*
milvus_post(const milvus_state_t* state, const char* path, const char* body, char** err_out)
{
    char* url = _csilk_vr_asprintf("%s%s", state->endpoint, path);
    char* bearer = state->api_key ? _csilk_vr_asprintf("Bearer %s", state->api_key) : NULL;
    struct curl_slist* headers =
        (state->api_key && !bearer) ? NULL : _csilk_vr_headers("Authorization", bearer);
    free(bearer);
    if (!url || !headers) {
        free(url);
        curl_slist_free_all(headers);
        if (err_out) {
            *err_out = strdup("out of memory");
        }
        return NULL;
    }

    csilk_curl_buf_t cr = {0};
    long             http_code = 0;
    char             err_buf[256] = {0};
    int              rc = csilk_curl_request_json(
        "POST", url, headers, body, 10000L, 30000L, &cr, &http_code, err_buf, sizeof(err_buf));
    free(url);
    curl_slist_free_all(headers);

    if (rc != 0) {
        if (err_out) {
            *err_out = strdup(err_buf[0] ? err_buf : "CURL error");
        }
        free(cr.data);
        return NULL;
    }
    if (!_csilk_vr_http_ok(http_code)) {
        if (err_out) {
            *err_out = cr.data ? strdup(cr.data) : strdup("HTTP error");
        }
        free(cr.data);
        return NULL;
    }

    csilk_json_t* resp = cr.data ? csilk_json_parse(cr.data) : NULL;
    free(cr.data);
    if (!resp) {
        if (err_out) {
            *err_out = strdup("JSON parse error");
        }
        return NULL;
    }
    if (milvus_check_code(resp, err_out) != 0) {
        csilk_json_free(resp);
        return NULL;
    }
    return resp;
}

/**
 * @brief Upsert vectors into a Milvus collection via the v2 REST API.
 *
 * Serialises each point (id, vector, and merged payload fields) as a JSON
 * entity and POSTs to /v2/vectordb/entities/upsert. A NULL API key omits the
 * bearer header. Succeeds only on HTTP 2xx with a zero Milvus "code".
 *
 * @param state_ptr  Driver state (must be a milvus_state_t).
 * @param collection Target collection name (required, non-empty).
 * @param points     Array of vectors to upsert.
 * @param count      Number of points.
 * @return 0 on success, -1 on invalid input, transport, HTTP or Milvus error. */
static int
milvus_upsert(void*                       state_ptr,
              const char*                 collection,
              const csilk_vector_point_t* points,
              size_t                      count)
{
    milvus_state_t* state = (milvus_state_t*)state_ptr;
    if (!state || !state->endpoint || !_csilk_vr_collection_ok(collection, false) ||
        !_csilk_vr_points_ok(points, count)) {
        return -1;
    }

    /* Milvus v2.x REST API: POST /v2/vectordb/entities/upsert */
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_string(root, "collectionName", collection);
    csilk_json_t* data_arr = csilk_json_add_array_obj(root, "data", csilk_json_array());
    for (size_t i = 0; i < count; i++) {
        csilk_json_t* p = csilk_json_object();
        /* Milvus usually expects an 'id' field and a 'vector' field */
        csilk_json_add_string(p, "id", points[i].id);

        csilk_json_t* vec_arr = csilk_json_add_array_obj(p, "vector", csilk_json_array());
        for (size_t d = 0; d < points[i].dimension; d++) {
            csilk_json_array_append(vec_arr, csilk_json_number(points[i].vector[d]));
        }
        if (points[i].payload) {
            /* Merge payload fields into the entity object */
            size_t _pc = csilk_json_object_size(points[i].payload);
            for (size_t _pi = 0; _pi < _pc; _pi++) {
                const char*   _pk = csilk_json_object_key(points[i].payload, _pi);
                csilk_json_t* _pv = csilk_json_object_val(points[i].payload, _pi);
                if (_pk && _pv) {
                    csilk_json_add_object(p, _pk, csilk_json_copy(_pv));
                }
            }
        }
        csilk_json_array_append(data_arr, p);
    }

    char* json_body = csilk_json_serialize(root, NULL);
    csilk_json_free(root);
    if (!json_body) {
        return -1;
    }

    csilk_json_t* resp = milvus_post(state, "/v2/vectordb/entities/upsert", json_body, NULL);
    free(json_body);
    if (!resp) {
        return -1;
    }
    csilk_json_free(resp);
    return 0;
}

/**
 * @brief Search a Milvus collection via the v2 REST API.
 *
 * POSTs the query vector (as the 2-D "data" array the v2 search endpoint
 * requires) and limit to /v2/vectordb/entities/search requesting all fields.
 * On success the response's "data" entries are converted into
 * csilk_vector_search_result_t entries (id, distance score, and remaining
 * fields folded into the payload JSON). On failure an error message is set.
 *
 * @param state_ptr  Driver state (must be a milvus_state_t).
 * @param collection Target collection name (required, non-empty).
 * @param vector     Query vector.
 * @param dimension  Dimensionality of @p vector.
 * @param limit      Maximum number of results.
 * @param[out] res   Response struct to populate.
 * @return 0 on success, -1 on invalid input, transport/HTTP/parse/Milvus error. */
static int
milvus_search(void*                           state_ptr,
              const char*                     collection,
              const float*                    vector,
              size_t                          dimension,
              int                             limit,
              csilk_vector_search_response_t* res)
{
    milvus_state_t* state = (milvus_state_t*)state_ptr;
    if (!state || !state->endpoint || !res || !_csilk_vr_collection_ok(collection, false) ||
        (dimension > 0 && !vector)) {
        return -1;
    }

    /* Milvus v2.x REST API: POST /v2/vectordb/entities/search.
     * "data" is a list of query vectors (one query here). */
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_string(root, "collectionName", collection);
    csilk_json_t* queries = csilk_json_add_array_obj(root, "data", csilk_json_array());
    csilk_json_t* vec_arr = csilk_json_array();
    for (size_t d = 0; d < dimension; d++) {
        csilk_json_array_append(vec_arr, csilk_json_number(vector[d]));
    }
    csilk_json_array_append(queries, vec_arr);
    csilk_json_add_number(root, "limit", limit);

    /* Request all fields in output */
    csilk_json_t* output_fields =
        csilk_json_add_array_obj(root, "outputFields", csilk_json_array());
    csilk_json_array_append(output_fields, csilk_json_string_new("*"));

    char* json_body = csilk_json_serialize(root, NULL);
    csilk_json_free(root);
    if (!json_body) {
        return -1;
    }

    char*         err = NULL;
    csilk_json_t* resp = milvus_post(state, "/v2/vectordb/entities/search", json_body, &err);
    free(json_body);
    if (!resp) {
        res->error_message = err;
        return -1;
    }

    res->count = 0;
    res->results = NULL;
    csilk_json_t* data = csilk_json_get(resp, "data");
    size_t        n = csilk_json_is_array(data) ? csilk_json_array_size(data) : 0;
    if (n > 0) {
        res->results = calloc(n, sizeof(csilk_vector_search_result_t));
        if (!res->results) {
            res->error_message = strdup("out of memory");
            csilk_json_free(resp);
            return -1;
        }
        res->count = n;
        for (size_t i = 0; i < n; i++) {
            csilk_json_t* item = csilk_json_array_get(data, (int)i);
            csilk_json_t* id = csilk_json_get(item, "id");
            if (id) {
                if (csilk_json_is_string(id)) {
                    res->results[i].id = strdup(csilk_json_string_value(id));
                } else if (csilk_json_is_number(id)) {
                    /* Milvus autoIDs are 64-bit integers: "%g" would round
                     * them to 6 significant digits. */
                    char buf[32];
                    snprintf(buf, sizeof(buf), "%lld", (long long)csilk_json_int_value(id));
                    res->results[i].id = strdup(buf);
                }
            }
            csilk_json_t* distance = csilk_json_get(item, "distance");
            if (distance) {
                res->results[i].score = (float)csilk_json_number_value(distance);
            }

            /* Treat all other fields as payload */
            csilk_json_t* payload = csilk_json_object();
            size_t        _field_count = csilk_json_object_size(item);
            for (size_t _fi = 0; _fi < _field_count; _fi++) {
                const char*   _field_key = csilk_json_object_key(item, _fi);
                csilk_json_t* field = csilk_json_object_val(item, _fi);
                if (!_field_key || !field) {
                    continue;
                }
                if (strcmp(_field_key, "id") == 0 || strcmp(_field_key, "distance") == 0) {
                    continue;
                }
                csilk_json_add_object(payload, _field_key, csilk_json_copy(field));
            }
            res->results[i].payload = payload;
        }
    }

    csilk_json_free(resp);
    return 0;
}

/**
 * @brief Register the Milvus vector-DB driver with the subsystem.
 *
 * Adds the milvus_driver vtable to the global vector driver registry so it can
 * be selected by name from csilk_vector_db_new().
 *
 * @note Registration is idempotent: the registry dedupes drivers by name. */
void
_csilk_vector_milvus_init(void)
{
    static const csilk_vector_db_driver_t milvus_driver = {.name = "milvus",
                                                           .init = milvus_init,
                                                           .upsert = milvus_upsert,
                                                           .search = milvus_search,
                                                           .free = milvus_free};
    void csilk_vector_db_register_driver(const csilk_vector_db_driver_t* driver);
    csilk_vector_db_register_driver(&milvus_driver);
}
