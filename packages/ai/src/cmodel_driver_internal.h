/**
 * @file cmodel_driver_internal.h
 * @brief Shared types and functions for the cmodel driver split.
 *
 * Exposes the per-protocol spec type, runtime state, and shared vtable
 * callbacks so that cmodel_driver_specs.c can wire protocol configs to
 * the shared chat/embeddings/free implementations in cmodel_driver.c.
 * @copyright MIT License
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <cmodel/cmodel.h>

#include "csilk/drivers/ai.h"
#include "csilk/core/sync.h"

typedef struct {
    const char*   name;
    cm_protocol_t protocol;
    const char*   default_base_url;
    const char*   default_model;
    const char*   options_ns;
    bool          require_api_key;
    bool          require_non_empty_key;
    bool          supports_embeddings;
} cmodel_driver_spec_t;

typedef struct {
    char*        model;
    int          timeout_ms;
    cm_client_t* client;
    size_t       in_flight;
    uint64_t     last_used;
} cmodel_client_entry_t;

typedef struct {
    const cmodel_driver_spec_t* spec;
    char*                       api_key;
    char*                       base_url;
    csilk_mutex_t               mu;
    cmodel_client_entry_t*      clients;
    size_t                      client_count;
    size_t                      client_cap;
    uint64_t                    client_clock;
} cmodel_state_t;

typedef struct {
    const csilk_ai_chat_request_t* req;
    csilk_ai_chat_response_t*      res;
    size_t                         content_len;
    size_t                         content_cap;
    size_t                         reasoning_len;
    size_t                         reasoning_cap;
    bool                           oom;
    bool                           overflow;
} cmodel_stream_acc_t;

void*
cmodel_driver_init_with_spec(const cmodel_driver_spec_t* spec,
                             const char*                 api_key,
                             const char*                 base_url);

int
cmodel_driver_chat(void*                          state_ptr,
                   const csilk_ai_chat_request_t* req,
                   csilk_ai_chat_response_t*      res);

int
cmodel_driver_embeddings(void*                           state_ptr,
                         const char*                     model,
                         const char**                    input,
                         size_t                          count,
                         csilk_ai_embeddings_response_t* res);

void
cmodel_driver_free(void* state_ptr);
