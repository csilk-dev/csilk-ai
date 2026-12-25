/**
 * @file vector_remote.h
 * @brief Shared input-validation and HTTP helpers for the remote (Milvus /
 *        Qdrant) vector drivers.
 *
 * Internal header. Keeps every outbound URL and header dynamically sized (no
 * silent truncation of long endpoints or JWT tokens) and rejects values that
 * could inject extra HTTP headers or escape the intended REST path.
 *
 * @copyright MIT License
 */

#ifndef CSILK_VECTOR_REMOTE_H
#define CSILK_VECTOR_REMOTE_H

#include <curl/curl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csilk/drivers/vector.h"

/** @brief True when @p v contains no ASCII control characters (CR/LF/NUL
 *  injection into an HTTP header line is impossible). */
static inline bool
_csilk_vr_header_value_ok(const char* v)
{
    if (!v) {
        return false;
    }
    for (const unsigned char* p = (const unsigned char*)v; *p; p++) {
        if (*p < 0x20 || *p == 0x7F) {
            return false;
        }
    }
    return true;
}

/** @brief Heap-allocated printf. Returns NULL on OOM or formatting error. */
static inline char*
_csilk_vr_asprintf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

static inline char*
_csilk_vr_asprintf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return NULL;
    }
    char* out = malloc((size_t)n + 1);
    if (!out) {
        return NULL;
    }
    va_start(ap, fmt);
    int m = vsnprintf(out, (size_t)n + 1, fmt, ap);
    va_end(ap);
    if (m != n) {
        free(out);
        return NULL;
    }
    return out;
}

/** @brief Append @p line to @p list without losing the existing list when
 *  curl_slist_append() fails (it returns NULL on OOM). 0 on success. */
static inline int
_csilk_vr_slist_add(struct curl_slist** list, const char* line)
{
    if (!line) {
        return -1;
    }
    struct curl_slist* next = curl_slist_append(*list, line);
    if (!next) {
        return -1;
    }
    *list = next;
    return 0;
}

/** @brief Build the request header list: JSON content type plus an optional
 *  credential header "<name>: <value>". NULL on OOM. */
static inline struct curl_slist*
_csilk_vr_headers(const char* cred_name, const char* cred_value)
{
    struct curl_slist* headers = NULL;
    if (_csilk_vr_slist_add(&headers, "Content-Type: application/json") != 0) {
        return NULL;
    }
    if (cred_value) {
        char* line = _csilk_vr_asprintf("%s: %s", cred_name, cred_value);
        int   rc = _csilk_vr_slist_add(&headers, line);
        free(line);
        if (rc != 0) {
            curl_slist_free_all(headers);
            return NULL;
        }
    }
    return headers;
}

/** @brief A collection name is required and non-empty. When used as a URL
 *  path segment (@p path_segment), path/query/fragment metacharacters,
 *  percent-escapes, ".." and control characters are rejected as well. */
static inline bool
_csilk_vr_collection_ok(const char* c, bool path_segment)
{
    if (!c || !c[0]) {
        return false;
    }
    if (!path_segment) {
        return true;
    }
    if (strstr(c, "..") != NULL) {
        return false;
    }
    for (const unsigned char* p = (const unsigned char*)c; *p; p++) {
        if (*p <= 0x20 || *p == 0x7F || *p == '/' || *p == '\\' || *p == '?' || *p == '#' ||
            *p == '%') {
            return false;
        }
    }
    return true;
}

/** @brief Every point needs an id, and a vector whenever dimension > 0. */
static inline bool
_csilk_vr_points_ok(const csilk_vector_point_t* points, size_t count)
{
    if (!points) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (!points[i].id || (points[i].dimension > 0 && !points[i].vector)) {
            return false;
        }
    }
    return true;
}

/** @brief Validate driver init arguments and deep-copy them.
 *  @return 0 on success (outputs owned by the caller), -1 otherwise. */
static inline int
_csilk_vr_init_strings(const char* endpoint, const char* api_key, char** ep_out, char** key_out)
{
    *ep_out = NULL;
    *key_out = NULL;
    if (!endpoint || !endpoint[0] || !_csilk_vr_header_value_ok(endpoint)) {
        return -1;
    }
    if (api_key && !_csilk_vr_header_value_ok(api_key)) {
        return -1; /* CR/LF in the key would inject HTTP headers */
    }
    *ep_out = strdup(endpoint);
    if (!*ep_out) {
        return -1;
    }
    if (api_key) {
        *key_out = strdup(api_key);
        if (!*key_out) {
            free(*ep_out);
            *ep_out = NULL;
            return -1;
        }
    }
    return 0;
}

/** @brief Remote REST success is strictly HTTP 2xx (0 = no response, 3xx =
 *  unfollowed redirect, both are failures). */
static inline bool
_csilk_vr_http_ok(long http_code)
{
    return http_code >= 200 && http_code < 300;
}

#endif /* CSILK_VECTOR_REMOTE_H */
